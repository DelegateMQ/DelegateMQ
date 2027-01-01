#include "delegate-mq/DelegateMQ.h"
#include <iostream>
#include "UnitTestCommon.h"
#include "delegate-mq/extras/rpc/RemoteDispatcher.h"
#include "delegate-mq/extras/util/RetryMonitor.h"
#include "delegate-mq/extras/util/TransportMonitor.h"
#include "delegate-mq/extras/util/ReliableTransport.h"
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <thread>

using namespace dmq;
using namespace dmq::rpc;
using namespace dmq::transport;
using namespace dmq::util;
using namespace dmq::serialization::serializer;

namespace {

// Minimal in-process ITransport double for RemoteDispatcher's background
// RecvThread loop. Receive() must not spin the CPU at 100% while idle (the
// real transports RemoteDispatcher targets all block), so it sleeps briefly
// and returns "no data" (0, empty stream) each idle poll -- matching how a
// real blocking socket's short receive-timeout poll behaves.
class RDTestTransport : public ITransport {
public:
    std::atomic<int> sendCount{ 0 };
    dmq::DelegateRemoteId lastSendId{ 0 };
    std::string lastSendPayload;
    std::atomic<int> errorOnce{ 0 }; // next N Receive() calls report a transport error
    std::atomic<int> receiveCount{ 0 };

    int Send(const dmq::ByteWriter& os, const DmqHeader& header) override {
        lastSendPayload.assign(os.data(), os.size());
        lastSendId = header.GetId();
        sendCount++;
        return 0;
    }

    int Receive(dmq::ByteReader& is, DmqHeader& header) override {
        receiveCount++;
        is.assign(nullptr, 0);   // nothing until a message arrives (ITransport contract)
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_injectPending) {
                m_injectPending = false;
                is.assign(m_injectPayload.data(), m_injectPayload.size());
                header = DmqHeader(m_injectId, m_injectSeq);
                header.SetNodeId(m_injectNodeId);
                return 0;
            }
        }
        if (errorOnce.load() > 0) {
            errorOnce--;
            return -1;   // at once, as a closed socket does
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        return RECEIVE_NO_DATA; // no data this poll
    }

    // Queue one message for the RecvThread's next Receive() to pick up. Each
    // gets a new sequence number, as from a real sender.
    void InjectMessage(dmq::DelegateRemoteId id, const std::string& payload) {
        InjectMessage(id, payload, m_nextSeq++, 0);
    }

    // The same with a given sequence number and sender: a retry repeats them.
    void InjectMessage(dmq::DelegateRemoteId id, const std::string& payload, uint16_t seq, uint8_t nodeId) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_injectId = id;
        m_injectPayload = payload;
        m_injectSeq = seq;
        m_injectNodeId = nodeId;
        m_injectPending = true;
    }

    // True once the last injected message was picked up.
    bool InjectTaken() {
        std::lock_guard<std::mutex> lock(m_mutex);
        return !m_injectPending;
    }

private:
    std::mutex m_mutex;
    std::string m_injectPayload;
    dmq::DelegateRemoteId m_injectId{ 0 };
    uint16_t m_injectSeq = 0;
    uint8_t m_injectNodeId = 0;
    std::atomic<uint16_t> m_nextSeq{ 1 };
    bool m_injectPending = false;
};

template <typename Pred>
bool WaitFor(Pred pred, std::chrono::milliseconds timeout,
             std::chrono::milliseconds pollInterval = std::chrono::milliseconds(10)) {
    auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(pollInterval);
    }
    return pred();
}

// Send side for the RemoteInvokeWait tests. Never ACKs unless told to: with
// `ackOnSend` = N, the Nth Send() (counting retries) is ACKed by removing it
// from `monitor`, as a real transport does when the peer's ACK arrives. With
// `addOnSend`, Send() registers the message itself, so a fire-and-forget send
// leaves a pending entry that times out. Not for RemoteInvokeWait() without a
// RetryMonitor: the dispatcher registers that send itself.
class AckTestTransport : public ITransport {
public:
    std::atomic<int> sendCount{ 0 };
    int ackOnSend = 0;
    int failOnSend = 0;      // the Nth Send() fails (transport error)
    bool addOnSend = false;
    TransportMonitor* monitor = nullptr;

    int Send(const dmq::ByteWriter&, const DmqHeader& header) override {
        const int n = ++sendCount;
        if (n == failOnSend)
            return -1;
        if (addOnSend && monitor)
            monitor->Add(header.GetSeqNum(), header.GetId());
        if (monitor && n == ackOnSend)
            monitor->Remove(header.GetSeqNum(), header.GetId());
        return 0;
    }
    int Receive(dmq::ByteReader&, DmqHeader&) override {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        return RECEIVE_NO_DATA;
    }
};

// Fails every Send() once Close() (the dispatcher's close handler) has run,
// as a closed socket or serial port does, and counts sends on each side of it.
class CloseTestTransport : public ITransport {
public:
    std::atomic<bool> closed{ false };
    std::atomic<int> sentOpen{ 0 };
    std::atomic<int> sentClosed{ 0 };

    int Send(const dmq::ByteWriter&, const DmqHeader&) override {
        if (closed.load()) {
            sentClosed++;
            return -1;
        }
        sentOpen++;
        return 0;
    }
    int Receive(dmq::ByteReader& is, DmqHeader&) override {
        is.assign(nullptr, 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        return RECEIVE_NO_DATA;
    }
    void Close() { closed = true; }

    // An application's async send, marshaled to the dispatcher's thread
    void SendOne() {
        dmq::ByteWriter os;
        (void)Send(os, DmqHeader(1, 1));   // counted above; the test checks which side
    }
};

void BusyNetworkThread() { std::this_thread::sleep_for(std::chrono::milliseconds(100)); }
void StuckNetworkThread() { std::this_thread::sleep_for(dmq::STOP_FLUSH_TIMEOUT + std::chrono::milliseconds(500)); }

} // namespace

// Attach() -> Start() -> Stop() (and a redundant second Stop(), plus the
// implicit one in ~RemoteDispatcher()) must all be safe. Exercises the
// off-thread marshal branches in both Start() and Stop(), RecvThread's
// startup, and the timeout timer wiring.
static void RemoteDispatcher_AttachStartStop_Lifecycle()
{
    RDTestTransport transport;
    RemoteDispatcher dispatcher;

    dispatcher.Attach(transport, transport);
    // GetSendTransport() is a wrapper that forwards each send to `transport`
    {
        dmq::ByteWriter os;
        DMQ_ASSERT_TRUE(dispatcher.GetSendTransport().Send(os, DmqHeader(9, 1)) == 0);
        DMQ_ASSERT_TRUE(transport.sendCount.load() == 1 && transport.lastSendId == 9);
    }

    dispatcher.Start();
    // Let RecvThread poll at least once and the 100ms timeout timer fire at
    // least once before tearing down.
    std::this_thread::sleep_for(std::chrono::milliseconds(150));

    dispatcher.Stop();
    dispatcher.Stop(); // idempotent -- must not hang or double-join

    std::cout << "RemoteDispatcher_AttachStartStop_Lifecycle() complete!" << std::endl;
}

// RegisterEndpoint(id, RemoteChannel&) + a real message arriving through
// RecvThread -> Incoming() -> the registered endpoint's Invoke(). Sender and
// receiver are separate RemoteChannel<void(int)> instances sharing the same
// test transport, exactly mirroring how two real nodes would exchange a
// message -- the sender's real Send() path produces the payload rather than
// hand-crafting wire bytes.
static void RemoteDispatcher_RegisterEndpoint_DispatchesIncoming()
{
    RDTestTransport transport;
    RemoteDispatcher dispatcher;
    dispatcher.Attach(transport, transport);

    constexpr DelegateRemoteId ID = 77;
    Serializer<void(int)> serRecv;
    Serializer<void(int)> serSend;

    std::atomic<int> received{ 0 };
    RemoteChannel<void(int)> recvChannel(transport, serRecv);
    recvChannel.Bind([&received](int v) { received = v; }, ID);
    dispatcher.RegisterEndpoint(ID, recvChannel);

    RemoteChannel<void(int)> sendChannel(transport, serSend, ID);

    dispatcher.Start();

    sendChannel(123); // real send path -> transport.Send() captures the wire payload
    DMQ_ASSERT_TRUE(transport.sendCount.load() >= 1);
    transport.InjectMessage(transport.lastSendId, transport.lastSendPayload);

    DMQ_ASSERT_TRUE(WaitFor([&] { return received.load() == 123; }, std::chrono::milliseconds(2000)));

    dispatcher.Stop();
    std::cout << "RemoteDispatcher_RegisterEndpoint_DispatchesIncoming() complete!" << std::endl;
}

// RecvThread's non-empty-error branch: a genuine transport fault (not just
// "no data yet") must surface through InternalErrorHandler -> OnError, not
// be silently swallowed or misrouted.
static void RemoteDispatcher_TransportError_FiresOnError()
{
    RDTestTransport transport;
    RemoteDispatcher dispatcher;
    dispatcher.Attach(transport, transport);

    std::atomic<int> errorCount{ 0 };
    dmq::DelegateError lastError{};
    auto conn = dispatcher.OnError.Connect(dmq::MakeDelegate(
        [&](dmq::DelegateRemoteId, dmq::DelegateError err, dmq::DelegateErrorAux) {
            // Write the payload BEFORE the atomic signal, not after: the main
            // thread's WaitFor() below only synchronizes-with writes that are
            // sequenced-before errorCount's increment on this thread. Writing
            // lastError afterward gave the reader no guarantee it would see
            // this write once errorCount.load() >= 1 became visible -- a real
            // data race TSan caught (lastError is plain, not atomic).
            lastError = err;
            errorCount++;
        }));

    transport.errorOnce = 1;
    dispatcher.Start();

    DMQ_ASSERT_TRUE(WaitFor([&] { return errorCount.load() >= 1; }, std::chrono::milliseconds(2000)));
    DMQ_ASSERT_TRUE(lastError == dmq::DelegateError::ERR_TRANSPORT_RECEIVE);

    dispatcher.Stop();
    std::cout << "RemoteDispatcher_TransportError_FiresOnError() complete!" << std::endl;
}

// AttachRetryMonitor() wires an independently-owned RetryMonitor's
// OnDeliveryFailed straight through to the dispatcher's own OnDeliveryFailed
// -- the RetryMonitor/TransportMonitor pair is deliberately NOT the
// dispatcher's internal one (that's the point of the API: the owning class
// supplies its own reliability stack). No Start()/Stop() needed; this tests
// the signal wiring in isolation, same technique as ReliableTransportTests.cpp.
static void RemoteDispatcher_AttachRetryMonitor_ForwardsDeliveryFailed()
{
    RDTestTransport transport;
    RemoteDispatcher dispatcher;
    dispatcher.Attach(transport, transport);

    TransportMonitor monitor(std::chrono::milliseconds(20));
    RetryMonitor retry(transport, monitor, /*maxRetries=*/1);
    dispatcher.AttachRetryMonitor(retry);

    std::atomic<int> failedCount{ 0 };
    auto conn = dispatcher.OnDeliveryFailed.Connect(dmq::MakeDelegate(
        [&](dmq::DelegateRemoteId, uint16_t) { failedCount++; }));

    dmq::ByteWriter os;
    os.write("payload", 7);
    DmqHeader header(/*id=*/5, /*seqNum=*/9);
    retry.SendWithRetry(os, header); // never ACKed -> eventually exhausts its retry budget

    bool failed = false;
    for (int i = 0; i < 6 && !failed; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        monitor.Process();
        failed = failedCount.load() >= 1;
    }
    DMQ_ASSERT_TRUE(failed);

    std::cout << "RemoteDispatcher_AttachRetryMonitor_ForwardsDeliveryFailed() complete!" << std::endl;
}

// With a RetryMonitor attached, a TIMEOUT is a retry in progress, not the
// outcome: an ACK for the retry must make RemoteInvokeWait() return true.
static void RemoteDispatcher_InvokeWait_AckedOnRetry_ReturnsTrue()
{
    AckTestTransport transport;
    RemoteDispatcher dispatcher(std::chrono::milliseconds(50));
    RetryMonitor retry(transport, dispatcher.GetTransportMonitor(), /*maxRetries=*/2);
    ReliableTransport reliable(transport, retry);
    transport.monitor = &dispatcher.GetTransportMonitor();
    transport.ackOnSend = 2;                 // first attempt lost, retry ACKed
    dispatcher.Attach(reliable, transport);
    dispatcher.AttachRetryMonitor(retry);
    dispatcher.Start();

    Serializer<void(int)> ser;
    RemoteChannel<void(int)> channel(dispatcher.GetSendTransport(), ser, 61);
    DMQ_ASSERT_TRUE(dispatcher.RemoteInvokeWait(channel, 5) == true);
    DMQ_ASSERT_TRUE(transport.sendCount.load() == 2);

    dispatcher.Stop();
    std::cout << "RemoteDispatcher_InvokeWait_AckedOnRetry_ReturnsTrue() complete!" << std::endl;
}

// Retries exhausted: RemoteInvokeWait() returns false only once the RetryMonitor
// gives up, after every attempt was sent.
static void RemoteDispatcher_InvokeWait_RetriesExhausted_ReturnsFalse()
{
    AckTestTransport transport;
    RemoteDispatcher dispatcher(std::chrono::milliseconds(50));
    RetryMonitor retry(transport, dispatcher.GetTransportMonitor(), /*maxRetries=*/1);
    ReliableTransport reliable(transport, retry);
    dispatcher.Attach(reliable, transport);
    dispatcher.AttachRetryMonitor(retry);
    dispatcher.Start();

    std::atomic<int> failedCount{ 0 };
    auto conn = dispatcher.OnDeliveryFailed.Connect(dmq::MakeDelegate(
        [&failedCount](dmq::DelegateRemoteId, uint16_t) { failedCount++; }));

    Serializer<void(int)> ser;
    RemoteChannel<void(int)> channel(dispatcher.GetSendTransport(), ser, 62);
    DMQ_ASSERT_TRUE(dispatcher.RemoteInvokeWait(channel, 5) == false);
    DMQ_ASSERT_TRUE(transport.sendCount.load() == 2);   // first attempt + 1 retry
    DMQ_ASSERT_TRUE(failedCount.load() == 1);           // ended on the final failure

    dispatcher.Stop();
    std::cout << "RemoteDispatcher_InvokeWait_RetriesExhausted_ReturnsFalse() complete!" << std::endl;
}

// No RetryMonitor: nothing will resend, so the first TIMEOUT is final and
// RemoteInvokeWait() returns false right away, not after a retry window.
static void RemoteDispatcher_InvokeWait_NoRetryMonitor_FirstTimeoutFinal()
{
    AckTestTransport transport;
    RemoteDispatcher dispatcher(std::chrono::milliseconds(50));
    transport.monitor = &dispatcher.GetTransportMonitor();
    dispatcher.Attach(transport, transport);
    dispatcher.Start();

    Serializer<void(int)> ser;
    RemoteChannel<void(int)> channel(dispatcher.GetSendTransport(), ser, 63);
    auto start = std::chrono::steady_clock::now();
    DMQ_ASSERT_TRUE(dispatcher.RemoteInvokeWait(channel, 5) == false);
    DMQ_ASSERT_TRUE(std::chrono::steady_clock::now() - start < std::chrono::seconds(1));
    DMQ_ASSERT_TRUE(transport.sendCount.load() == 1);

    dispatcher.Stop();
    std::cout << "RemoteDispatcher_InvokeWait_NoRetryMonitor_FirstTimeoutFinal() complete!" << std::endl;
}

// No RetryMonitor and a transport that doesn't register its sends (none does):
// the peer's ACK completes RemoteInvokeWait(), because the dispatcher's send
// transport registers the send itself. It used to time out every time (#86).
static void RemoteDispatcher_InvokeWait_NoRetryMonitor_AckReturnsTrue()
{
    AckTestTransport transport;
    RemoteDispatcher dispatcher(std::chrono::milliseconds(2000));
    transport.monitor = &dispatcher.GetTransportMonitor();
    transport.ackOnSend = 1;   // ACKed inside Send(): before the send returns
    dispatcher.Attach(transport, transport);
    dispatcher.Start();

    Serializer<void(int)> ser;
    RemoteChannel<void(int)> channel(dispatcher.GetSendTransport(), ser, 71);
    const auto start = std::chrono::steady_clock::now();
    DMQ_ASSERT_TRUE(dispatcher.RemoteInvokeWait(channel, 5) == true);
    DMQ_ASSERT_TRUE(std::chrono::steady_clock::now() - start < std::chrono::milliseconds(1000));

    // The next one is ACKed too: nothing was left pending
    transport.ackOnSend = 2;
    DMQ_ASSERT_TRUE(dispatcher.RemoteInvokeWait(channel, 6) == true);

    dispatcher.Stop();
    std::cout << "RemoteDispatcher_InvokeWait_NoRetryMonitor_AckReturnsTrue() complete!" << std::endl;
}

// Only RemoteInvokeWait() sends are registered: a fire-and-forget send through
// GetSendTransport(), never ACKed, reports no TIMEOUT.
static void RemoteDispatcher_NoRetryMonitor_FireAndForgetNotTracked()
{
    AckTestTransport transport;
    RemoteDispatcher dispatcher(std::chrono::milliseconds(50));
    transport.monitor = &dispatcher.GetTransportMonitor();
    dispatcher.Attach(transport, transport);
    std::atomic<int> timeouts{ 0 };
    auto conn = dispatcher.OnStatus.Connect(dmq::MakeDelegate(
        [&](dmq::DelegateRemoteId, uint16_t, TransportMonitor::Status status) {
            if (status == TransportMonitor::Status::TIMEOUT) timeouts++; }));
    dispatcher.Start();

    Serializer<void(int)> ser;
    RemoteChannel<void(int)> channel(dispatcher.GetSendTransport(), ser, 72);
    channel(1);   // from this thread
    dmq::MakeDelegate([&channel]() { channel(2); }, dispatcher.GetThread(), dmq::WAIT_INFINITE)();   // and from the network thread
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    DMQ_ASSERT_TRUE(transport.sendCount.load() == 2);
    DMQ_ASSERT_TRUE(timeouts.load() == 0);

    dispatcher.Stop();
    std::cout << "RemoteDispatcher_NoRetryMonitor_FireAndForgetNotTracked() complete!" << std::endl;
}

// RemoteInvokeWaitFor(): the caller's limit ends the wait early, well before
// the retry window (4 x (200 + 100) ms + 100 ms) runs out.
static void RemoteDispatcher_InvokeWaitFor_CallerLimit()
{
    AckTestTransport transport;
    RemoteDispatcher dispatcher(std::chrono::milliseconds(200));
    RetryMonitor retry(transport, dispatcher.GetTransportMonitor(), /*maxRetries=*/3);
    ReliableTransport reliable(transport, retry);
    dispatcher.Attach(reliable, transport);
    dispatcher.AttachRetryMonitor(retry);
    dispatcher.Start();

    DMQ_ASSERT_TRUE(dispatcher.GetInvokeWaitLimit() == std::chrono::milliseconds(1300));

    Serializer<void(int)> ser;
    RemoteChannel<void(int)> channel(dispatcher.GetSendTransport(), ser, 64);
    auto start = std::chrono::steady_clock::now();
    DMQ_ASSERT_TRUE(dispatcher.RemoteInvokeWaitFor(channel, std::chrono::milliseconds(50), 5) == false);
    DMQ_ASSERT_TRUE(std::chrono::steady_clock::now() - start < std::chrono::milliseconds(500));

    dispatcher.Stop();
    std::cout << "RemoteDispatcher_InvokeWaitFor_CallerLimit() complete!" << std::endl;
}

// Unknown remote ID must surface ERR_NO_DISPATCHER through OnError instead of
// being silently dropped in Incoming().
static void RemoteDispatcher_UnknownId_FiresOnError()
{
    RDTestTransport transport;
    RemoteDispatcher dispatcher;
    dispatcher.Attach(transport, transport);

    std::atomic<int> errorCount{ 0 };
    dmq::DelegateRemoteId lastId{ 0 };
    dmq::DelegateError lastError{};
    auto conn = dispatcher.OnError.Connect(dmq::MakeDelegate(
        [&](dmq::DelegateRemoteId id, dmq::DelegateError err, dmq::DelegateErrorAux) {
            lastId = id;
            lastError = err;
            errorCount++;
        }));

    dispatcher.Start();
    transport.InjectMessage(999, "abc");

    DMQ_ASSERT_TRUE(WaitFor([&] { return errorCount.load() >= 1; }, std::chrono::milliseconds(2000)));
    DMQ_ASSERT_TRUE(lastId == 999);
    DMQ_ASSERT_TRUE(lastError == dmq::DelegateError::ERR_NO_DISPATCHER);

    dispatcher.Stop();
    std::cout << "RemoteDispatcher_UnknownId_FiresOnError() complete!" << std::endl;
}

// 0-byte payload (void() remote call) must dispatch to its registered endpoint
// rather than being dropped by a received.size() > 0 check.
static void RemoteDispatcher_ZeroBytePayload_Dispatches()
{
    RDTestTransport transport;
    RemoteDispatcher dispatcher;
    dispatcher.Attach(transport, transport);

    constexpr DelegateRemoteId VOID_ID = 88;
    Serializer<void()> serVoid;
    std::atomic<int> called{ 0 };
    RemoteChannel<void()> recvChannel(transport, serVoid);
    recvChannel.Bind([&called]() { called++; }, VOID_ID);
    dispatcher.RegisterEndpoint(VOID_ID, recvChannel);

    dispatcher.Start();
    transport.InjectMessage(VOID_ID, "");

    DMQ_ASSERT_TRUE(WaitFor([&] { return called.load() >= 1; }, std::chrono::milliseconds(2000)));

    dispatcher.Stop();
    std::cout << "RemoteDispatcher_ZeroBytePayload_Dispatches() complete!" << std::endl;
}

// Regression (F4 network demo on hardware): a send queued on the network
// thread just before Stop() ran after Stop() had closed the transport, failed,
// and was reported as a delivery failure; the peer never got it. Stop() now
// lets queued sends go out before it closes the transports.
static void RemoteDispatcher_Stop_SendsQueuedBeforeClosing()
{
    CloseTestTransport transport;
    RemoteDispatcher dispatcher;
    dispatcher.Attach(transport, transport);
    dispatcher.SetCloseHandler(dmq::MakeDelegate(&transport, &CloseTestTransport::Close));
    dispatcher.Start();

    // Keep the network thread busy so the send is still queued when Stop() starts
    dmq::MakeDelegate(&BusyNetworkThread, dispatcher.GetThread())();
    dmq::MakeDelegate(&transport, &CloseTestTransport::SendOne, dispatcher.GetThread())();
    dispatcher.Stop();

    DMQ_ASSERT_TRUE(transport.closed.load());
    DMQ_ASSERT_TRUE(transport.sentOpen.load() == 1);
    DMQ_ASSERT_TRUE(transport.sentClosed.load() == 0);

    std::cout << "RemoteDispatcher_Stop_SendsQueuedBeforeClosing() complete!" << std::endl;
}

// The flush is bounded: a network thread busy past DMQ_STOP_FLUSH_TIMEOUT doesn't
// keep Stop() from closing the transports. The send still queued then fails on
// the closed transport (reported by its own path), as before the flush existed.
static void RemoteDispatcher_Stop_FlushTimesOut_ClosesAnyway()
{
    CloseTestTransport transport;
    RemoteDispatcher dispatcher;
    dispatcher.Attach(transport, transport);
    dispatcher.SetCloseHandler(dmq::MakeDelegate(&transport, &CloseTestTransport::Close));
    dispatcher.Start();

    dmq::MakeDelegate(&StuckNetworkThread, dispatcher.GetThread())();
    dmq::MakeDelegate(&transport, &CloseTestTransport::SendOne, dispatcher.GetThread())();
    std::atomic<bool> closedBeforeStuckEnded{ false };
    std::thread watcher([&]() {
        // The transport must close while the network thread is still stuck
        WaitFor([&]() { return transport.closed.load(); }, dmq::STOP_FLUSH_TIMEOUT + std::chrono::milliseconds(400));
        closedBeforeStuckEnded = transport.closed.load() && transport.sentOpen.load() == 0;
    });
    dispatcher.Stop();
    watcher.join();

    DMQ_ASSERT_TRUE(closedBeforeStuckEnded.load());
    // The transport closed at STOP_FLUSH_TIMEOUT while the network thread was
    // still stuck; then Stop() waited for that thread to run what was queued
    // (the send, on the closed transport) and exit
    DMQ_ASSERT_TRUE(transport.sentOpen.load() == 0);
    DMQ_ASSERT_TRUE(transport.sentClosed.load() == 1);

    std::cout << "RemoteDispatcher_Stop_FlushTimesOut_ClosesAnyway() complete!" << std::endl;
}

// A send error from an earlier call (never read with GetError()) must not make
// a later, good RemoteInvokeWait() report failure. The error used to stick in
// the channel and was read as this call's result.
static void RemoteDispatcher_InvokeWait_EarlierErrorDoesNotFailNextCall()
{
    AckTestTransport transport;
    RemoteDispatcher dispatcher(std::chrono::milliseconds(200));
    transport.monitor = &dispatcher.GetTransportMonitor();
    transport.failOnSend = 1;    // the fire-and-forget send fails
    transport.ackOnSend = 2;     // the RemoteInvokeWait() send is ACKed
    dispatcher.Attach(transport, transport);
    dispatcher.Start();

    Serializer<void(int)> ser;
    RemoteChannel<void(int)> channel(dispatcher.GetSendTransport(), ser, 64);
    std::atomic<int> errors{ 0 };
    channel.SetErrorHandler(dmq::MakeDelegate(
        [&](dmq::DelegateRemoteId, dmq::DelegateError err, dmq::DelegateErrorAux) {
            if (err != dmq::DelegateError::SUCCESS) errors++; }));

    channel(1);   // fails, reported to the handler; GetError() never read
    DMQ_ASSERT_TRUE(errors.load() == 1);
    DMQ_ASSERT_TRUE(dispatcher.RemoteInvokeWait(channel, 2) == true);

    dispatcher.Stop();
    std::cout << "RemoteDispatcher_InvokeWait_EarlierErrorDoesNotFailNextCall() complete!" << std::endl;
}

// A send that fails returns false at once: no wait, and no stale ACK for an
// earlier sequence number can be taken as its own. No error handler is set:
// the error used to be thrown on the network thread, ending the program.
static void RemoteDispatcher_InvokeWait_FailedSendReturnsFalseAtOnce()
{
    AckTestTransport transport;
    RemoteDispatcher dispatcher(std::chrono::milliseconds(2000));
    transport.monitor = &dispatcher.GetTransportMonitor();
    transport.failOnSend = 1;
    dispatcher.Attach(transport, transport);
    dispatcher.Start();

    Serializer<void(int)> ser;
    RemoteChannel<void(int)> channel(dispatcher.GetSendTransport(), ser, 65);
    const auto start = std::chrono::steady_clock::now();
    DMQ_ASSERT_TRUE(dispatcher.RemoteInvokeWait(channel, 5) == false);
    DMQ_ASSERT_TRUE(std::chrono::steady_clock::now() - start < std::chrono::milliseconds(1000));
    DMQ_ASSERT_TRUE(channel.GetError() == dmq::DelegateError::ERR_DISPATCH);   // still recorded

    dispatcher.Stop();
    std::cout << "RemoteDispatcher_InvokeWait_FailedSendReturnsFalseAtOnce() complete!" << std::endl;
}

// RemoteInvokeWait() with lvalue arguments, and on a const T& signature. Both
// failed to compile: the argument types were deduced twice and conflicted.
static void RemoteDispatcher_InvokeWait_LvalueAndConstRefArgs()
{
    AckTestTransport transport;
    RemoteDispatcher dispatcher(std::chrono::milliseconds(200));
    transport.monitor = &dispatcher.GetTransportMonitor();
    transport.ackOnSend = 1;
    dispatcher.Attach(transport, transport);
    dispatcher.Start();

    Serializer<void(int)> ser;
    RemoteChannel<void(int)> channel(dispatcher.GetSendTransport(), ser, 66);
    int value = 7;
    DMQ_ASSERT_TRUE(dispatcher.RemoteInvokeWait(channel, value) == true);

    transport.ackOnSend = 2;
    Serializer<void(const std::string&)> strSer;
    RemoteChannel<void(const std::string&)> strChannel(dispatcher.GetSendTransport(), strSer, 67);
    const std::string text = "hello";
    DMQ_ASSERT_TRUE(dispatcher.RemoteInvokeWaitFor(strChannel, std::chrono::milliseconds(2000), text) == true);

    dispatcher.Stop();
    std::cout << "RemoteDispatcher_InvokeWait_LvalueAndConstRefArgs() complete!" << std::endl;
}

// UnregisterEndpoint(): the endpoint is no longer called, and a later message
// for its id is reported as ERR_NO_DISPATCHER. OnError never fires with SUCCESS
// (a registered channel's handler is called with it after every good send).
static void RemoteDispatcher_UnregisterEndpoint_StopsDelivery()
{
    RDTestTransport transport;
    RemoteDispatcher dispatcher;
    dispatcher.Attach(transport, transport);

    constexpr DelegateRemoteId ID = 78;
    Serializer<void(int)> serRecv;
    Serializer<void(int)> serSend;
    std::atomic<int> received{ 0 };
    RemoteChannel<void(int)> recvChannel(transport, serRecv);
    recvChannel.Bind([&received](int) { received++; }, ID);
    dispatcher.RegisterEndpoint(ID, recvChannel);

    std::atomic<int> successReports{ 0 };
    std::atomic<int> noDispatcher{ 0 };
    auto conn = dispatcher.OnError.Connect(dmq::MakeDelegate(
        [&](dmq::DelegateRemoteId, dmq::DelegateError err, dmq::DelegateErrorAux) {
            if (err == dmq::DelegateError::SUCCESS) successReports++;
            if (err == dmq::DelegateError::ERR_NO_DISPATCHER) noDispatcher++;
        }));

    RemoteChannel<void(int)> sendChannel(transport, serSend, ID);
    dispatcher.RegisterEndpoint(79, sendChannel);   // wires its handler to OnError
    dispatcher.Start();

    sendChannel(1);
    transport.InjectMessage(transport.lastSendId, transport.lastSendPayload);
    DMQ_ASSERT_TRUE(WaitFor([&] { return received.load() == 1; }, std::chrono::milliseconds(2000)));

    dispatcher.UnregisterEndpoint(ID);
    transport.InjectMessage(ID, transport.lastSendPayload);
    DMQ_ASSERT_TRUE(WaitFor([&] { return noDispatcher.load() == 1; }, std::chrono::milliseconds(2000)));
    DMQ_ASSERT_TRUE(received.load() == 1);
    DMQ_ASSERT_TRUE(successReports.load() == 0);

    dispatcher.UnregisterEndpoint(ID);   // not registered: ignored
    dispatcher.Stop();
    std::cout << "RemoteDispatcher_UnregisterEndpoint_StopsDelivery() complete!" << std::endl;
}

// Issue #101: a retry whose original was delivered (only the ACK was lost)
// reuses the sequence number. The endpoint runs once; the drop is counted and
// signalled. The same number from another sender, and a new number, pass.
static void RemoteDispatcher_Duplicate_DeliveredOnce()
{
    RDTestTransport transport;
    RemoteDispatcher dispatcher;
    dispatcher.Attach(transport, transport);

    constexpr DelegateRemoteId ID = 90;
    Serializer<void(int)> serRecv;
    Serializer<void(int)> serSend;
    std::atomic<int> received{ 0 };
    RemoteChannel<void(int)> recvChannel(transport, serRecv);
    recvChannel.Bind([&received](int) { received++; }, ID);
    dispatcher.RegisterEndpoint(ID, recvChannel);

    std::atomic<int> dropped{ 0 };
    std::atomic<uint16_t> droppedSeq{ 0 };
    std::atomic<uint8_t> droppedNode{ 0 };
    auto dupConn = dispatcher.OnDuplicateDropped.Connect(dmq::MakeDelegate(
        [&](dmq::DelegateRemoteId id, uint16_t seq, uint8_t node) {
            if (id == ID) { droppedSeq = seq; droppedNode = node; dropped++; }
        }));

    RemoteChannel<void(int)> sendChannel(transport, serSend, ID);
    dispatcher.Start();
    sendChannel(7);
    const std::string payload = transport.lastSendPayload;

    auto inject = [&](uint16_t seq, uint8_t node) {
        DMQ_ASSERT_TRUE(WaitFor([&] { return transport.InjectTaken(); }, std::chrono::milliseconds(2000)));
        transport.InjectMessage(ID, payload, seq, node);
        DMQ_ASSERT_TRUE(WaitFor([&] { return transport.InjectTaken(); }, std::chrono::milliseconds(2000)));
    };

    inject(500, 3);
    DMQ_ASSERT_TRUE(WaitFor([&] { return received.load() == 1; }, std::chrono::milliseconds(2000)));

    inject(500, 3);     // the retry
    DMQ_ASSERT_TRUE(WaitFor([&] { return dropped.load() == 1; }, std::chrono::milliseconds(2000)));
    DMQ_ASSERT_TRUE(droppedSeq.load() == 500 && droppedNode.load() == 3);
    DMQ_ASSERT_TRUE(dispatcher.DuplicatesDropped() == 1);

    inject(500, 4);     // another sender, same number
    DMQ_ASSERT_TRUE(WaitFor([&] { return received.load() == 2; }, std::chrono::milliseconds(2000)));
    inject(501, 3);     // the next message
    DMQ_ASSERT_TRUE(WaitFor([&] { return received.load() == 3; }, std::chrono::milliseconds(2000)));

    dispatcher.Stop();
    DMQ_ASSERT_TRUE(received.load() == 3);
    DMQ_ASSERT_TRUE(dropped.load() == 1);
    std::cout << "RemoteDispatcher_Duplicate_DeliveredOnce() complete!" << std::endl;
}

// Senders left at node ID 0 share one history, so their real messages can be
// dropped as each other's retries: the first such drop logs one warning.
std::atomic<int> g_nodeZeroWarnings{ 0 };
static void CaptureNodeZeroWarning(dmq::LogLevel level, const char* tag, const char* msg)
{
    if (level == dmq::LogLevel::WRN && tag && std::string(tag) == "RemoteDispatcher"
        && msg && std::string(msg).find("node ID 0") != std::string::npos)
        g_nodeZeroWarnings++;
}

static void RemoteDispatcher_Duplicate_NodeZeroWarnsOnce()
{
    RDTestTransport transport;
    RemoteDispatcher dispatcher;
    dispatcher.Attach(transport, transport);

    constexpr DelegateRemoteId ID = 92;
    Serializer<void(int)> serRecv;
    Serializer<void(int)> serSend;
    std::atomic<int> received{ 0 };
    RemoteChannel<void(int)> recvChannel(transport, serRecv);
    recvChannel.Bind([&received](int) { received++; }, ID);
    dispatcher.RegisterEndpoint(ID, recvChannel);

    const dmq::LogHandler previous = dmq::GetLogHandler();
    g_nodeZeroWarnings = 0;
    const uint32_t truncatedBefore = dmq::GetLogTruncatedCount();
    dmq::SetLogHandler(&CaptureNodeZeroWarning);

    RemoteChannel<void(int)> sendChannel(transport, serSend, ID);
    dispatcher.Start();
    sendChannel(7);
    const std::string payload = transport.lastSendPayload;

    // The longest sequence number: the warning still fits DMQ_LOG_LINE_SIZE
    transport.InjectMessage(ID, payload, 65535, 0);
    DMQ_ASSERT_TRUE(WaitFor([&] { return received.load() == 1; }, std::chrono::milliseconds(2000)));
    for (int i = 0; i < 2; ++i) {
        transport.InjectMessage(ID, payload, 65535, 0);
        DMQ_ASSERT_TRUE(WaitFor([&] { return dispatcher.DuplicatesDropped() == static_cast<uint32_t>(i + 1); },
                                std::chrono::milliseconds(2000)));
    }

    dispatcher.Stop();
    dmq::SetLogHandler(previous);
    DMQ_ASSERT_TRUE(received.load() == 1);
    DMQ_ASSERT_TRUE(g_nodeZeroWarnings.load() == 1);
    DMQ_ASSERT_TRUE(dmq::GetLogTruncatedCount() == truncatedBefore);
    std::cout << "RemoteDispatcher_Duplicate_NodeZeroWarnsOnce() complete!" << std::endl;
}

// A full history table that drops a live history says so once per drop, through
// OnError and dmq::SetErrorHandler. It says so after the endpoint ran, so the
// handler may unregister and destroy the endpoint.
std::atomic<int> g_fullTableReports{ 0 };
std::atomic<int> g_fullTableAux{ 0 };
static void CaptureFullTable(const dmq::ErrorEvent& info)
{
    if (info.source == dmq::ErrorSource::REMOTE
        && info.code == static_cast<int>(dmq::DelegateError::ERR_CAPACITY_EXCEEDED)) {
        g_fullTableAux = static_cast<int>(info.aux);
        g_fullTableReports++;
    }
}

static void RemoteDispatcher_Duplicate_FullTableReported()
{
    RDTestTransport transport;
    RemoteDispatcher dispatcher;
    dispatcher.Attach(transport, transport);

    constexpr DelegateRemoteId ID = 93;
    Serializer<void(int)> serRecv;
    Serializer<void(int)> serSend;
    std::atomic<int> received{ 0 };
    auto recvChannel = std::make_unique<RemoteChannel<void(int)>>(transport, serRecv);
    recvChannel->Bind([&received](int) { received++; }, ID);
    dispatcher.RegisterEndpoint(ID, *recvChannel);

    static_assert(dmq::SEQ_HISTORY_MAX_KEYS < 255, "test uses one node ID per history");
    const int senders = static_cast<int>(dmq::SEQ_HISTORY_MAX_KEYS) + 1;
    std::atomic<int> errors{ 0 };
    std::atomic<int> errorAux{ 0 };
    std::atomic<int> receivedAtError{ 0 };
    auto errConn = dispatcher.OnError.Connect(dmq::MakeDelegate(
        [&](dmq::DelegateRemoteId id, dmq::DelegateError err, dmq::DelegateErrorAux aux) {
            if (id == ID && err == dmq::DelegateError::ERR_CAPACITY_EXCEEDED) {
                receivedAtError = received.load();
                errorAux = static_cast<int>(aux);
                dispatcher.UnregisterEndpoint(ID);
                recvChannel.reset();
                errors++;
            }
        }));
    g_fullTableReports = 0;
    const dmq::ErrorHandler previous = dmq::GetErrorHandler();
    dmq::SetErrorHandler(&CaptureFullTable);

    RemoteChannel<void(int)> sendChannel(transport, serSend, ID);
    dispatcher.Start();
    sendChannel(7);
    const std::string payload = transport.lastSendPayload;

    for (int node = 1; node <= senders; ++node) {
        DMQ_ASSERT_TRUE(errors.load() == 0);
        transport.InjectMessage(ID, payload, 1, static_cast<uint8_t>(node));
        DMQ_ASSERT_TRUE(WaitFor([&] { return received.load() == node; }, std::chrono::milliseconds(2000)));
    }
    DMQ_ASSERT_TRUE(WaitFor([&] { return errors.load() == 1; }, std::chrono::milliseconds(2000)));

    dispatcher.Stop();
    dmq::SetErrorHandler(previous);
    DMQ_ASSERT_TRUE(receivedAtError.load() == senders);     // delivered first
    DMQ_ASSERT_TRUE(errorAux.load() == senders);            // the new sender's node ID
    DMQ_ASSERT_TRUE(g_fullTableReports.load() == 1 && g_fullTableAux.load() == senders);
    DMQ_ASSERT_TRUE(dispatcher.DuplicatesDropped() == 0);
    std::cout << "RemoteDispatcher_Duplicate_FullTableReported() complete!" << std::endl;
}

// SetSeqHistoryExpiry(0) turns the filter off: a repeat reaches the endpoint.
static void RemoteDispatcher_Duplicate_ZeroExpiryDelivers()
{
    RDTestTransport transport;
    RemoteDispatcher dispatcher;
    dispatcher.Attach(transport, transport);
    dispatcher.SetSeqHistoryExpiry(dmq::Duration::zero());

    constexpr DelegateRemoteId ID = 91;
    Serializer<void(int)> serRecv;
    Serializer<void(int)> serSend;
    std::atomic<int> received{ 0 };
    RemoteChannel<void(int)> recvChannel(transport, serRecv);
    recvChannel.Bind([&received](int) { received++; }, ID);
    dispatcher.RegisterEndpoint(ID, recvChannel);

    RemoteChannel<void(int)> sendChannel(transport, serSend, ID);
    dispatcher.Start();
    sendChannel(7);
    const std::string payload = transport.lastSendPayload;

    transport.InjectMessage(ID, payload, 42, 1);
    DMQ_ASSERT_TRUE(WaitFor([&] { return received.load() == 1; }, std::chrono::milliseconds(2000)));
    transport.InjectMessage(ID, payload, 42, 1);
    DMQ_ASSERT_TRUE(WaitFor([&] { return received.load() == 2; }, std::chrono::milliseconds(2000)));
    DMQ_ASSERT_TRUE(dispatcher.DuplicatesDropped() == 0);

    dispatcher.Stop();
    std::cout << "RemoteDispatcher_Duplicate_ZeroExpiryDelivers() complete!" << std::endl;
}

// A transport whose Receive() fails at once every time: reported once, and the
// receive thread waits between calls instead of spinning.
static void RemoteDispatcher_ReceiveFailing_ReportedOnceNoSpin()
{
    RDTestTransport transport;
    RemoteDispatcher dispatcher;
    dispatcher.Attach(transport, transport);

    std::atomic<int> errorCount{ 0 };
    auto conn = dispatcher.OnError.Connect(dmq::MakeDelegate(
        [&](dmq::DelegateRemoteId, dmq::DelegateError err, dmq::DelegateErrorAux) {
            if (err == dmq::DelegateError::ERR_TRANSPORT_RECEIVE) errorCount++; }));

    transport.errorOnce = 1000000;
    dispatcher.Start();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    const int calls = transport.receiveCount.load();
    const auto start = std::chrono::steady_clock::now();
    dispatcher.Stop();   // ends the retry wait early

    DMQ_ASSERT_TRUE(errorCount.load() == 1);
    // About one call per DMQ_REMOTE_DISPATCHER_RECV_RETRY_MS (100 ms); a spin
    // would be many thousands
    DMQ_ASSERT_TRUE(calls >= 2 && calls <= 20);
    DMQ_ASSERT_TRUE(std::chrono::steady_clock::now() - start < std::chrono::milliseconds(1000));
    std::cout << "RemoteDispatcher_ReceiveFailing_ReportedOnceNoSpin() complete!" << std::endl;
}


// A failed Receive() followed by idle polls (RECEIVE_NO_DATA) ends the run of
// failures: the next failure is reported too. Only a message used to end it.
static void RemoteDispatcher_ReceiveFailing_IdleEndsRun()
{
    RDTestTransport transport;
    RemoteDispatcher dispatcher;
    dispatcher.Attach(transport, transport);

    std::atomic<int> errorCount{ 0 };
    auto conn = dispatcher.OnError.Connect(dmq::MakeDelegate(
        [&](dmq::DelegateRemoteId, dmq::DelegateError err, dmq::DelegateErrorAux) {
            if (err == dmq::DelegateError::ERR_TRANSPORT_RECEIVE) errorCount++; }));

    transport.errorOnce = 1;
    dispatcher.Start();
    DMQ_ASSERT_TRUE(WaitFor([&] { return errorCount.load() == 1; }, std::chrono::milliseconds(2000)));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));   // retry wait, then idle polls
    transport.errorOnce = 1;
    DMQ_ASSERT_TRUE(WaitFor([&] { return errorCount.load() == 2; }, std::chrono::milliseconds(2000)));

    dispatcher.Stop();
    std::cout << "RemoteDispatcher_ReceiveFailing_IdleEndsRun() complete!" << std::endl;
}

// After Stop() returns nothing runs on the network thread: a call posted to it
// is refused, and the ACK timer no longer fires (its Timeout() would reach the
// transports and RetryMonitor the owner destroys next). UnregisterEndpoint()
// after Stop() returns at once.
static void RemoteDispatcher_Stop_EndsNetworkThread()
{
    AckTestTransport transport;
    RemoteDispatcher dispatcher(std::chrono::milliseconds(100));
    transport.monitor = &dispatcher.GetTransportMonitor();
    transport.addOnSend = true;   // pending, never ACKed: Timeout() has work
    dispatcher.Attach(transport, transport);

    Serializer<void(int)> ser;
    RemoteChannel<void(int)> channel(dispatcher.GetSendTransport(), ser, 70);
    dispatcher.RegisterEndpoint(70, channel);
    std::atomic<int> timeouts{ 0 };
    auto conn = dispatcher.OnStatus.Connect(dmq::MakeDelegate(
        [&](dmq::DelegateRemoteId, uint16_t, TransportMonitor::Status status) {
            if (status == TransportMonitor::Status::TIMEOUT) timeouts++; }));
    dispatcher.Start();

    channel(1);
    dispatcher.Stop();
    const int timeoutsAtStop = timeouts.load();
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    DMQ_ASSERT_TRUE(timeouts.load() == timeoutsAtStop);

    std::atomic<int> ran{ 0 };
    dmq::MakeDelegate([&ran]() { ran++; }, dispatcher.GetThread()).AsyncInvoke();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    DMQ_ASSERT_TRUE(ran.load() == 0);

    const auto start = std::chrono::steady_clock::now();
    dispatcher.UnregisterEndpoint(70);
    DMQ_ASSERT_TRUE(std::chrono::steady_clock::now() - start < std::chrono::milliseconds(500));
    std::cout << "RemoteDispatcher_Stop_EndsNetworkThread() complete!" << std::endl;
}

// UnregisterEndpoint() from an OnError handler on the receive thread, while
// another thread is in Stop(): it returns at once instead of waiting on the
// network thread and the lock Stop() holds while it joins the receive thread.
static void RemoteDispatcher_UnregisterFromRecvThread_NoDeadlock()
{
    RDTestTransport transport;
    RemoteDispatcher dispatcher;
    dispatcher.Attach(transport, transport);

    Serializer<void(int)> ser;
    RemoteChannel<void(int)> channel(transport, ser);
    channel.Bind([](int) {}, 71);
    dispatcher.RegisterEndpoint(71, channel);
    std::atomic<bool> inHandler{ false };
    std::atomic<bool> stopping{ false };
    std::atomic<int> unregistered{ 0 };
    auto conn = dispatcher.OnError.Connect(dmq::MakeDelegate(
        [&](dmq::DelegateRemoteId, dmq::DelegateError err, dmq::DelegateErrorAux) {
            if (err != dmq::DelegateError::ERR_TRANSPORT_RECEIVE) return;
            inHandler = true;
            WaitFor([&] { return stopping.load(); }, std::chrono::milliseconds(2000));
            std::this_thread::sleep_for(std::chrono::milliseconds(50));   // Stop() is joining us
            dispatcher.UnregisterEndpoint(71);
            unregistered++;
        }));

    transport.errorOnce = 1;   // reported on the receive thread
    dispatcher.Start();
    DMQ_ASSERT_TRUE(WaitFor([&] { return inHandler.load(); }, std::chrono::milliseconds(2000)));
    std::thread stopper([&] { stopping = true; dispatcher.Stop(); });
    stopper.join();
    DMQ_ASSERT_TRUE(unregistered.load() == 1);
    std::cout << "RemoteDispatcher_UnregisterFromRecvThread_NoDeadlock() complete!" << std::endl;
}

void RemoteDispatcherTests()
{
    RemoteDispatcher_Stop_SendsQueuedBeforeClosing();
    RemoteDispatcher_Stop_FlushTimesOut_ClosesAnyway();
    RemoteDispatcher_AttachStartStop_Lifecycle();
    RemoteDispatcher_RegisterEndpoint_DispatchesIncoming();
    RemoteDispatcher_TransportError_FiresOnError();
    RemoteDispatcher_UnknownId_FiresOnError();
    RemoteDispatcher_ZeroBytePayload_Dispatches();
    RemoteDispatcher_AttachRetryMonitor_ForwardsDeliveryFailed();
    RemoteDispatcher_InvokeWait_AckedOnRetry_ReturnsTrue();
    RemoteDispatcher_InvokeWait_RetriesExhausted_ReturnsFalse();
    RemoteDispatcher_InvokeWait_NoRetryMonitor_FirstTimeoutFinal();
    RemoteDispatcher_InvokeWait_NoRetryMonitor_AckReturnsTrue();
    RemoteDispatcher_NoRetryMonitor_FireAndForgetNotTracked();
    RemoteDispatcher_InvokeWaitFor_CallerLimit();
    RemoteDispatcher_InvokeWait_EarlierErrorDoesNotFailNextCall();
    RemoteDispatcher_InvokeWait_FailedSendReturnsFalseAtOnce();
    RemoteDispatcher_InvokeWait_LvalueAndConstRefArgs();
    RemoteDispatcher_UnregisterEndpoint_StopsDelivery();
    RemoteDispatcher_Duplicate_DeliveredOnce();
    RemoteDispatcher_Duplicate_ZeroExpiryDelivers();
    RemoteDispatcher_Duplicate_NodeZeroWarnsOnce();
    RemoteDispatcher_Duplicate_FullTableReported();
    RemoteDispatcher_ReceiveFailing_ReportedOnceNoSpin();
    RemoteDispatcher_ReceiveFailing_IdleEndsRun();
    RemoteDispatcher_Stop_EndsNetworkThread();
    RemoteDispatcher_UnregisterFromRecvThread_NoDeadlock();

    std::cout << "RemoteDispatcherTests() complete!" << std::endl;
}
