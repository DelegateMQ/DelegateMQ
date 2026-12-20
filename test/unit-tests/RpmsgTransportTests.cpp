// Unit tests for OpenAmpRpmsgTransport (mock OpenAMP endpoint, all platforms)
// and LinuxRpmsgTransport (socketpair fd on Linux).

#include "delegate-mq/DelegateMQ.h"

// Provide a minimal in-memory OpenAMP endpoint mock so OpenAmpRpmsgTransport
// is exercised on desktop (Windows & Linux) without requiring libmetal/OpenAMP.
#define DMQ_OPENAMP_MOCK 1

#include <atomic>
#include <chrono>
#include <cstring>
#include <iostream>
#include <thread>
#include <vector>

struct rpmsg_endpoint
{
    void* priv = nullptr;
    struct rpmsg_endpoint* peer = nullptr;
    int (*cb)(struct rpmsg_endpoint*, void*, size_t, uint32_t, void*) = nullptr;
    bool failSend = false;
    int shortBy = 0;        // > 0: a send reports this many bytes fewer than asked
    int sendCalls = 0;
    int trySendCalls = 0;
};

static inline int rpmsg_trysend(struct rpmsg_endpoint* ept, const void* data, int len)
{
    if (!ept || ept->failSend || len < 0)
        return -1;
    ept->trySendCalls++;
    if (ept->shortBy > 0)
        return len - ept->shortBy;
    if (ept->peer && ept->peer->cb) {
        std::vector<uint8_t> copy(static_cast<size_t>(len));
        if (len > 0)
            std::memcpy(copy.data(), data, static_cast<size_t>(len));
        ept->peer->cb(ept->peer, copy.data(), copy.size(), 0u, ept->peer->priv);
    }
    return len;
}

static inline int rpmsg_send(struct rpmsg_endpoint* ept, const void* data, int len)
{
    if (!ept || ept->failSend || len < 0)
        return -1;
    ept->sendCalls++;
    if (ept->peer && ept->peer->cb) {
        std::vector<uint8_t> copy(static_cast<size_t>(len));
        if (len > 0)
            std::memcpy(copy.data(), data, static_cast<size_t>(len));
        ept->peer->cb(ept->peer, copy.data(), copy.size(), 0u, ept->peer->priv);
    }
    return len;
}

#include "delegate-mq/port/transport/openamp-rpmsg/OpenAmpRpmsgTransport.h"

#if defined(__linux__)
#include "delegate-mq/port/transport/linux-rpmsg/LinuxRpmsgTransport.h"
#include <sys/socket.h>
#endif

namespace {

using namespace dmq;
using namespace dmq::transport;
using namespace std::chrono_literals;

struct RpmsgPoint { int32_t x; int32_t y; };
struct RpmsgBig   { uint8_t bytes[48]; };

static int32_t s_rxSum = 0;
static int     s_rxCount = 0;
void OnRpmsgPoint(RpmsgPoint p) { s_rxSum += p.x + p.y; s_rxCount++; }
void OnRpmsgBig(RpmsgBig) {}

template <size_t Slots = 8, size_t MaxPayload = 64>
struct MockRpmsgLink
{
    using Transport = OpenAmpRpmsgTransport<Slots, MaxPayload>;
    rpmsg_endpoint eptA{};
    rpmsg_endpoint eptB{};
    Transport a;
    Transport b;

    MockRpmsgLink()
    {
        eptA.priv = &a;
        eptA.peer = &eptB;
        eptA.cb = &Transport::EndpointCallback;

        eptB.priv = &b;
        eptB.peer = &eptA;
        eptB.cb = &Transport::EndpointCallback;

        DMQ_ASSERT_TRUE(a.Create(&eptA) == 0);
        DMQ_ASSERT_TRUE(b.Create(&eptB) == 0);
        a.SetRecvTimeout(0ms);
        b.SetRecvTimeout(0ms);
    }
};

void OpenAmpRpmsg_SendReceive_AndLimits()
{
    MockRpmsgLink<8, 32> link;

    // Empty receive returns RECEIVE_NO_DATA
    ByteReader is;
    DmqHeader rxHdr;
    DMQ_ASSERT_TRUE(link.b.Receive(is, rxHdr) == ITransport::RECEIVE_NO_DATA);

    // Zero-length payload round-trip
    ByteWriter empty;
    DmqHeader txEmpty(10, 1);
    DMQ_ASSERT_TRUE(link.a.Send(empty, txEmpty) == 0);
    DMQ_ASSERT_TRUE(link.eptA.trySendCalls == 1);
    DMQ_ASSERT_TRUE(link.b.Receive(is, rxHdr) == 0);
    DMQ_ASSERT_TRUE(rxHdr.GetId() == 10 && rxHdr.GetSeqNum() == 1 && rxHdr.GetLength() == 0);
    DMQ_ASSERT_TRUE(is.remaining() == 0);

    // Exact MaxPayload (32 B) round-trip + blocking send toggle
    uint8_t payload[33];
    for (size_t i = 0; i < sizeof(payload); ++i)
        payload[i] = static_cast<uint8_t>(i + 1);

    ByteWriter exact;
    exact.write(reinterpret_cast<const char*>(payload), 32);
    link.a.SetBlockingSend(true);
    DmqHeader txExact(11, 2);
    DMQ_ASSERT_TRUE(link.a.Send(exact, txExact) == 0);
    DMQ_ASSERT_TRUE(link.eptA.sendCalls == 1);
    DMQ_ASSERT_TRUE(link.b.Receive(is, rxHdr) == 0);
    DMQ_ASSERT_TRUE(rxHdr.GetId() == 11 && rxHdr.GetSeqNum() == 2 && is.remaining() == 32);
    uint8_t got[32]{};
    is.read(reinterpret_cast<char*>(got), 32);
    DMQ_ASSERT_TRUE(std::memcmp(got, payload, 32) == 0);

    // Oversized payload fails with RPMSG_ERR_TOO_LARGE
    ByteWriter tooBig;
    tooBig.write(reinterpret_cast<const char*>(payload), 33);
    DMQ_ASSERT_TRUE(link.a.Send(tooBig, txExact) == RPMSG_ERR_TOO_LARGE);
    DMQ_ASSERT_TRUE(link.a.GetSendTooLargeCount() == 1);

    // Underlying rpmsg send failure returns RPMSG_ERR_SEND_FAILED
    link.eptA.failSend = true;
    DMQ_ASSERT_TRUE(link.a.Send(exact, txExact) == RPMSG_ERR_SEND_FAILED);
    DMQ_ASSERT_TRUE(link.a.GetSendErrorCount() == 1);
    link.eptA.failSend = false;

    // Closed transport returns RPMSG_ERR_CLOSED
    link.a.Close();
    DMQ_ASSERT_TRUE(!link.a.IsOpen());
    DMQ_ASSERT_TRUE(link.a.Send(exact, txExact) == RPMSG_ERR_CLOSED);
    DMQ_ASSERT_TRUE(link.a.Receive(is, rxHdr) == RPMSG_ERR_CLOSED);
}

void OpenAmpRpmsg_ErrorsAndOverflow()
{
    const ErrorHandler savedErr = dmq::GetErrorHandler();
    static std::atomic<int> s_errBad{ 0 };
    static std::atomic<int> s_errOverflow{ 0 };
    static std::atomic<int> s_lastOverflowAux{ 0 };
    s_errBad.store(0);
    s_errOverflow.store(0);
    s_lastOverflowAux.store(0);

    dmq::SetErrorHandler([](const ErrorEvent& e) {
        if (e.source == ErrorSource::TRANSPORT) {
            if (e.code == static_cast<int>(RPMSG_ERR_BAD_PACKET))
                s_errBad.fetch_add(1);
            else if (e.code == static_cast<int>(RPMSG_ERR_RX_OVERFLOW)) {
                s_errOverflow.fetch_add(1);
                s_lastOverflowAux.store(e.aux);
            }
        }
    });

    MockRpmsgLink<4, 32> link;
    int handlerBad = 0;
    int handlerOverflow = 0;
    link.b.SetRecvErrorHandler(MakeDelegate([&](RpmsgError err) {
        if (err == RPMSG_ERR_BAD_PACKET) handlerBad++;
        if (err == RPMSG_ERR_RX_OVERFLOW) handlerOverflow++;
    }));

    // 1. Short packet and corrupt marker both report RPMSG_ERR_BAD_PACKET
    uint8_t shortPkt[3] = { 1, 2, 3 };
    link.b.OnEndpointRx(shortPkt, sizeof(shortPkt));

    uint8_t badHeader[DmqHeader::HEADER_SIZE] = {};
    link.b.OnEndpointRx(badHeader, sizeof(badHeader));

    ByteReader is;
    DmqHeader hdr;
    DMQ_ASSERT_TRUE(link.b.Receive(is, hdr) == RPMSG_ERR_BAD_PACKET);
    DMQ_ASSERT_TRUE(link.b.Receive(is, hdr) == RPMSG_ERR_BAD_PACKET);
    DMQ_ASSERT_TRUE(link.b.GetRecvErrorCount() == 2);
    DMQ_ASSERT_TRUE(handlerBad == 2 && s_errBad.load() == 2);

    // 2. Overflow: ring has 4 slots; send 7 packets without receiving -> 3 dropped
    for (uint16_t i = 0; i < 7; ++i) {
        ByteWriter os;
        os.write(reinterpret_cast<const char*>(&i), sizeof(i));
        DMQ_ASSERT_TRUE(link.a.Send(os, DmqHeader(20, i)) == 0);
    }
    DMQ_ASSERT_TRUE(link.b.GetRecvOverflowCount() == 3);

    // First Receive() delivers oldest queued packet AND surfaces RPMSG_ERR_RX_OVERFLOW (aux=3)
    DMQ_ASSERT_TRUE(link.b.Receive(is, hdr) == 0);
    DMQ_ASSERT_TRUE(hdr.GetSeqNum() == 0);
    DMQ_ASSERT_TRUE(handlerOverflow == 1 && s_errOverflow.load() == 1);
    DMQ_ASSERT_TRUE(s_lastOverflowAux.load() == 3);

    // Remaining 3 queued packets still arrive intact
    for (uint16_t expect = 1; expect < 4; ++expect) {
        DMQ_ASSERT_TRUE(link.b.Receive(is, hdr) == 0);
        DMQ_ASSERT_TRUE(hdr.GetSeqNum() == expect);
    }
    DMQ_ASSERT_TRUE(link.b.Receive(is, hdr) == ITransport::RECEIVE_NO_DATA);

    dmq::SetErrorHandler(savedErr);
}

void OpenAmpRpmsg_RemoteChannel_And_BlockingWake()
{
    MockRpmsgLink<8, 32> link;
    link.b.SetRecvTimeout(500ms);

    // 1. RemoteChannel round-trip + threaded wake-up
    s_rxSum = 0;
    s_rxCount = 0;
    dmq::serialization::raw::Serializer<void(RpmsgPoint)> pointSer;
    RemoteChannel<void(RpmsgPoint)> tx(link.a, pointSer, 100);
    DelegateFreeRemote<void(RpmsgPoint)> rx(&OnRpmsgPoint, 100);
    rx.SetSerializer(&pointSer);

    std::atomic<bool> gotMsg{ false };
    auto t0 = std::chrono::steady_clock::now();
    std::thread recvThread([&]() {
        ByteReader is;
        DmqHeader hdr;
        if (link.b.Receive(is, hdr) == 0 && hdr.GetId() == 100) {
            rx.Invoke(is);
            gotMsg.store(true);
        }
    });

    std::this_thread::sleep_for(15ms);
    tx(RpmsgPoint{ 12, 30 });
    recvThread.join();
    auto elapsed = std::chrono::steady_clock::now() - t0;

    DMQ_ASSERT_TRUE(gotMsg.load());
    DMQ_ASSERT_TRUE(s_rxCount == 1 && s_rxSum == 42);
    DMQ_ASSERT_TRUE(elapsed < 400ms);

    // 2. RemoteChannel error carries RpmsgError as DelegateErrorAux
    DelegateError lastErr = DelegateError::SUCCESS;
    DelegateErrorAux lastAux = 0;
    auto errCb = MakeDelegate([&](DelegateRemoteId, DelegateError e, DelegateErrorAux aux) {
        if (e != DelegateError::SUCCESS) { lastErr = e; lastAux = aux; }
    });

    dmq::serialization::raw::Serializer<void(RpmsgBig)> bigSer;
    RemoteChannel<void(RpmsgBig)> bigTx(link.a, bigSer, 101);
    bigTx.SetErrorHandler(errCb);
    bigTx(RpmsgBig{});
    DMQ_ASSERT_TRUE(lastErr == DelegateError::ERR_DISPATCH && lastAux == RPMSG_ERR_TOO_LARGE);

    // 3. ACK path: b ACKs over itself by default; a's monitor sees it
    dmq::util::TransportMonitor monitor(std::chrono::seconds(1));
    std::atomic<int> ackCount{ 0 };
    auto statusConn = monitor.OnSendStatus.Connect(MakeDelegate(
        [&](DelegateRemoteId, uint16_t, dmq::util::TransportMonitor::Status status) {
            if (status == dmq::util::TransportMonitor::Status::SUCCESS)
                ackCount.fetch_add(1);
        }));
    link.a.SetTransportMonitor(&monitor);
    link.a.SetRecvTimeout(0ms);
    link.b.SetRecvTimeout(0ms);
    {
        // ACKs b sent for the messages above (ACKs are on by default)
        ByteReader drainIs;
        DmqHeader drainHdr;
        while (link.a.Receive(drainIs, drainHdr) != ITransport::RECEIVE_NO_DATA) {}
    }

    monitor.Add(55, 100);
    ByteWriter os;
    int32_t val = 7;
    os.write(reinterpret_cast<const char*>(&val), sizeof(val));
    DMQ_ASSERT_TRUE(link.a.Send(os, DmqHeader(100, 55)) == 0);

    ByteReader is;
    DmqHeader hdr;
    DMQ_ASSERT_TRUE(link.b.Receive(is, hdr) == 0);   // sends ACK back to link.a
    DMQ_ASSERT_TRUE(link.a.Receive(is, hdr) == 0);   // processes ACK -> monitor.Remove(55)
    DMQ_ASSERT_TRUE(ackCount.load() == 1);
}

// Review fixes: a send OpenAMP reports as short is a failure (only rc < 0
// was); a received message is ACKed back by default, as on every transport
// (RPMsg sent none, so a RELIABLE sender always timed out).
void OpenAmpRpmsg_ShortSend_And_DefaultAck()
{
    MockRpmsgLink<8, 32> link;
    ByteReader is;
    DmqHeader hdr;

    ByteWriter os;
    const char msg[] = "abc";
    os.write(msg, sizeof(msg));
    link.eptA.shortBy = 1;
    DMQ_ASSERT_TRUE(link.a.Send(os, DmqHeader(20, 1)) == RPMSG_ERR_SEND_FAILED);
    DMQ_ASSERT_TRUE(link.a.GetSendErrorCount() == 1u);
    link.eptA.shortBy = 0;

    // No SetSendTransport(): b ACKs a's message back to a
    std::atomic<int> acked{ 0 };
    struct CountingMonitor : ITransportMonitor {
        std::atomic<int>* n = nullptr;
        bool Add(uint16_t, dmq::DelegateRemoteId) override { return true; }
        void Remove(uint16_t seq) override { if (seq == 21) ++(*n); }
    } monitor;
    monitor.n = &acked;
    link.a.SetTransportMonitor(&monitor);
    DMQ_ASSERT_TRUE(link.a.Send(os, DmqHeader(20, 21)) == 0);
    DMQ_ASSERT_TRUE(link.b.Receive(is, hdr) == 0 && hdr.GetSeqNum() == 21);
    DMQ_ASSERT_TRUE(link.eptB.trySendCalls == 1);          // the ACK
    DMQ_ASSERT_TRUE(link.a.Receive(is, hdr) == 0);
    DMQ_ASSERT_TRUE(acked.load() == 1);

    // nullptr: none
    link.b.SetSendTransport(nullptr);
    DMQ_ASSERT_TRUE(link.a.Send(os, DmqHeader(20, 22)) == 0);
    DMQ_ASSERT_TRUE(link.b.Receive(is, hdr) == 0);
    DMQ_ASSERT_TRUE(link.eptB.trySendCalls == 1);
    link.a.SetTransportMonitor(nullptr);
}

#if defined(__linux__)
// Review fixes: Receive() waited in one poll() for its whole timeout, so
// Close() waited that long; a Send() to a peer that stopped reading blocked
// in write() for good. Now Receive() polls in slices and Send() gives up after
// DMQ_RPMSG_SEND_TIMEOUT_MS.
void LinuxRpmsg_CloseAndStalledPeer()
{
    {
        int fds[2] = { -1, -1 };
        DMQ_ASSERT_TRUE(::socketpair(AF_UNIX, SOCK_SEQPACKET, 0, fds) == 0);
        LinuxRpmsgTransport<32> b;
        DMQ_ASSERT_TRUE(b.AttachFd(fds[1], true) == 0);
        b.SetRecvTimeout(5000ms);
        std::atomic<int> rc{ 1 };
        std::atomic<bool> started{ false };
        std::thread rx([&] {
            ByteReader is;
            DmqHeader hdr;
            started = true;
            rc = b.Receive(is, hdr);
        });
        while (!started.load())
            std::this_thread::yield();
        std::this_thread::sleep_for(50ms);     // inside its poll()
        const auto t0 = std::chrono::steady_clock::now();
        b.Close();
        rx.join();
        const auto took = std::chrono::steady_clock::now() - t0;
        DMQ_ASSERT_TRUE(took < 1000ms);
        DMQ_ASSERT_TRUE(rc.load() == RPMSG_ERR_CLOSED);
        ::close(fds[0]);
    }
    {
        // A blocking descriptor whose peer never reads: Send() fails in time
        int fds[2] = { -1, -1 };
        DMQ_ASSERT_TRUE(::socketpair(AF_UNIX, SOCK_SEQPACKET, 0, fds) == 0);
        LinuxRpmsgTransport<32> a;
        DMQ_ASSERT_TRUE(a.AttachFd(fds[0], true) == 0);
        char buf[32]{};
        ByteWriter os;
        os.write(buf, sizeof(buf));
        int rc = 0;
        int sent = 0;
        const auto t0 = std::chrono::steady_clock::now();
        for (; sent < 100000 && rc == 0; ++sent)
            rc = a.Send(os, DmqHeader(1, static_cast<uint16_t>(sent)));
        DMQ_ASSERT_TRUE(rc == RPMSG_ERR_SEND_FAILED);
        DMQ_ASSERT_TRUE(sent > 1);      // some fit before the socket filled
        DMQ_ASSERT_TRUE(a.GetSendErrorCount() == 1u);
        DMQ_ASSERT_TRUE(std::chrono::steady_clock::now() - t0 < 5000ms);
        a.Close();
        ::close(fds[1]);
    }
}

void LinuxRpmsg_Socketpair_Tests()
{
    int fds[2] = { -1, -1 };
    // SOCK_SEQPACKET preserves message boundaries (like RPMsg) AND signals
    // peer hangup (POLLHUP/EOF) when the remote end closes.
    DMQ_ASSERT_TRUE(::socketpair(AF_UNIX, SOCK_SEQPACKET, 0, fds) == 0);

    LinuxRpmsgTransport<32> a, b;
    DMQ_ASSERT_TRUE(a.AttachFd(fds[0], true) == 0);
    DMQ_ASSERT_TRUE(b.AttachFd(fds[1], true) == 0);
    a.SetRecvTimeout(10ms);
    b.SetRecvTimeout(10ms);

    // Empty poll times out with RECEIVE_NO_DATA
    ByteReader is;
    DmqHeader hdr;
    DMQ_ASSERT_TRUE(b.Receive(is, hdr) == ITransport::RECEIVE_NO_DATA);

    // Send/Receive round-trip
    ByteWriter os;
    const char msg[] = "hello-rpmsg";
    os.write(msg, sizeof(msg));
    DMQ_ASSERT_TRUE(a.Send(os, DmqHeader(42, 7)) == 0);
    DMQ_ASSERT_TRUE(b.Receive(is, hdr) == 0);
    DMQ_ASSERT_TRUE(hdr.GetId() == 42 && hdr.GetSeqNum() == 7 && is.remaining() == sizeof(msg));
    char got[sizeof(msg)]{};
    is.read(got, sizeof(got));
    DMQ_ASSERT_TRUE(std::memcmp(got, msg, sizeof(msg)) == 0);

    // b ACKed it back to a by default; with SetSendTransport(nullptr), none
    struct CountingMonitor : ITransportMonitor {
        int acked = 0;
        bool Add(uint16_t, dmq::DelegateRemoteId) override { return true; }
        void Remove(uint16_t seq) override { if (seq == 7) ++acked; }
    } monitor;
    a.SetTransportMonitor(&monitor);
    DMQ_ASSERT_TRUE(a.Receive(is, hdr) == 0 && monitor.acked == 1);
    b.SetSendTransport(nullptr);
    DMQ_ASSERT_TRUE(a.Send(os, DmqHeader(42, 10)) == 0);
    DMQ_ASSERT_TRUE(b.Receive(is, hdr) == 0);
    DMQ_ASSERT_TRUE(a.Receive(is, hdr) == ITransport::RECEIVE_NO_DATA);
    a.SetTransportMonitor(nullptr);

#if DMQ_HAS_LINUX_RPMSG_H
    // A service name the kernel would cut short is refused before any open()
    LinuxRpmsgTransport<32> named;
    DMQ_ASSERT_TRUE(named.CreateEndpoint("/dev/null", "/dev/null",
                                         "a-service-name-of-32-characters!") == RPMSG_ERR_CLOSED);
    DMQ_ASSERT_TRUE(!named.IsOpen());
#endif

    // Oversized payload fails with RPMSG_ERR_TOO_LARGE
    char big[33]{};
    ByteWriter bigOs;
    bigOs.write(big, sizeof(big));
    DMQ_ASSERT_TRUE(a.Send(bigOs, DmqHeader(42, 8)) == RPMSG_ERR_TOO_LARGE);
    DMQ_ASSERT_TRUE(a.GetSendTooLargeCount() == 1);

    // Corrupt packet triggers RPMSG_ERR_BAD_PACKET + handler
    int badCount = 0;
    b.SetRecvErrorHandler(MakeDelegate([&](RpmsgError err) {
        if (err == RPMSG_ERR_BAD_PACKET) badCount++;
    }));
    const uint8_t junk[4] = { 0, 1, 2, 3 };
    DMQ_ASSERT_TRUE(::write(fds[0], junk, sizeof(junk)) == static_cast<ssize_t>(sizeof(junk)));
    DMQ_ASSERT_TRUE(b.Receive(is, hdr) == RPMSG_ERR_BAD_PACKET);
    DMQ_ASSERT_TRUE(badCount == 1 && b.GetRecvErrorCount() == 1);

    // Peer hangup closes the transport; subsequent Receive() waits one timeout (no CPU spin)
    a.Close();
    // A send to the hung-up peer fails (seen as a hang-up before any write())
    DMQ_ASSERT_TRUE(b.Send(os, DmqHeader(42, 11)) == RPMSG_ERR_SEND_FAILED);
    b.SetRecvTimeout(30ms);
    const auto tStart = std::chrono::steady_clock::now();
    const int rcAfterClose = b.Receive(is, hdr);
    DMQ_ASSERT_TRUE(rcAfterClose == RPMSG_ERR_READ_FAILED || rcAfterClose == RPMSG_ERR_CLOSED);
    DMQ_ASSERT_TRUE(!b.IsOpen());
    const auto tClosed = std::chrono::steady_clock::now();
    DMQ_ASSERT_TRUE(b.Receive(is, hdr) == RPMSG_ERR_CLOSED);
    DMQ_ASSERT_TRUE(std::chrono::steady_clock::now() - tClosed >= 20ms);
    (void)tStart;

    b.Close();
    DMQ_ASSERT_TRUE(a.Send(os, DmqHeader(42, 9)) == RPMSG_ERR_CLOSED);
}
#endif

} // namespace

void RpmsgTransportTests()
{
    OpenAmpRpmsg_SendReceive_AndLimits();
    OpenAmpRpmsg_ErrorsAndOverflow();
    OpenAmpRpmsg_RemoteChannel_And_BlockingWake();
    OpenAmpRpmsg_ShortSend_And_DefaultAck();
#if defined(__linux__)
    LinuxRpmsg_Socketpair_Tests();
    LinuxRpmsg_CloseAndStalledPeer();
#endif
    std::cout << "RpmsgTransportTests PASSED!" << std::endl;
}
