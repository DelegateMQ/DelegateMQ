#include "delegate-mq/DelegateMQ.h"
#include <iostream>
#include <chrono>
#include <thread>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <vector>
#include <mutex>

#if defined(DMQ_DATABUS) && defined(DMQ_HAS_THREADING)

#include "delegate-mq/extras/databus/LinkNode.h"
#include "delegate-mq/port/transport/shm-ring/ShmRingTransport.h"

using namespace dmq;
using namespace dmq::databus;
using namespace dmq::serialization::serializer;
using namespace dmq::transport;

namespace {

using TestShm = ShmRingTransport<32, 128>;

template <typename Pred>
bool WaitFor(Pred pred, std::chrono::milliseconds timeout,
             std::chrono::milliseconds pollInterval = std::chrono::milliseconds(5)) {
    auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(pollInterval);
    }
    return pred();
}

// Minimal blocking-send transport to deterministically fill LinkNode's send
// queue (FullPolicy::DROP) and verify OnSendDropped fires without faulting.
class GatedSendTransport : public ITransport {
public:
    void SetTransportMonitor(ITransportMonitor*) {}
    void Close() { Unblock(); }

    void Block() {
        std::lock_guard<std::mutex> lk(m_mtx);
        m_blocked = true;
    }

    void Unblock() {
        {
            std::lock_guard<std::mutex> lk(m_mtx);
            m_blocked = false;
        }
        m_cv.notify_all();
    }

    int Send(const dmq::ByteWriter&, const DmqHeader&) override {
        std::unique_lock<std::mutex> lk(m_mtx);
        m_inSend = true;
        m_cv.notify_all();
        m_cv.wait(lk, [&] { return !m_blocked; });
        m_sentCount++;
        return 0;
    }

    int Receive(dmq::ByteReader&, DmqHeader&) override {
        return RECEIVE_NO_DATA;
    }

    bool WaitUntilInSend(std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lk(m_mtx);
        return m_cv.wait_for(lk, timeout, [&] { return m_inSend; });
    }

    int GetSentCount() const { return m_sentCount.load(); }

private:
    std::mutex m_mtx;
    std::condition_variable m_cv;
    bool m_blocked = false;
    bool m_inSend = false;
    std::atomic<int> m_sentCount{0};
};

// Dummy transport missing SetTransportMonitor() to verify compile-time trait guard.
class NoMonitorTransport : public ITransport {
public:
    void Close() {}
    int Send(const dmq::ByteWriter&, const DmqHeader&) override { return 0; }
    int Receive(dmq::ByteReader&, DmqHeader&) override { return RECEIVE_NO_DATA; }
};

// In-memory point-to-point wire for link supervision tests: frames queue per
// side; `cut` loses every frame silently (a pulled cable, a powered-off peer).
struct PipeWire {
    std::mutex mtx;
    std::condition_variable cv;
    std::deque<std::vector<char>> q[2];
    std::atomic<bool> cut{ false };
};

// One end of a PipeWire, with a connection flag (IsConnected()) the test can
// drop, and a Create() that can be made to fail (to count reconnect attempts).
class PipeTransport : public ITransport {
public:
    void Attach(PipeWire& wire, int side) { m_wire = &wire; m_side = side; }
    void SetTransportMonitor(ITransportMonitor* m) { m_monitor = m; }
    void Close() {}

    bool IsConnected() { return m_connected.load(); }
    void Drop() { m_connected.store(false); }
    std::atomic<int> createFailures{ 0 };   // the next N Create() calls fail
    std::atomic<int> createCalls{ 0 };
    int Create() {
        createCalls.store(createCalls.load() + 1);
        if (createFailures.load() > 0) {
            createFailures.store(createFailures.load() - 1);
            return -1;
        }
        m_connected.store(true);
        return 0;
    }

    int Send(const dmq::ByteWriter& os, const DmqHeader& header) override {
        if (!m_connected.load()) return -1;
        return Push(os.data(), os.size(), header);
    }

    int Receive(dmq::ByteReader& is, DmqHeader& header) override {
        is.assign(nullptr, 0);
        if (!m_connected.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            return -1;   // a dropped connection, as the TCP transports report it
        }
        {
            std::unique_lock<std::mutex> lk(m_wire->mtx);
            if (!m_wire->cv.wait_for(lk, std::chrono::milliseconds(10), [&] { return !m_wire->q[m_side].empty(); }))
                return RECEIVE_NO_DATA;
            m_rx = std::move(m_wire->q[m_side].front());
            m_wire->q[m_side].pop_front();
        }
        header.Decode(m_rx.data());
        if (m_rx.size() > DmqHeader::HEADER_SIZE)
            is.assign(m_rx.data() + DmqHeader::HEADER_SIZE, m_rx.size() - DmqHeader::HEADER_SIZE);
        if (!HandleAck(header, m_monitor)) {
            char ack[DmqHeader::HEADER_SIZE];
            EncodeAck(header.GetSeqNum(), ack);
            DmqHeader ah;
            ah.Decode(ack);
            (void)Push(nullptr, 0, ah);
        }
        return 0;
    }

private:
    int Push(const char* data, size_t len, const DmqHeader& header) {
        if (m_wire->cut.load()) return 0;   // lost on the wire, unknown to the sender
        std::vector<char> frame(DmqHeader::HEADER_SIZE + len);
        DmqHeader h = header;
        h.SetLength(static_cast<uint16_t>(len));
        h.Encode(frame.data());
        if (len) std::memcpy(frame.data() + DmqHeader::HEADER_SIZE, data, len);
        {
            std::lock_guard<std::mutex> lk(m_wire->mtx);
            m_wire->q[1 - m_side].push_back(std::move(frame));
        }
        m_wire->cv.notify_all();
        return 0;
    }

    PipeWire* m_wire = nullptr;
    int m_side = 0;
    ITransportMonitor* m_monitor = nullptr;
    std::atomic<bool> m_connected{ true };
    std::vector<char> m_rx;
};

static_assert(dmq::databus::detail::HasIsConnected<PipeTransport>::value,
              "PipeTransport must expose IsConnected()");
static_assert(!dmq::databus::detail::HasIsConnected<TestShm>::value,
              "ShmRingTransport has no connection concept");

static_assert(dmq::databus::detail::HasLinkNodeTransportApi<TestShm>::value,
              "ShmRingTransport must satisfy HasLinkNodeTransportApi");
static_assert(!dmq::databus::detail::HasLinkNodeTransportApi<NoMonitorTransport>::value,
              "Transport without SetTransportMonitor must fail HasLinkNodeTransportApi");

// Link state as seen through OnLinkStateChanged
struct LinkWatch {
    std::atomic<int> ups{ 0 };
    std::atomic<int> downs{ 0 };
    std::atomic<bool> up{ false };
    dmq::ScopedConnection conn;
    template <typename Link>
    void Attach(Link& link) {
        conn = link.OnLinkStateChanged.Connect(dmq::MakeDelegate(
            std::function<void(const dmq::xstring&, bool)>([this](const dmq::xstring&, bool isUp) {
                up.store(isUp);
                if (isUp) ups.store(ups.load() + 1); else downs.store(downs.load() + 1);
            })));
    }
};

// Heartbeats: a silent wire takes both ends down within the timeout, and
// both come back when it carries frames again. Heartbeats never reach the
// DataBus (no ERR_NO_DISPATCHER).
void TestLinkHeartbeat()
{
    DataBus::ResetForTesting();
    using Link = LinkNode<PipeTransport>;
    PipeWire wire;
    Link a("HbA"), b("HbB");
    a.GetTransport().Attach(wire, 0);
    b.GetTransport().Attach(wire, 1);
    a.SetHeartbeat(std::chrono::milliseconds(40), std::chrono::milliseconds(200));
    b.SetHeartbeat(std::chrono::milliseconds(40), std::chrono::milliseconds(200));

    std::atomic<int> busErrors{ 0 };
    auto errConn = DataBus::SubscribeError(std::function<void(const dmq::xstring&, dmq::DelegateError)>(
        [&](const dmq::xstring&, dmq::DelegateError) { busErrors.store(busErrors.load() + 1); }));

    LinkWatch wa, wb;
    wa.Attach(a);
    wb.Attach(b);
    DMQ_ASSERT_TRUE(!a.IsLinkUp());
    DMQ_ASSERT_TRUE(a.Start("B", Link::RecvMode::INTERNAL_THREAD, std::nullopt,
                            std::chrono::milliseconds(5), std::chrono::milliseconds(20)));
    DMQ_ASSERT_TRUE(b.Start("A", Link::RecvMode::INTERNAL_THREAD, std::nullopt,
                            std::chrono::milliseconds(5), std::chrono::milliseconds(20)));

    // IsLinkUp() changes before OnLinkStateChanged runs (on the node's thread):
    // wait for the counters too, not only the state
    DMQ_ASSERT_TRUE(WaitFor([&] { return a.IsLinkUp() && b.IsLinkUp()
                                         && wa.ups.load() >= 1 && wb.ups.load() >= 1; },
                            std::chrono::milliseconds(2000)));
    DMQ_ASSERT_TRUE(wa.ups.load() == 1 && wb.ups.load() == 1);

    // Silent wire: both ends down after about the 200 ms timeout
    const auto t0 = std::chrono::steady_clock::now();
    wire.cut.store(true);
    DMQ_ASSERT_TRUE(WaitFor([&] { return !a.IsLinkUp() && !b.IsLinkUp(); }, std::chrono::milliseconds(2000)));
    const auto took = std::chrono::steady_clock::now() - t0;
    DMQ_ASSERT_TRUE(took >= std::chrono::milliseconds(150));
    DMQ_ASSERT_TRUE(WaitFor([&] { return wa.downs.load() >= 1 && wb.downs.load() >= 1; },
                            std::chrono::milliseconds(2000)));
    DMQ_ASSERT_TRUE(wa.downs.load() == 1 && wb.downs.load() == 1);

    // Back: up again on both ends
    wire.cut.store(false);
    DMQ_ASSERT_TRUE(WaitFor([&] { return a.IsLinkUp() && b.IsLinkUp()
                                         && wa.ups.load() >= 2 && wb.ups.load() >= 2; },
                            std::chrono::milliseconds(2000)));
    DMQ_ASSERT_TRUE(wa.ups.load() == 2 && wb.ups.load() == 2);

    DMQ_ASSERT_TRUE(busErrors.load() == 0);   // heartbeats consumed by LinkNode

    a.Stop();
    b.Stop();
    DMQ_ASSERT_TRUE(!a.IsLinkUp());
    DMQ_ASSERT_TRUE(wa.downs.load() == 2);    // Stop() reports the link down
    DataBus::ResetForTesting();
}

// A disconnected transport: link down at once, receive errors not flooded,
// SetReconnect() retries through failures, then traffic flows again. Traffic
// is checked with a ServiceLink request: both links share this process's
// DataBus, so a published topic would reach a local subscriber either way.
void TestLinkReconnect()
{
    DataBus::ResetForTesting();
    using Link = LinkNode<PipeTransport>;
    Serializer<void(int)> ser;
    PipeWire wire;
    Link a("RcA"), b("RcB");
    a.GetTransport().Attach(wire, 0);
    b.GetTransport().Attach(wire, 1);
    constexpr DelegateRemoteId TIMES3_ID = 8200;
    a.Services().AddService<int, int>(TIMES3_ID, ser, ser);
    b.Services().AddService<int, int>(TIMES3_ID, ser, ser);
    b.Services().Serve<int, int>(TIMES3_ID, MakeDelegate(+[](const int& v) {
        return dmq::databus::RequestResult<int>(v * 3);
    }));

    a.SetReconnect(dmq::MakeDelegate(std::function<int()>([&] { return a.GetTransport().Create(); })),
                   std::chrono::milliseconds(50));

    // Only receive errors: a request in flight when the link drops may fail
    // and report, which is correct
    std::atomic<int> recvErrors{ 0 };
    auto errConn = DataBus::SubscribeError(std::function<void(const dmq::xstring&, dmq::DelegateError)>(
        [&](const dmq::xstring&, dmq::DelegateError e) {
            if (e == dmq::DelegateError::ERR_TRANSPORT_RECEIVE) recvErrors.store(recvErrors.load() + 1);
        }));

    LinkWatch wa;
    wa.Attach(a);
    DMQ_ASSERT_TRUE(a.Start("B", Link::RecvMode::INTERNAL_THREAD, std::nullopt,
                            std::chrono::milliseconds(5), std::chrono::milliseconds(20)));
    DMQ_ASSERT_TRUE(b.Start("A", Link::RecvMode::INTERNAL_THREAD, std::nullopt,
                            std::chrono::milliseconds(5), std::chrono::milliseconds(20)));
    DMQ_ASSERT_TRUE(WaitFor([&] { return a.IsLinkUp(); }, std::chrono::milliseconds(2000)));
    DMQ_ASSERT_TRUE(a.GetTransport().createCalls.load() == 0);   // up: no reopen

    auto r1 = a.Services().Request<int, int>(TIMES3_ID, 7, std::chrono::seconds(2));
    DMQ_ASSERT_TRUE(r1 && *r1.value == 21);

    // Connection drops; the first two reopen attempts fail
    a.GetTransport().createFailures.store(2);
    a.GetTransport().Drop();
    DMQ_ASSERT_TRUE(WaitFor([&] { return !a.IsLinkUp(); }, std::chrono::milliseconds(1000)));

    // Back after attempt 3, roughly 2 x 50 ms later
    DMQ_ASSERT_TRUE(WaitFor([&] { return a.IsLinkUp() && wa.ups.load() >= 2; }, std::chrono::milliseconds(3000)));
    DMQ_ASSERT_TRUE(a.GetTransport().createCalls.load() == 3);
    DMQ_ASSERT_TRUE(wa.downs.load() == 1 && wa.ups.load() == 2);

    // While down, Receive() returned -1 on every poll: none of it reached the DataBus
    DMQ_ASSERT_TRUE(recvErrors.load() == 0);

    // Traffic flows on the reopened transport
    auto r2 = a.Services().Request<int, int>(TIMES3_ID, 11, std::chrono::seconds(2));
    DMQ_ASSERT_TRUE(r2 && *r2.value == 33);

    a.Stop();
    b.Stop();
    DataBus::ResetForTesting();
}

// RecvMode::INTERNAL_BLOCKING: the receive thread sleeps in Receive() (no
// timer). Requests round-trip, heartbeats keep the link up, Stop() returns
// within about one receive timeout. Over a transport whose Receive() blocks
// (PipeTransport) and one that returns at once when idle (ShmRingTransport
// with no signal: the loop's spin guard).
template <typename Link, typename Setup>
void RunBlockingModeCase(const char* label, Setup setup)
{
    DataBus::ResetForTesting();
    Serializer<void(int)> ser;
    Link a("BlkA"), b("BlkB");
    setup(a, b);
    constexpr DelegateRemoteId PLUS7_ID = 8300;
    a.Services().template AddService<int, int>(PLUS7_ID, ser, ser);
    b.Services().template AddService<int, int>(PLUS7_ID, ser, ser);
    b.Services().template Serve<int, int>(PLUS7_ID, MakeDelegate(+[](const int& v) {
        return dmq::databus::RequestResult<int>(v + 7);
    }));
    a.SetHeartbeat(std::chrono::milliseconds(50), std::chrono::milliseconds(300));
    b.SetHeartbeat(std::chrono::milliseconds(50), std::chrono::milliseconds(300));

    DMQ_ASSERT_TRUE(a.Start("B", Link::RecvMode::INTERNAL_BLOCKING, std::chrono::seconds(5)));
    DMQ_ASSERT_TRUE(b.Start("A", Link::RecvMode::INTERNAL_BLOCKING, std::chrono::seconds(5)));
    DMQ_ASSERT_TRUE(WaitFor([&] { return a.IsLinkUp() && b.IsLinkUp(); }, std::chrono::milliseconds(2000)));

    for (int i = 0; i < 20; ++i) {
        auto r = a.Services().template Request<int, int>(PLUS7_ID, i, std::chrono::seconds(2));
        DMQ_ASSERT_TRUE(r && *r.value == i + 7);
    }
    // Idle for a while: the link stays up on heartbeats alone
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    DMQ_ASSERT_TRUE(a.IsLinkUp() && b.IsLinkUp());

    const auto t0 = std::chrono::steady_clock::now();
    a.Stop();
    b.Stop();
    const auto took = std::chrono::steady_clock::now() - t0;
    DMQ_ASSERT_TRUE(took < std::chrono::milliseconds(1500));
    DMQ_ASSERT_TRUE(!a.IsRunning() && !b.IsRunning());
    std::cout << "  INTERNAL_BLOCKING over " << label << ": OK" << std::endl;
    DataBus::ResetForTesting();
}

void TestLinkBlockingMode()
{
    PipeWire wire;
    RunBlockingModeCase<LinkNode<PipeTransport>>("PipeTransport (blocking Receive)",
        [&](LinkNode<PipeTransport>& a, LinkNode<PipeTransport>& b) {
            a.GetTransport().Attach(wire, 0);
            b.GetTransport().Attach(wire, 1);
        });

    TestShm::ControlBlock block;
    RunBlockingModeCase<LinkNode<TestShm>>("ShmRingTransport, no signal (non-blocking Receive)",
        [&](LinkNode<TestShm>& a, LinkNode<TestShm>& b) {
            DMQ_ASSERT_TRUE(a.GetTransport().Create(block, TestShm::Side::A) == 0);
            DMQ_ASSERT_TRUE(b.GetTransport().Create(block, TestShm::Side::B) == 0);
        });
}

} // namespace

// Issue #54: a second Stop() waits for the first one, still running on
// another thread. Held inside it by a request whose CANCELLED completion runs
// on the stopping thread and blocks until released.
void TestLinkConcurrentStop()
{
    DataBus::ResetForTesting();
    Serializer<void(int)> serializer;
    constexpr DelegateRemoteId SILENT_ID = 5401;

    TestShm::ControlBlock block;
    TestShm rawPeer;   // never answers
    auto plink = std::make_unique<LinkNode<TestShm>>();
    auto& link = *plink;
    DMQ_ASSERT_TRUE(rawPeer.Create(block, TestShm::Side::A) == 0);
    DMQ_ASSERT_TRUE(link.GetTransport().Create(block, TestShm::Side::B) == 0);
    link.Services().AddService<int, int>(SILENT_ID, serializer, serializer);
    DMQ_ASSERT_TRUE(link.Start("Silent", LinkNode<TestShm>::RecvMode::INTERNAL_THREAD));

    std::mutex gateMutex;
    std::condition_variable gateCv;
    bool released = false;
    std::atomic<bool> inCallback{false};
    std::atomic<int> callbackStatus{-1};
    auto onResult = MakeDelegate(std::function<void(RequestResult<int>)>(
        [&](RequestResult<int> res) {
            callbackStatus = static_cast<int>(res.status);
            inCallback = true;
            std::unique_lock<std::mutex> lock(gateMutex);
            gateCv.wait(lock, [&] { return released; });
        }));
    DMQ_ASSERT_TRUE((link.Services().RequestAsync<int, int>(SILENT_ID, 1, std::chrono::seconds(30), onResult) != 0));

    std::atomic<bool> firstDone{false}, secondDone{false};
    std::thread first([&] { link.Stop(); firstDone = true; });
    DMQ_ASSERT_TRUE(WaitFor([&] { return inCallback.load(); }, std::chrono::seconds(2)));
    DMQ_ASSERT_TRUE(callbackStatus == static_cast<int>(RequestStatus::CANCELLED));

    std::thread second([&] { link.Stop(); secondDone = true; });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    DMQ_ASSERT_TRUE(!secondDone);   // waiting for the first Stop()
    {
        std::lock_guard<std::mutex> lock(gateMutex);
        released = true;
    }
    gateCv.notify_all();
    // Bounded: a regression fails here instead of hanging in join()
    DMQ_ASSERT_TRUE(WaitFor([&] { return firstDone.load() && secondDone.load(); }, std::chrono::seconds(3)));
    first.join();
    second.join();
    DMQ_ASSERT_TRUE(!link.IsRunning());
    plink.reset();
    rawPeer.Close();
    DataBus::ResetForTesting();
}

int LinkNodeTestMain() {
    std::cout << "Starting LinkNodeTest..." << std::endl;

    Serializer<void(int)> serializer;

    // ------------------------------------------------------------------
    // 1. Bidirectional full-duplex round trip (RecvMode::INTERNAL_THREAD),
    //    UNRELIABLE, order-independent Send()/Receive(), custom thread
    //    names, IsRunning(), and one-shot Start().
    // ------------------------------------------------------------------
    {
        DataBus::ResetForTesting();

        TestShm::ControlBlock block;
        LinkNode<TestShm> linkA;
        LinkNode<TestShm> linkB("Mcu1");

        // Default and custom per-instance thread naming.
        DMQ_ASSERT_TRUE(linkA.GetSendThread().GetThreadName() == "LinkTx");
        DMQ_ASSERT_TRUE(linkA.GetRecvThread().GetThreadName() == "LinkRx");
        DMQ_ASSERT_TRUE(linkB.GetSendThread().GetThreadName() == "Mcu1Tx");
        DMQ_ASSERT_TRUE(linkB.GetRecvThread().GetThreadName() == "Mcu1Rx");

        // Before Start(): not running, Poll() returns -1 (distinct from 0 idle).
        DMQ_ASSERT_TRUE(!linkA.IsRunning());
        DMQ_ASSERT_TRUE(linkA.Poll() == -1);

        DMQ_ASSERT_TRUE(linkA.GetTransport().Create(block, TestShm::Side::A) == 0);
        DMQ_ASSERT_TRUE(linkB.GetTransport().Create(block, TestShm::Side::B) == 0);

        // Send() before Start() on linkA; Receive() after Start() on linkB.
        linkA.Send<int>("ln/a2b", 1001, serializer, Reliability::UNRELIABLE);
        linkB.Send<int>("ln/b2a", 1002, serializer, Reliability::UNRELIABLE);

        DMQ_ASSERT_TRUE(linkA.Start("PeerB", LinkNode<TestShm>::RecvMode::INTERNAL_THREAD,
                                    std::nullopt, std::chrono::milliseconds(5),
                                    std::chrono::milliseconds(50)));
        DMQ_ASSERT_TRUE(linkB.Start("PeerA", LinkNode<TestShm>::RecvMode::INTERNAL_THREAD));
        DMQ_ASSERT_TRUE(linkA.IsRunning());
        // Second Start() while already running returns true (one-shot idempotence).
        DMQ_ASSERT_TRUE(linkA.Start("PeerB", LinkNode<TestShm>::RecvMode::INTERNAL_THREAD));

        linkB.Receive<int>("ln/a2b", 1001, serializer);
        linkA.Receive<int>("ln/b2a", 1002, serializer);

        std::atomic<int> a2bCount{0};
        std::atomic<int> a2bLast{0};
        std::atomic<int> b2aCount{0};
        std::atomic<int> b2aLast{0};

        auto c1 = DataBus::Subscribe<int>("ln/a2b", [&](int v) {
            a2bCount++;
            a2bLast = v;
        });
        auto c2 = DataBus::Subscribe<int>("ln/b2a", [&](int v) {
            b2aCount++;
            b2aLast = v;
        });

        DataBus::Publish<int>("ln/a2b", 111);
        DataBus::Publish<int>("ln/b2a", 222);

        // 1 local synchronous delivery + 1 remote delivery over the shared-memory link.
        DMQ_ASSERT_TRUE(WaitFor([&] { return a2bCount.load() >= 2; }, std::chrono::milliseconds(2000)));
        DMQ_ASSERT_TRUE(WaitFor([&] { return b2aCount.load() >= 2; }, std::chrono::milliseconds(2000)));
        DMQ_ASSERT_TRUE(a2bLast.load() == 111);
        DMQ_ASSERT_TRUE(b2aLast.load() == 222);

        linkA.Stop();
        linkB.Stop();

        DMQ_ASSERT_TRUE(!linkA.IsRunning());
        // Poll() after Stop() returns -1 so EXTERNAL_POLL loops can stop/sleep.
        DMQ_ASSERT_TRUE(linkA.Poll() == -1);
    }

    // ------------------------------------------------------------------
    // 2. RecvMode::EXTERNAL_POLL: caller drives Poll() explicitly.
    // ------------------------------------------------------------------
    {
        DataBus::ResetForTesting();

        TestShm::ControlBlock block;
        LinkNode<TestShm> linkA;
        LinkNode<TestShm> linkB;

        DMQ_ASSERT_TRUE(linkA.GetTransport().Create(block, TestShm::Side::A) == 0);
        DMQ_ASSERT_TRUE(linkB.GetTransport().Create(block, TestShm::Side::B) == 0);

        linkA.Send<int>("ln/poll", 1101, serializer, Reliability::UNRELIABLE);
        linkB.Receive<int>("ln/poll/rx", 1101, serializer);

        DMQ_ASSERT_TRUE(linkA.Start("PeerB", LinkNode<TestShm>::RecvMode::EXTERNAL_POLL));
        DMQ_ASSERT_TRUE(linkB.Start("PeerA", LinkNode<TestShm>::RecvMode::EXTERNAL_POLL));

        // Running with no pending frames -> Poll() returns 0 (idle, distinct from -1).
        DMQ_ASSERT_TRUE(linkB.Poll() == 0);

        std::atomic<int> rxSum{0};
        std::atomic<int> rxCount{0};
        auto c = DataBus::Subscribe<int>("ln/poll/rx", [&](int v) {
            rxSum += v;
            rxCount++;
        });

        DataBus::Publish<int>("ln/poll", 10);
        DataBus::Publish<int>("ln/poll", 20);
        DataBus::Publish<int>("ln/poll", 30);

        int polled = 0;
        bool allArrived = WaitFor([&] {
            const int n = linkB.Poll();
            DMQ_ASSERT_TRUE(n >= 0);
            polled += n;
            return rxCount.load() >= 3;
        }, std::chrono::milliseconds(2000));

        DMQ_ASSERT_TRUE(allArrived);
        DMQ_ASSERT_TRUE(polled == 3);
        DMQ_ASSERT_TRUE(rxSum.load() == 60);

        linkA.Stop();
        linkB.Stop();
        DMQ_ASSERT_TRUE(linkB.Poll() == -1);
    }

    // ------------------------------------------------------------------
    // 3. RELIABLE happy path: ACK flows back over the full-duplex link,
    //    OnPeerSendStatus reports SUCCESS, OnDeliveryFailed never fires.
    // ------------------------------------------------------------------
    {
        DataBus::ResetForTesting();

        TestShm::ControlBlock block;
        LinkNode<TestShm> linkA;
        LinkNode<TestShm> linkB;

        DMQ_ASSERT_TRUE(linkA.GetTransport().Create(block, TestShm::Side::A) == 0);
        DMQ_ASSERT_TRUE(linkB.GetTransport().Create(block, TestShm::Side::B) == 0);

        linkA.Send<int>("ln/rel", 2001, serializer, Reliability::RELIABLE);
        linkB.Receive<int>("ln/rel/rx", 2001, serializer);

        std::atomic<int> successCount{0};
        std::atomic<int> failedCount{0};
        dmq::xstring statusPeer;
        std::mutex peerMtx;

        auto sConn = linkA.OnPeerSendStatus.Connect(dmq::MakeDelegate(
            [&](const dmq::xstring& peer, dmq::DelegateRemoteId, uint16_t,
                dmq::util::TransportMonitor::Status status) {
                if (status == dmq::util::TransportMonitor::Status::SUCCESS) {
                    std::lock_guard<std::mutex> lk(peerMtx);
                    statusPeer = peer;
                    successCount++;
                }
            }));
        auto fConn = linkA.OnDeliveryFailed.Connect(dmq::MakeDelegate(
            [&](const dmq::xstring&, dmq::DelegateRemoteId, uint16_t) { failedCount++; }));

        std::atomic<int> rxVal{0};
        auto subConn = DataBus::Subscribe<int>("ln/rel/rx", [&](int v) { rxVal = v; });

        DMQ_ASSERT_TRUE(linkA.Start("PeerB", LinkNode<TestShm>::RecvMode::INTERNAL_THREAD));
        DMQ_ASSERT_TRUE(linkB.Start("PeerA", LinkNode<TestShm>::RecvMode::INTERNAL_THREAD));

        DataBus::Publish<int>("ln/rel", 42);

        DMQ_ASSERT_TRUE(WaitFor([&] { return rxVal.load() == 42; }, std::chrono::milliseconds(2000)));
        DMQ_ASSERT_TRUE(WaitFor([&] { return successCount.load() >= 1; }, std::chrono::milliseconds(2000)));
        DMQ_ASSERT_TRUE(failedCount.load() == 0);
        {
            std::lock_guard<std::mutex> lk(peerMtx);
            DMQ_ASSERT_TRUE(statusPeer == "PeerB");
        }

        linkA.Stop();
        linkB.Stop();
    }

    // ------------------------------------------------------------------
    // 4. RELIABLE failure path + OnPeerCapExceeded: peer never reads/ACKs,
    //    so retries exhaust and OnDeliveryFailed + OnPeerSendStatus(TIMEOUT)
    //    + OnPeerCapExceeded all fire with peerName="Ghost".
    // ------------------------------------------------------------------
    {
        DataBus::ResetForTesting();

        using CapShm = ShmRingTransport<256, 64>;
        auto block = std::make_unique<CapShm::ControlBlock>();
        LinkNode<CapShm> linkA;
        DMQ_ASSERT_TRUE(linkA.GetTransport().Create(*block, CapShm::Side::A) == 0);

        linkA.Send<int>("ln/dead", 3001, serializer, Reliability::RELIABLE);

        std::atomic<int> timeoutCount{0};
        std::atomic<int> failedCount{0};
        std::atomic<int> capCount{0};
        std::atomic<dmq::DelegateRemoteId> failedId{0};
        dmq::xstring failedPeer;
        std::mutex peerMtx;

        auto sConn = linkA.OnPeerSendStatus.Connect(dmq::MakeDelegate(
            [&](const dmq::xstring&, dmq::DelegateRemoteId, uint16_t,
                dmq::util::TransportMonitor::Status status) {
                if (status == dmq::util::TransportMonitor::Status::TIMEOUT)
                    timeoutCount++;
            }));
        auto fConn = linkA.OnDeliveryFailed.Connect(dmq::MakeDelegate(
            [&](const dmq::xstring& peer, dmq::DelegateRemoteId id, uint16_t) {
                std::lock_guard<std::mutex> lk(peerMtx);
                failedPeer = peer;
                failedId = id;
                failedCount++;
            }));
        auto cConn = linkA.OnPeerCapExceeded.Connect(dmq::MakeDelegate(
            [&](const dmq::xstring&, size_t) { capCount++; }));

        DMQ_ASSERT_TRUE(linkA.Start("Ghost", LinkNode<CapShm>::RecvMode::INTERNAL_THREAD));

        // First publish exercises full retry exhaustion -> OnDeliveryFailed.
        DataBus::Publish<int>("ln/dead", 1);

        DMQ_ASSERT_TRUE(WaitFor([&] { return failedCount.load() >= 1; },
                                std::chrono::milliseconds(15000), std::chrono::milliseconds(50)));
        DMQ_ASSERT_TRUE(timeoutCount.load() >= 1);
        DMQ_ASSERT_TRUE(failedId.load() == 3001);
        {
            std::lock_guard<std::mutex> lk(peerMtx);
            DMQ_ASSERT_TRUE(failedPeer == "Ghost");
        }

        // Flood past MAX_TRANSPORT_MONITOR_PENDING in paced batches (so the
        // send thread drains without hitting FullPolicy::DROP) to trigger
        // OnPeerCapExceeded.
        const int target = static_cast<int>(dmq::MAX_TRANSPORT_MONITOR_PENDING) + 20;
        for (int sent = 0; sent < target; sent += 10) {
            for (int i = 0; i < 10; ++i)
                DataBus::Publish<int>("ln/dead", sent + i);
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }

        DMQ_ASSERT_TRUE(WaitFor([&] { return capCount.load() >= 1; }, std::chrono::milliseconds(3000)));

        linkA.Stop();
    }

    // ------------------------------------------------------------------
    // 5. Delivery::LOCAL vs Delivery::RELAY between two LinkNodes.
    // ------------------------------------------------------------------
    for (Delivery delivery : { Delivery::LOCAL, Delivery::RELAY }) {
        DataBus::ResetForTesting();
        const bool relay = (delivery == Delivery::RELAY);

        TestShm::ControlBlock block1;
        TestShm::ControlBlock block2;

        TestShm srcTransport;
        LinkNode<TestShm> gwIn;
        LinkNode<TestShm> gwOut;
        LinkNode<TestShm> sink;

        DMQ_ASSERT_TRUE(srcTransport.Create(block1, TestShm::Side::A) == 0);
        DMQ_ASSERT_TRUE(gwIn.GetTransport().Create(block1, TestShm::Side::B) == 0);
        DMQ_ASSERT_TRUE(gwOut.GetTransport().Create(block2, TestShm::Side::A) == 0);
        DMQ_ASSERT_TRUE(sink.GetTransport().Create(block2, TestShm::Side::B) == 0);

        gwIn.Receive<int>("ln/relay", 4001, serializer, delivery);
        gwOut.Send<int>("ln/relay", 4001, serializer);
        sink.Receive<int>("ln/relay/sink", 4001, serializer);

        DMQ_ASSERT_TRUE(gwIn.Start("Src", LinkNode<TestShm>::RecvMode::INTERNAL_THREAD));
        DMQ_ASSERT_TRUE(gwOut.Start("Sink", LinkNode<TestShm>::RecvMode::INTERNAL_THREAD));
        DMQ_ASSERT_TRUE(sink.Start("Gw", LinkNode<TestShm>::RecvMode::INTERNAL_THREAD));

        std::atomic<int> gwCount{0};
        std::atomic<int> sinkCount{0};
        auto gwSub = DataBus::Subscribe<int>("ln/relay", [&](int v) { if (v == 55) gwCount++; });
        auto sinkSub = DataBus::Subscribe<int>("ln/relay/sink", [&](int v) { if (v == 55) sinkCount++; });

        Participant source(srcTransport);
        source.AddRemoteTopic("ln/relay", 4001);
        source.Send<int>("ln/relay", 55, serializer);

        DMQ_ASSERT_TRUE(WaitFor([&] { return gwCount.load() >= 1; }, std::chrono::milliseconds(2000)));
        if (relay) {
            DMQ_ASSERT_TRUE(WaitFor([&] { return sinkCount.load() >= 1; }, std::chrono::milliseconds(2000)));
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            DMQ_ASSERT_TRUE(sinkCount.load() == 0);
        }
        DMQ_ASSERT_TRUE(gwCount.load() == 1);

        gwIn.Stop();
        gwOut.Stop();
        sink.Stop();
        srcTransport.Close();
    }

    // ------------------------------------------------------------------
    // 6. Request/reply via LinkNode::Services(): blocking Request,
    //    RequestAsync, and Stop() cancelling an in-flight Request.
    // ------------------------------------------------------------------
    {
        DataBus::ResetForTesting();
        constexpr DelegateRemoteId DOUBLE_ID = 5100;

        TestShm::ControlBlock block;
        LinkNode<TestShm> client;
        LinkNode<TestShm> server;

        DMQ_ASSERT_TRUE(client.GetTransport().Create(block, TestShm::Side::A) == 0);
        DMQ_ASSERT_TRUE(server.GetTransport().Create(block, TestShm::Side::B) == 0);

        client.Services().AddService<int, int>(DOUBLE_ID, serializer, serializer);
        server.Services().AddService<int, int>(DOUBLE_ID, serializer, serializer);
        server.Services().Serve<int, int>(DOUBLE_ID, MakeDelegate(+[](const int& v) {
            return RequestResult<int>(v * 2);
        }));

        DMQ_ASSERT_TRUE(client.Start("Server", LinkNode<TestShm>::RecvMode::INTERNAL_THREAD));
        DMQ_ASSERT_TRUE(server.Start("Client", LinkNode<TestShm>::RecvMode::INTERNAL_THREAD));

        auto r = client.Services().Request<int, int>(DOUBLE_ID, 21, std::chrono::seconds(2));
        DMQ_ASSERT_TRUE(r && *r.value == 42);

        std::atomic<int> asyncValue{0};
        auto onResult = MakeDelegate(std::function<void(RequestResult<int>)>(
            [&](RequestResult<int> res) { asyncValue = res ? *res.value : -1; }));
        DMQ_ASSERT_TRUE((client.Services().RequestAsync<int, int>(DOUBLE_ID, 5, std::chrono::seconds(2), onResult) != 0));
        DMQ_ASSERT_TRUE(WaitFor([&] { return asyncValue.load() != 0; }, std::chrono::seconds(3)));
        DMQ_ASSERT_TRUE(asyncValue.load() == 10);

        // Stop() cancels an in-flight blocking request with CANCELLED.
        server.Stop();
        std::atomic<int> cancelStatus{-1};
        std::thread caller([&] {
            cancelStatus = static_cast<int>(
                client.Services().Request<int, int>(DOUBLE_ID, 1, std::chrono::seconds(10)).status);
        });
        DMQ_ASSERT_TRUE(WaitFor([&] { return client.Services().GetPendingCount() > 0; }, std::chrono::seconds(2)));
        client.Stop();
        caller.join();
        DMQ_ASSERT_TRUE(cancelStatus.load() == static_cast<int>(RequestStatus::CANCELLED));
    }

    // ------------------------------------------------------------------
    // 7. Error reporting, OnDuplicateDropped, and clean Stop() silence.
    // ------------------------------------------------------------------
    {
        DataBus::ResetForTesting();
        DataBus::EnableContinuousErrors(true);

        TestShm::ControlBlock block;
        TestShm rawPeer;
        LinkNode<TestShm> link;

        DMQ_ASSERT_TRUE(rawPeer.Create(block, TestShm::Side::A) == 0);
        DMQ_ASSERT_TRUE(link.GetTransport().Create(block, TestShm::Side::B) == 0);

        link.Receive<int>("ln/dup", 6001, serializer);

        std::atomic<int> noDispatcherCount{0};
        std::atomic<int> transportRecvErrCount{0};
        auto errConn = DataBus::SubscribeError([&](const dmq::xstring&, dmq::DelegateError err) {
            if (err == dmq::DelegateError::ERR_NO_DISPATCHER)
                noDispatcherCount++;
            else if (err == dmq::DelegateError::ERR_TRANSPORT_RECEIVE)
                transportRecvErrCount++;
        });

        std::atomic<int> dupCount{0};
        std::atomic<dmq::DelegateRemoteId> dupId{0};
        auto dupConn = link.OnDuplicateDropped.Connect(dmq::MakeDelegate(
            [&](dmq::DelegateRemoteId id, uint16_t, uint8_t) {
                dupId = id;
                dupCount++;
            }));

        std::atomic<int> deliveredCount{0};
        auto subConn = DataBus::Subscribe<int>("ln/dup", [&](int) { deliveredCount++; });

        DMQ_ASSERT_TRUE(link.Start("RawPeer", LinkNode<TestShm>::RecvMode::INTERNAL_THREAD));

        dmq::ByteWriter payload;
        serializer.Write(payload, 99);

        // Unregistered remoteId -> ERR_NO_DISPATCHER forwarded to DataBus::SubscribeError.
        DMQ_ASSERT_TRUE(rawPeer.Send(payload, DmqHeader(6999, 1)) == 0);
        DMQ_ASSERT_TRUE(WaitFor([&] { return noDispatcherCount.load() >= 1; }, std::chrono::milliseconds(2000)));

        // Duplicate (remoteId=6001, seq=7) -> 1 delivery, 1 OnDuplicateDropped.
        DMQ_ASSERT_TRUE(rawPeer.Send(payload, DmqHeader(6001, 7)) == 0);
        DMQ_ASSERT_TRUE(WaitFor([&] { return deliveredCount.load() >= 1; }, std::chrono::milliseconds(2000)));
        DMQ_ASSERT_TRUE(rawPeer.Send(payload, DmqHeader(6001, 7)) == 0);
        DMQ_ASSERT_TRUE(WaitFor([&] { return dupCount.load() >= 1; }, std::chrono::milliseconds(2000)));
        DMQ_ASSERT_TRUE(dupId.load() == 6001);
        DMQ_ASSERT_TRUE(deliveredCount.load() == 1);

        rawPeer.Close();
        link.Stop();
        DMQ_ASSERT_TRUE(transportRecvErrCount.load() == 0);
        DataBus::EnableContinuousErrors(false);
    }

    // ------------------------------------------------------------------
    // 8. OnSendDropped: full send queue drops outgoing frames under
    //    FullPolicy::DROP and notifies subscribers without faulting.
    // ------------------------------------------------------------------
    {
        DataBus::ResetForTesting();

        LinkNode<GatedSendTransport> link;
        link.GetTransport().Block();
        link.Send<int>("ln/drop", 7001, serializer, Reliability::UNRELIABLE);

        std::atomic<int> droppedCount{0};
        auto dropConn = link.OnSendDropped.Connect(dmq::MakeDelegate(
            [&](size_t) { droppedCount++; }));

        DMQ_ASSERT_TRUE(link.Start("SlowPeer", LinkNode<GatedSendTransport>::RecvMode::EXTERNAL_POLL));

        // First publish blocks inside GatedSendTransport::Send().
        DataBus::Publish<int>("ln/drop", 0);
        DMQ_ASSERT_TRUE(link.GetTransport().WaitUntilInSend(std::chrono::milliseconds(2000)));

        // Overflow the send thread's queue (dmq::DEFAULT_QUEUE_SIZE).
        const int overflowBurst = static_cast<int>(dmq::DEFAULT_QUEUE_SIZE) + 10;
        for (int i = 1; i <= overflowBurst; ++i)
            DataBus::Publish<int>("ln/drop", i);

        DMQ_ASSERT_TRUE(droppedCount.load() >= 1);

        link.GetTransport().Unblock();
        link.Stop();
    }

    // ------------------------------------------------------------------
    // 9. Restart after Stop(): re-open transport and call Start() again on
    //    the same LinkNode instances — topics (RELIABLE/UNRELIABLE) and
    //    Services() registrations survive across reconnects, and RecvMode
    //    can change between sessions.
    // ------------------------------------------------------------------
    {
        DataBus::ResetForTesting();
        constexpr DelegateRemoteId ADD_ONE_ID = 8100;

        LinkNode<TestShm> linkA("RecA");
        LinkNode<TestShm> linkB("RecB");

        linkA.Send<int>("ln/reconn", 8001, serializer, Reliability::RELIABLE);
        linkB.Receive<int>("ln/reconn/rx", 8001, serializer);
        linkA.Services().AddService<int, int>(ADD_ONE_ID, serializer, serializer);
        linkB.Services().AddService<int, int>(ADD_ONE_ID, serializer, serializer);
        linkB.Services().Serve<int, int>(ADD_ONE_ID, MakeDelegate(+[](const int& v) {
            return RequestResult<int>(v + 1);
        }));

        std::atomic<int> rxLast{0};
        std::atomic<int> rxCount{0};
        auto subConn = DataBus::Subscribe<int>("ln/reconn/rx", [&](int v) {
            rxLast = v;
            rxCount++;
        });

        // Session 1: both INTERNAL_THREAD
        {
            TestShm::ControlBlock block1;
            DMQ_ASSERT_TRUE(linkA.GetTransport().Create(block1, TestShm::Side::A) == 0);
            DMQ_ASSERT_TRUE(linkB.GetTransport().Create(block1, TestShm::Side::B) == 0);
            DMQ_ASSERT_TRUE(linkA.Start("PeerB", LinkNode<TestShm>::RecvMode::INTERNAL_THREAD));
            DMQ_ASSERT_TRUE(linkB.Start("PeerA", LinkNode<TestShm>::RecvMode::INTERNAL_THREAD));

            DataBus::Publish<int>("ln/reconn", 10);
            DMQ_ASSERT_TRUE(WaitFor([&] { return rxCount.load() == 1; }, std::chrono::milliseconds(2000)));
            DMQ_ASSERT_TRUE(rxLast.load() == 10);

            auto r1 = linkA.Services().Request<int, int>(ADD_ONE_ID, 41, std::chrono::seconds(2));
            DMQ_ASSERT_TRUE(r1 && *r1.value == 42);

            linkA.Stop();
            linkB.Stop();
            DMQ_ASSERT_TRUE(!linkA.IsRunning());
            DMQ_ASSERT_TRUE(!linkB.IsRunning());
        }

        // Session 2: reconnect on a fresh shared block, switching linkB to EXTERNAL_POLL
        {
            TestShm::ControlBlock block2;
            DMQ_ASSERT_TRUE(linkA.GetTransport().Create(block2, TestShm::Side::A) == 0);
            DMQ_ASSERT_TRUE(linkB.GetTransport().Create(block2, TestShm::Side::B) == 0);
            DMQ_ASSERT_TRUE(linkA.Start("PeerB", LinkNode<TestShm>::RecvMode::INTERNAL_THREAD));
            DMQ_ASSERT_TRUE(linkB.Start("PeerA", LinkNode<TestShm>::RecvMode::EXTERNAL_POLL));
            DMQ_ASSERT_TRUE(linkA.IsRunning());
            DMQ_ASSERT_TRUE(linkB.IsRunning());

            DataBus::Publish<int>("ln/reconn", 20);
            DMQ_ASSERT_TRUE(WaitFor([&] {
                (void)linkB.Poll();
                return rxCount.load() == 2;
            }, std::chrono::milliseconds(2000)));
            DMQ_ASSERT_TRUE(rxLast.load() == 20);

            // Drive linkB.Poll() on a helper thread so blocking Request() completes
            std::atomic<bool> pollStop{false};
            std::thread poller([&] {
                while (!pollStop.load()) {
                    if (linkB.Poll() <= 0)
                        std::this_thread::sleep_for(std::chrono::milliseconds(2));
                }
            });
            auto r2 = linkA.Services().Request<int, int>(ADD_ONE_ID, 99, std::chrono::seconds(2));
            pollStop.store(true);
            poller.join();
            DMQ_ASSERT_TRUE(r2 && *r2.value == 100);

            linkA.Stop();
            linkB.Stop();
        }
    }

    // ------------------------------------------------------------------
    // 10. EXTERNAL_POLL: Stop() waits for a Poll() still in progress on
    //     another thread (held in a subscriber it runs), so the node and its
    //     transport may be destroyed once Stop() returns.
    // ------------------------------------------------------------------
    {
        DataBus::ResetForTesting();

        TestShm::ControlBlock block;
        LinkNode<TestShm> linkA;
        LinkNode<TestShm> linkB;
        DMQ_ASSERT_TRUE(linkA.GetTransport().Create(block, TestShm::Side::A) == 0);
        DMQ_ASSERT_TRUE(linkB.GetTransport().Create(block, TestShm::Side::B) == 0);
        linkA.Send<int>("ln/pollstop", 1111, serializer, Reliability::UNRELIABLE);
        linkB.Receive<int>("ln/pollstop/rx", 1111, serializer);
        DMQ_ASSERT_TRUE(linkA.Start("PeerB", LinkNode<TestShm>::RecvMode::INTERNAL_THREAD));
        DMQ_ASSERT_TRUE(linkB.Start("PeerA", LinkNode<TestShm>::RecvMode::EXTERNAL_POLL));

        std::mutex gateMutex;
        std::condition_variable gateCv;
        bool released = false;
        std::atomic<bool> inHandler{false};
        auto c = DataBus::Subscribe<int>("ln/pollstop/rx", [&](int) {
            inHandler = true;
            std::unique_lock<std::mutex> lock(gateMutex);
            gateCv.wait(lock, [&] { return released; });
        });

        DataBus::Publish<int>("ln/pollstop", 1);
        std::atomic<bool> pollDone{false};
        std::thread poller([&] {
            while (!inHandler.load() && linkB.Poll() >= 0)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            pollDone = true;
        });
        DMQ_ASSERT_TRUE(WaitFor([&] { return inHandler.load(); }, std::chrono::milliseconds(2000)));

        std::atomic<bool> stopDone{false};
        std::thread stopper([&] { linkB.Stop(); stopDone = true; });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        DMQ_ASSERT_TRUE(!stopDone);              // the Poll() is still in its subscriber
        {
            std::lock_guard<std::mutex> lock(gateMutex);
            released = true;
        }
        gateCv.notify_all();
        // Bounded: a regression fails here instead of hanging in join()
        DMQ_ASSERT_TRUE(WaitFor([&] { return pollDone.load() && stopDone.load(); }, std::chrono::milliseconds(3000)));
        poller.join();
        stopper.join();
        DMQ_ASSERT_TRUE(linkB.Poll() == -1);     // stopped
        linkA.Stop();
    }

    TestLinkHeartbeat();
    TestLinkReconnect();
    TestLinkBlockingMode();
    TestLinkConcurrentStop();

    std::cout << "LinkNodeTest PASSED!" << std::endl;
    return 0;
}

#else

int LinkNodeTestMain() {
    return 0;
}

#endif
