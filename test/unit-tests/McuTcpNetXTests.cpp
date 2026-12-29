/// @file McuTcpNetXTests.cpp
/// @brief Zero-hardware unit tests for NetXTcpTransport using an in-memory
/// ThreadX + NetX Duo TCP simulator (mocks/netx/nx_api.h).
///
/// Covers:
/// - ITransport & LinkNode transport API compatibility
/// - SERVER <-> CLIENT handshake, bidirectional frames, and zero-payload ACKs
/// - Zero-byte nx_packet_data_append guard (zero NX_SIZE_ERROR attempts)
/// - Coalesced multi-frame NX_PACKET (two frames packed in one packet)
/// - Fragmented NX_PACKET stream (3-byte packets split across header & payload)
/// - SERVER automatic relisten after client #1 disconnects so client #2 connects
/// - A new peer replaces a stale connection (SERVER spare socket)
/// - Zero NX_PACKET leaks across all paths (normal RX, disconnect, Close)
/// - Accept and spare-relisten errors reported once, without spinning
/// - Strict IPv4 parsing (no trailing characters)

#if defined(_MSC_VER) && !defined(_CRT_SECURE_NO_WARNINGS)
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/extras/util/Fault.h"
#include "delegate-mq/port/transport/netx-tcp/NetXTcpTransport.h"

#include <memory>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <thread>
#include <type_traits>
#include <vector>

using namespace dmq;
using namespace dmq::transport;
using namespace std::chrono_literals;

namespace {

/// Records dmq::ReportError() events while alive; restores the previous
/// handler (the test app's own) after.
class ErrorCapture
{
public:
    ErrorCapture() : m_prev(dmq::GetErrorHandler()) { Clear(); dmq::SetErrorHandler(&OnError); }
    ~ErrorCapture() { dmq::SetErrorHandler(m_prev); }
    ErrorCapture(const ErrorCapture&) = delete;
    ErrorCapture& operator=(const ErrorCapture&) = delete;

    static void Clear()
    {
        std::lock_guard<std::mutex> lock(Mtx());
        Codes().clear();
    }
    static size_t Count(int code)
    {
        std::lock_guard<std::mutex> lock(Mtx());
        size_t n = 0;
        for (int c : Codes())
            if (c == code) ++n;
        return n;
    }

private:
    static void OnError(const dmq::ErrorEvent& e)
    {
        std::lock_guard<std::mutex> lock(Mtx());
        Codes().push_back(e.code);
    }
    static std::mutex& Mtx() { static std::mutex m; return m; }
    static std::vector<int>& Codes() { static std::vector<int> v; return v; }

    dmq::ErrorHandler m_prev;
};

struct CountingMonitor : public ITransportMonitor {
    std::atomic<int> removedCount{ 0 };
    std::atomic<uint16_t> lastSeq{ 0 };
    bool Add(uint16_t, DelegateRemoteId) override { return true; }
    void Remove(uint16_t seqNum) override {
        lastSeq.store(seqNum, std::memory_order_relaxed);
        removedCount.fetch_add(1, std::memory_order_relaxed);
    }
};

template <typename T, typename = void>
struct HasLinkNodeApi : std::false_type {};
template <typename T>
struct HasLinkNodeApi<T, std::void_t<
    decltype(std::declval<T&>().SetTransportMonitor(static_cast<ITransportMonitor*>(nullptr))),
    decltype(std::declval<T&>().Close())>> : std::true_type {};

// The server's connected socket on a port (not ip.listeners[port]: while
// connected, the transport's spare socket listens there). Caller holds ip.mtx.
NX_TCP_SOCKET* ConnectedServerSocket(NX_IP& ip, UINT port)
{
    for (auto& kv : ip.rx) {
        if (kv.first->port == port && kv.first->connected) return kv.first;
    }
    return nullptr;
}

static_assert(std::is_base_of<ITransport, NetXTcpTransport>::value,
              "NetXTcpTransport must derive from ITransport");
static_assert(HasLinkNodeApi<NetXTcpTransport>::value,
              "NetXTcpTransport must satisfy LinkNode transport API");

void TestNetXRoundTripAndZeroByteAckSafety()
{
    NX_IP ip;
    NX_PACKET_POOL pool;
    dmq_netx_mock::ActivePool() = &pool;

    auto serverHeap = std::make_unique<NetXTcpTransport>(&ip, &pool); NetXTcpTransport& server = *serverHeap;
    auto clientHeap = std::make_unique<NetXTcpTransport>(&ip, &pool); NetXTcpTransport& client = *clientHeap;
    CountingMonitor mon;
    client.SetTransportMonitor(&mon);

    // Invalid IP must fail
    DMQ_ASSERT_TRUE(client.Create(NetXTcpTransport::Type::CLIENT, "300.0.0.1", 7000) == -1);
    DMQ_ASSERT_TRUE(server.Create(NetXTcpTransport::Type::SERVER, nullptr, 7000) == 0);
    server.SetRecvTimeout(100ms);
    client.SetRecvTimeout(100ms);

    // Connect client concurrently while server accepts in Receive()
    std::atomic<int> clientRc{ -1 };
    std::thread connectThr([&]() {
        clientRc.store(client.Create(NetXTcpTransport::Type::CLIENT, "127.0.0.1", 7000));
    });

    // Pump server Receive() to accept the incoming connection
    ByteReader tmpIn;
    DmqHeader tmpHdr;
    int rc = server.Receive(tmpIn, tmpHdr);
    connectThr.join();
    DMQ_ASSERT_TRUE(clientRc.load() == 0);
    DMQ_ASSERT_TRUE(server.IsConnected());
    DMQ_ASSERT_TRUE(client.IsConnected());
    DMQ_ASSERT_TRUE(rc == ITransport::RECEIVE_NO_DATA);

    // Client -> Server frame
    ByteWriter out;
    const char msg[] = "Hello NetX Duo TCP!";
    out.write(msg, sizeof(msg));
    DMQ_ASSERT_TRUE(client.Send(out, DmqHeader(21, 9)) == 0);

    ByteReader in;
    DmqHeader hdr;
    DMQ_ASSERT_TRUE(server.Receive(in, hdr) == 0);
    DMQ_ASSERT_TRUE(hdr.GetId() == 21);
    DMQ_ASSERT_TRUE(hdr.GetSeqNum() == 9);
    DMQ_ASSERT_TRUE(in.size() == sizeof(msg));
    DMQ_ASSERT_TRUE(std::memcmp(in.data(), msg, sizeof(msg)) == 0);

    // Server sent zero-payload ACK back; verify zero 0-byte append attempts!
    ByteReader ackIn;
    DmqHeader ackHdr;
    DMQ_ASSERT_TRUE(client.Receive(ackIn, ackHdr) == 0);
    DMQ_ASSERT_TRUE(ackHdr.GetId() == dmq::ACK_REMOTE_ID);
    DMQ_ASSERT_TRUE(ackHdr.GetSeqNum() == 9);
    DMQ_ASSERT_TRUE(mon.removedCount.load() == 1);
    DMQ_ASSERT_TRUE(pool.zeroByteAppendAttempts.load() == 0);

    client.Close();
    server.Close();
    DMQ_ASSERT_TRUE(pool.allocated.load() == 0); // zero packet leaks
    dmq_netx_mock::ActivePool() = nullptr;
}

void TestNetXFragmentedAndCoalescedPackets()
{
    NX_IP ip;
    NX_PACKET_POOL pool;
    dmq_netx_mock::ActivePool() = &pool;

    // Split every sent packet into 3-byte NX_PACKET chunks!
    ip.rxSplitSize = 3;

    auto serverHeap = std::make_unique<NetXTcpTransport>(&ip, &pool); NetXTcpTransport& server = *serverHeap;
    auto clientHeap = std::make_unique<NetXTcpTransport>(&ip, &pool); NetXTcpTransport& client = *clientHeap;
    server.SetSendTransport(nullptr); // disable auto-ACK for clean stream test
    client.SetSendTransport(nullptr);

    DMQ_ASSERT_TRUE(server.Create(NetXTcpTransport::Type::SERVER, nullptr, 7001) == 0);
    server.SetRecvTimeout(100ms);
    client.SetRecvTimeout(100ms);

    std::atomic<int> clientRc{ -1 };
    std::thread connectThr([&]() {
        clientRc.store(client.Create(NetXTcpTransport::Type::CLIENT, "127.0.0.1", 7001));
    });
    ByteReader dummy;
    DmqHeader dh;
    (void)server.Receive(dummy, dh);
    connectThr.join();
    DMQ_ASSERT_TRUE(clientRc.load() == 0);

    // 1. Send 64-byte frame split across ~25 tiny 3-byte NX_PACKETs
    std::vector<char> pat(64);
    for (size_t i = 0; i < pat.size(); ++i) pat[i] = static_cast<char>(i ^ 0x5Au);
    ByteWriter out;
    out.write(pat.data(), pat.size());
    DMQ_ASSERT_TRUE(client.Send(out, DmqHeader(77, 1)) == 0);

    ByteReader in;
    DmqHeader hdr;
    DMQ_ASSERT_TRUE(server.Receive(in, hdr) == 0);
    DMQ_ASSERT_TRUE(hdr.GetId() == 77 && hdr.GetSeqNum() == 1);
    DMQ_ASSERT_TRUE(in.size() == pat.size());
    DMQ_ASSERT_TRUE(std::memcmp(in.data(), pat.data(), pat.size()) == 0);

    // 2. Coalesce TWO full DelegateMQ frames into ONE single NX_PACKET
    ip.rxSplitSize = 0;
    {
        NX_PACKET* coalesced = nullptr;
        DMQ_ASSERT_TRUE(nx_packet_allocate(&pool, &coalesced, NX_TCP_PACKET, NX_NO_WAIT) == NX_SUCCESS);

        const char p1[] = "FIRST";
        const char p2[] = "SECOND_MSG";
        UCHAR h1[DmqHeader::HEADER_SIZE];
        UCHAR h2[DmqHeader::HEADER_SIZE];
        DmqHeader(80, 10, static_cast<uint16_t>(sizeof(p1))).Encode(h1);
        DmqHeader(81, 11, static_cast<uint16_t>(sizeof(p2))).Encode(h2);

        DMQ_ASSERT_TRUE(nx_packet_data_append(coalesced, h1, sizeof(h1), &pool, NX_NO_WAIT) == NX_SUCCESS);
        DMQ_ASSERT_TRUE(nx_packet_data_append(coalesced, const_cast<char*>(p1), sizeof(p1), &pool, NX_NO_WAIT) == NX_SUCCESS);
        DMQ_ASSERT_TRUE(nx_packet_data_append(coalesced, h2, sizeof(h2), &pool, NX_NO_WAIT) == NX_SUCCESS);
        DMQ_ASSERT_TRUE(nx_packet_data_append(coalesced, const_cast<char*>(p2), sizeof(p2), &pool, NX_NO_WAIT) == NX_SUCCESS);

        // Push coalesced packet directly onto the server's peer rx queue
        {
            std::lock_guard<std::mutex> lock(ip.mtx);
            NX_TCP_SOCKET* srvSock = ConnectedServerSocket(ip, 7001);
            DMQ_ASSERT_TRUE(srvSock != nullptr);
            ip.rx[srvSock].push_back(coalesced);
            ip.cv.notify_all();
        }

        ByteReader r1, r2;
        DmqHeader dh1, dh2;
        DMQ_ASSERT_TRUE(server.Receive(r1, dh1) == 0);
        DMQ_ASSERT_TRUE(dh1.GetId() == 80 && dh1.GetSeqNum() == 10);
        DMQ_ASSERT_TRUE(r1.size() == sizeof(p1) && std::memcmp(r1.data(), p1, sizeof(p1)) == 0);

        DMQ_ASSERT_TRUE(server.Receive(r2, dh2) == 0);
        DMQ_ASSERT_TRUE(dh2.GetId() == 81 && dh2.GetSeqNum() == 11);
        DMQ_ASSERT_TRUE(r2.size() == sizeof(p2) && std::memcmp(r2.data(), p2, sizeof(p2)) == 0);
    }

    client.Close();
    server.Close();
    DMQ_ASSERT_TRUE(pool.allocated.load() == 0);
    dmq_netx_mock::ActivePool() = nullptr;
}

void TestNetXServerAutoRelisten()
{
    NX_IP ip;
    NX_PACKET_POOL pool;
    dmq_netx_mock::ActivePool() = &pool;

    auto serverHeap = std::make_unique<NetXTcpTransport>(&ip, &pool); NetXTcpTransport& server = *serverHeap;
    DMQ_ASSERT_TRUE(server.Create(NetXTcpTransport::Type::SERVER, nullptr, 7002) == 0);
    server.SetRecvTimeout(50ms);

    // Client #1 connects, disconnects -> server detects EOF & auto-relistens
    {
        auto c1Heap = std::make_unique<NetXTcpTransport>(&ip, &pool); NetXTcpTransport& c1 = *c1Heap;
        std::atomic<int> rc1{ -1 };
        std::thread t1([&]() { rc1.store(c1.Create(NetXTcpTransport::Type::CLIENT, "127.0.0.1", 7002)); });
        ByteReader in;
        DmqHeader h;
        (void)server.Receive(in, h);
        t1.join();
        DMQ_ASSERT_TRUE(rc1.load() == 0);
        DMQ_ASSERT_TRUE(server.IsConnected());

        c1.Close();
        // Server observes disconnect, unaccepts, relistens, returns RECEIVE_NO_DATA
        DMQ_ASSERT_TRUE(server.Receive(in, h) == ITransport::RECEIVE_NO_DATA);
        DMQ_ASSERT_TRUE(!server.IsConnected());
    }

    // Client #2 connects to the SAME server without recreating server!
    {
        auto c2Heap = std::make_unique<NetXTcpTransport>(&ip, &pool); NetXTcpTransport& c2 = *c2Heap;
        std::atomic<int> rc2{ -1 };
        std::thread t2([&]() { rc2.store(c2.Create(NetXTcpTransport::Type::CLIENT, "127.0.0.1", 7002)); });
        ByteReader in;
        DmqHeader h;
        (void)server.Receive(in, h);
        t2.join();
        DMQ_ASSERT_TRUE(rc2.load() == 0);
        DMQ_ASSERT_TRUE(server.IsConnected());

        ByteWriter out;
        const char msg[] = "client-2-ok";
        out.write(msg, sizeof(msg));
        DMQ_ASSERT_TRUE(c2.Send(out, DmqHeader(5, 2)) == 0);

        DMQ_ASSERT_TRUE(server.Receive(in, h) == 0);
        DMQ_ASSERT_TRUE(h.GetId() == 5 && in.size() == sizeof(msg));
        c2.Close();
    }

    server.Close();
    DMQ_ASSERT_TRUE(pool.allocated.load() == 0);
    dmq_netx_mock::ActivePool() = nullptr;
}

// A failed relisten after a disconnect (review of the error-reporting audit):
// the server must report it once (-1), not log "listening again", and must
// not spin afterwards. Accept on a socket that isn't listening fails at once,
// so the old code drained each Receive() timeout in microseconds and the
// caller's receive loop ran flat out. Close() and Create() recover.
void TestNetXRelistenFailureNoSpin()
{
    NX_IP ip;
    NX_PACKET_POOL pool;
    dmq_netx_mock::ActivePool() = &pool;

    ErrorCapture errors;
    auto serverHeap = std::make_unique<NetXTcpTransport>(&ip, &pool); NetXTcpTransport& server = *serverHeap;
    DMQ_ASSERT_TRUE(server.Create(NetXTcpTransport::Type::SERVER, nullptr, 7005) == 0);
    server.SetRecvTimeout(50ms);

    // From here every relisten fails: the spare can't be armed when the client
    // connects, so the disconnect has to relisten the main socket, which fails
    dmq_netx_mock::RelistenFailure() = NX_NOT_ENABLED;
    {
        auto c1Heap = std::make_unique<NetXTcpTransport>(&ip, &pool); NetXTcpTransport& c1 = *c1Heap;
        std::atomic<int> rc1{ -1 };
        std::thread t1([&]() { rc1.store(c1.Create(NetXTcpTransport::Type::CLIENT, "127.0.0.1", 7005)); });
        ByteReader in;
        DmqHeader h;
        (void)server.Receive(in, h);
        t1.join();
        DMQ_ASSERT_TRUE(rc1.load() == 0);
        DMQ_ASSERT_TRUE(server.IsConnected());
        // The spare couldn't listen: reported (the server works on)
        DMQ_ASSERT_TRUE(errors.Count(TRANSPORT_ERR_ACCEPT_FAILED) == 1u);

        c1.Close();
        DMQ_ASSERT_TRUE(server.Receive(in, h) == -1);   // the failure, reported once
        DMQ_ASSERT_TRUE(!server.IsConnected());
        DMQ_ASSERT_TRUE(errors.Count(TRANSPORT_ERR_ACCEPT_FAILED) == 2u);

        // Later calls wait out the receive timeout instead of returning at once
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < 3; ++i) {
            DMQ_ASSERT_TRUE(server.Receive(in, h) == ITransport::RECEIVE_NO_DATA);
        }
        const auto elapsed = std::chrono::steady_clock::now() - start;
        DMQ_ASSERT_TRUE(elapsed >= 120ms);   // 3 x 50 ms, with margin
        DMQ_ASSERT_TRUE(errors.Count(TRANSPORT_ERR_ACCEPT_FAILED) == 2u);

        // Close() isn't held up by that wait: it wakes a Receive() waiting out
        // a long timeout within a poll slice, not after the whole timeout
        server.SetRecvTimeout(5s);
        std::atomic<int> rxRc{ 0 };
        std::thread rx([&]() { ByteReader in2; DmqHeader h2; rxRc.store(server.Receive(in2, h2)); });
        std::this_thread::sleep_for(100ms);
        const auto closeStart = std::chrono::steady_clock::now();
        server.Close();
        rx.join();
        DMQ_ASSERT_TRUE(std::chrono::steady_clock::now() - closeStart < 2s);
        DMQ_ASSERT_TRUE(rxRc.load() == -1);
    }
    dmq_netx_mock::RelistenFailure() = 0;

    // Close() and Create() set the server up again
    server.Close();
    DMQ_ASSERT_TRUE(server.Create(NetXTcpTransport::Type::SERVER, nullptr, 7005) == 0);
    server.SetRecvTimeout(50ms);
    {
        auto c2Heap = std::make_unique<NetXTcpTransport>(&ip, &pool); NetXTcpTransport& c2 = *c2Heap;
        std::atomic<int> rc2{ -1 };
        std::thread t2([&]() { rc2.store(c2.Create(NetXTcpTransport::Type::CLIENT, "127.0.0.1", 7005)); });
        ByteReader in;
        DmqHeader h;
        (void)server.Receive(in, h);
        t2.join();
        DMQ_ASSERT_TRUE(rc2.load() == 0);
        DMQ_ASSERT_TRUE(server.IsConnected());
        c2.Close();
    }

    server.Close();
    DMQ_ASSERT_TRUE(pool.allocated.load() == 0);
    dmq_netx_mock::ActivePool() = nullptr;
}

// Regression (found with ArmLwipTcpTransport on an ESP32-S3 over Wi-Fi): a
// frame whose packets pause part way for longer than the receive timeout, but
// within DMQ_TCP_FRAME_TIMEOUT_MS, must still arrive. NetXTcpTransport used to
// give a split header only the receive timeout and a payload at most 100 ms.
void TestNetXMidFrameStallWithinFrameTimeout()
{
    NX_IP ip;
    NX_PACKET_POOL pool;
    dmq_netx_mock::ActivePool() = &pool;

    auto serverHeap = std::make_unique<NetXTcpTransport>(&ip, &pool); NetXTcpTransport& server = *serverHeap;
    auto clientHeap = std::make_unique<NetXTcpTransport>(&ip, &pool); NetXTcpTransport& client = *clientHeap;
    DMQ_ASSERT_TRUE(server.Create(NetXTcpTransport::Type::SERVER, nullptr, 7003) == 0);
    server.SetRecvTimeout(20ms);

    std::atomic<int> crc{ -1 };
    std::thread ct([&]() { crc.store(client.Create(NetXTcpTransport::Type::CLIENT, "127.0.0.1", 7003)); });
    {
        ByteReader in;
        DmqHeader h;
        for (int i = 0; i < 50 && !server.IsConnected(); ++i) (void)server.Receive(in, h);
    }
    ct.join();
    DMQ_ASSERT_TRUE(crc.load() == 0 && server.IsConnected());

    char frame[DmqHeader::HEADER_SIZE + 80];
    DmqHeader fh(33, 8);
    fh.SetLength(80);
    fh.Encode(frame);
    for (size_t i = 0; i < 80; ++i) frame[DmqHeader::HEADER_SIZE + i] = static_cast<char>(i ^ 0x5A);

    auto pushPacket = [&](const char* data, ULONG len) {
        NX_PACKET* pkt = nullptr;
        DMQ_ASSERT_TRUE(nx_packet_allocate(&pool, &pkt, NX_TCP_PACKET, NX_NO_WAIT) == NX_SUCCESS);
        DMQ_ASSERT_TRUE(nx_packet_data_append(pkt, const_cast<char*>(data), len, &pool, NX_NO_WAIT) == NX_SUCCESS);
        std::lock_guard<std::mutex> lock(ip.mtx);
        ip.rx[ConnectedServerSocket(ip, 7003)].push_back(pkt);
        ip.cv.notify_all();
    };

    // Two stalls: inside the header, then inside the payload
    std::thread writer([&]() {
        pushPacket(frame, 4);
        std::this_thread::sleep_for(150ms);
        pushPacket(frame + 4, DmqHeader::HEADER_SIZE - 4 + 30);
        std::this_thread::sleep_for(150ms);
        pushPacket(frame + DmqHeader::HEADER_SIZE + 30, 50);
    });

    ByteReader in;
    DmqHeader rh;
    int rc = ITransport::RECEIVE_NO_DATA;
    const auto end = std::chrono::steady_clock::now() + 2s;
    while (rc == ITransport::RECEIVE_NO_DATA && std::chrono::steady_clock::now() < end) {
        rc = server.Receive(in, rh);
    }
    writer.join();

    DMQ_ASSERT_TRUE(rc == 0);
    DMQ_ASSERT_TRUE(rh.GetId() == 33 && rh.GetSeqNum() == 8);
    DMQ_ASSERT_TRUE(in.size() == 80);
    DMQ_ASSERT_TRUE(std::memcmp(in.data(), frame + DmqHeader::HEADER_SIZE, 80) == 0);
    DMQ_ASSERT_TRUE(server.IsConnected());

    client.Close();
    server.Close();
    DMQ_ASSERT_TRUE(pool.allocated.load() == 0);
    dmq_netx_mock::ActivePool() = nullptr;
}

// Review finding: the 1:1 SERVER kept a peer that vanished without FIN/RST
// (power loss, dropped Wi-Fi) as its only connection, so the same device
// reconnecting could never get in. A new peer now replaces the old connection.
void TestNetXNewPeerReplacesStaleConnection()
{
    NX_IP ip;
    NX_PACKET_POOL pool;
    dmq_netx_mock::ActivePool() = &pool;

    auto serverHeap = std::make_unique<NetXTcpTransport>(&ip, &pool); NetXTcpTransport& server = *serverHeap;
    DMQ_ASSERT_TRUE(server.Create(NetXTcpTransport::Type::SERVER, nullptr, 7010) == 0);
    server.SetRecvTimeout(20ms);
    ByteReader in;
    DmqHeader h;

    // Client #1 connects, then goes silent (never closes: a stale peer)
    auto c1Heap = std::make_unique<NetXTcpTransport>(&ip, &pool); NetXTcpTransport& c1 = *c1Heap;
    std::atomic<int> rc1{ -1 };
    std::thread t1([&]() { rc1.store(c1.Create(NetXTcpTransport::Type::CLIENT, "127.0.0.1", 7010)); });
    (void)server.Receive(in, h);
    t1.join();
    DMQ_ASSERT_TRUE(rc1.load() == 0 && server.IsConnected());

    // Client #2 connects while #1 still holds the connection
    auto c2Heap = std::make_unique<NetXTcpTransport>(&ip, &pool); NetXTcpTransport& c2 = *c2Heap;
    std::atomic<int> rc2{ -1 };
    std::thread t2([&]() { rc2.store(c2.Create(NetXTcpTransport::Type::CLIENT, "127.0.0.1", 7010)); });
    for (int i = 0; i < 100 && server.GetTakeoverCount() == 0; ++i) {
        (void)server.Receive(in, h);
    }
    t2.join();
    DMQ_ASSERT_TRUE(rc2.load() == 0);
    DMQ_ASSERT_TRUE(server.GetTakeoverCount() == 1u);
    DMQ_ASSERT_TRUE(server.IsConnected());

    // Frames now come from #2; #1 sees its connection closed
    ByteWriter out;
    const char msg[] = "client-2";
    out.write(msg, sizeof(msg));
    DMQ_ASSERT_TRUE(c2.Send(out, DmqHeader(9, 1)) == 0);
    DMQ_ASSERT_TRUE(server.Receive(in, h) == 0);
    DMQ_ASSERT_TRUE(h.GetId() == 9 && in.size() == sizeof(msg));
    c1.SetRecvTimeout(20ms);
    DMQ_ASSERT_TRUE(c1.Receive(in, h) == -2);

    // The server goes on listening: #3 replaces #2 the same way
    auto c3Heap = std::make_unique<NetXTcpTransport>(&ip, &pool); NetXTcpTransport& c3 = *c3Heap;
    std::atomic<int> rc3{ -1 };
    std::thread t3([&]() { rc3.store(c3.Create(NetXTcpTransport::Type::CLIENT, "127.0.0.1", 7010)); });
    for (int i = 0; i < 100 && server.GetTakeoverCount() == 1; ++i) {
        (void)server.Receive(in, h);
    }
    t3.join();
    DMQ_ASSERT_TRUE(rc3.load() == 0 && server.GetTakeoverCount() == 2u);

    c1.Close();
    c2.Close();
    c3.Close();
    server.Close();
    DMQ_ASSERT_TRUE(pool.allocated.load() == 0);
    dmq_netx_mock::ActivePool() = nullptr;
}

// NetX moves a listening socket to SYN_RECEIVED on the first accept(), with
// or without a SYN, and answers a SYN in the background. The spare used to
// count that as a handshake under way and reset it after 2 s: an idle spare
// re-listened every 2 s and could drop a peer connecting just then. It now
// waits while NetX does, and listens afresh only once NetX has given up a
// handshake (its SYN-ACK retries run out and it resets the socket to LISTEN).
void TestNetXIdleSpareKeepsListening()
{
    NX_IP ip;
    NX_PACKET_POOL pool;
    dmq_netx_mock::ActivePool() = &pool;
    ErrorCapture errs;

    auto serverHeap = std::make_unique<NetXTcpTransport>(&ip, &pool); NetXTcpTransport& server = *serverHeap;
    DMQ_ASSERT_TRUE(server.Create(NetXTcpTransport::Type::SERVER, nullptr, 7014) == 0);
    server.SetRecvTimeout(20ms);
    ByteReader in;
    DmqHeader h;

    auto c1Heap = std::make_unique<NetXTcpTransport>(&ip, &pool); NetXTcpTransport& c1 = *c1Heap;
    std::atomic<int> rc1{ -1 };
    std::thread t1([&]() { rc1.store(c1.Create(NetXTcpTransport::Type::CLIENT, "127.0.0.1", 7014)); });
    (void)server.Receive(in, h);
    t1.join();
    DMQ_ASSERT_TRUE(rc1.load() == 0 && server.IsConnected());

    // Idle past the old 2 s limit: the spare keeps waiting, no re-listen
    (void)server.Receive(in, h);
    const int relistens = dmq_netx_mock::RelistenCalls().load();
    const auto end = std::chrono::steady_clock::now() + 2300ms;
    while (std::chrono::steady_clock::now() < end) {
        (void)server.Receive(in, h);
    }
    DMQ_ASSERT_TRUE(dmq_netx_mock::RelistenCalls().load() == relistens);
    DMQ_ASSERT_TRUE(server.IsConnected());

    // A new peer takes over
    auto c2Heap = std::make_unique<NetXTcpTransport>(&ip, &pool); NetXTcpTransport& c2 = *c2Heap;
    std::atomic<int> rc2{ -1 };
    std::thread t2([&]() { rc2.store(c2.Create(NetXTcpTransport::Type::CLIENT, "127.0.0.1", 7014)); });
    for (int i = 0; i < 100 && server.GetTakeoverCount() == 0; ++i) {
        (void)server.Receive(in, h);
    }
    t2.join();
    DMQ_ASSERT_TRUE(rc2.load() == 0 && server.GetTakeoverCount() == 1u);

    // NetX gives up a handshake on the spare: it listens afresh, unreported
    (void)server.Receive(in, h);   // the new spare's accept()
    dmq_netx_mock::HandshakeResets() = 1;
    for (int i = 0; i < 5; ++i) {
        (void)server.Receive(in, h);
    }
    DMQ_ASSERT_TRUE(dmq_netx_mock::HandshakeResets().load() == 0);
    DMQ_ASSERT_TRUE(errs.Count(TRANSPORT_ERR_ACCEPT_FAILED) == 0);

    // and a new peer still takes over
    auto c3Heap = std::make_unique<NetXTcpTransport>(&ip, &pool); NetXTcpTransport& c3 = *c3Heap;
    std::atomic<int> rc3{ -1 };
    std::thread t3([&]() { rc3.store(c3.Create(NetXTcpTransport::Type::CLIENT, "127.0.0.1", 7014)); });
    for (int i = 0; i < 100 && server.GetTakeoverCount() == 1; ++i) {
        (void)server.Receive(in, h);
    }
    t3.join();
    DMQ_ASSERT_TRUE(rc3.load() == 0 && server.GetTakeoverCount() == 2u);

    c1.Close();
    c2.Close();
    c3.Close();
    server.Close();
    DMQ_ASSERT_TRUE(pool.allocated.load() == 0);
    dmq_netx_mock::ActivePool() = nullptr;
}

// NetX gives up a handshake on the spare while the connection waits for data,
// then the peer leaves. The disconnect promoted the spare without checking it:
// left in LISTEN but no longer the port's listen socket, it never accepted
// again. It is now freed, and the old socket listens instead.
void TestNetXSpareResetBeforeDisconnect()
{
    NX_IP ip;
    NX_PACKET_POOL pool;
    dmq_netx_mock::ActivePool() = &pool;
    ErrorCapture errs;

    auto serverHeap = std::make_unique<NetXTcpTransport>(&ip, &pool); NetXTcpTransport& server = *serverHeap;
    DMQ_ASSERT_TRUE(server.Create(NetXTcpTransport::Type::SERVER, nullptr, 7016) == 0);
    server.SetRecvTimeout(20ms);
    ByteReader in;
    DmqHeader h;

    auto c1Heap = std::make_unique<NetXTcpTransport>(&ip, &pool); NetXTcpTransport& c1 = *c1Heap;
    std::atomic<int> rc1{ -1 };
    std::thread t1([&]() { rc1.store(c1.Create(NetXTcpTransport::Type::CLIENT, "127.0.0.1", 7016)); });
    (void)server.Receive(in, h);
    t1.join();
    DMQ_ASSERT_TRUE(rc1.load() == 0 && server.IsConnected());
    (void)server.Receive(in, h);   // the spare's accept(): it waits in SYN_RECEIVED

    dmq_netx_mock::HandshakeResetsDuringReceive() = 1;
    c1.Close();
    for (int i = 0; i < 5 && server.IsConnected(); ++i) {
        (void)server.Receive(in, h);
    }
    DMQ_ASSERT_TRUE(!server.IsConnected());
    DMQ_ASSERT_TRUE(dmq_netx_mock::HandshakeResetsDuringReceive().load() == 0);

    // A new peer still gets in
    auto c2Heap = std::make_unique<NetXTcpTransport>(&ip, &pool); NetXTcpTransport& c2 = *c2Heap;
    std::atomic<bool> done{ false };
    std::atomic<int> rc2{ -1 };
    std::thread t2([&]() {
        rc2.store(c2.Create(NetXTcpTransport::Type::CLIENT, "127.0.0.1", 7016));
        done.store(true);
    });
    while (!done.load()) {
        (void)server.Receive(in, h);
    }
    t2.join();
    DMQ_ASSERT_TRUE(rc2.load() == 0);
    for (int i = 0; i < 5 && !server.IsConnected(); ++i) {
        (void)server.Receive(in, h);
    }
    DMQ_ASSERT_TRUE(server.IsConnected());
    DMQ_ASSERT_TRUE(errs.Count(TRANSPORT_ERR_ACCEPT_FAILED) == 0);

    c2.Close();
    server.Close();
    DMQ_ASSERT_TRUE(pool.allocated.load() == 0);
    dmq_netx_mock::ActivePool() = nullptr;
}

// Close() disconnected the active socket only when a peer was connected. A
// SERVER that had polled accept() left it in SYN_RECEIVED, so unaccept and
// delete failed (NX_NOT_CLOSED) and Close() memset a socket NetX still linked.
void TestNetXCloseWhileAccepting()
{
    NX_IP ip;
    NX_PACKET_POOL pool;
    dmq_netx_mock::ActivePool() = &pool;
    const int refused = dmq_netx_mock::DeleteRefused().load();

    auto serverHeap = std::make_unique<NetXTcpTransport>(&ip, &pool); NetXTcpTransport& server = *serverHeap;
    DMQ_ASSERT_TRUE(server.Create(NetXTcpTransport::Type::SERVER, nullptr, 7015) == 0);
    server.SetRecvTimeout(0ms);
    ByteReader in;
    DmqHeader h;
    DMQ_ASSERT_TRUE(server.Receive(in, h) == ITransport::RECEIVE_NO_DATA);   // accept() now waiting
    server.Close();
    DMQ_ASSERT_TRUE(dmq_netx_mock::DeleteRefused().load() == refused);

    // The server comes back on the same port and accepts
    DMQ_ASSERT_TRUE(server.Create(NetXTcpTransport::Type::SERVER, nullptr, 7015) == 0);
    server.SetRecvTimeout(20ms);
    auto c1Heap = std::make_unique<NetXTcpTransport>(&ip, &pool); NetXTcpTransport& c1 = *c1Heap;
    std::atomic<int> rc1{ -1 };
    std::thread t1([&]() { rc1.store(c1.Create(NetXTcpTransport::Type::CLIENT, "127.0.0.1", 7015)); });
    for (int i = 0; i < 20 && !server.IsConnected(); ++i) {
        (void)server.Receive(in, h);
    }
    t1.join();
    DMQ_ASSERT_TRUE(rc1.load() == 0 && server.IsConnected());

    c1.Close();
    server.Close();
    DMQ_ASSERT_TRUE(dmq_netx_mock::DeleteRefused().load() == refused);
    DMQ_ASSERT_TRUE(pool.allocated.load() == 0);
    dmq_netx_mock::ActivePool() = nullptr;
}

// accept() failing at once (not a timeout) used to be taken for a timed-out
// slice: the accept loop spun through the timeout in no time and the error
// was swallowed. Now it is reported once per run, each Receive() sleeps out
// its timeout, and the server accepts again once accept() works.
void TestNetXAcceptErrorReportedOnce()
{
    NX_IP ip;
    NX_PACKET_POOL pool;
    dmq_netx_mock::ActivePool() = &pool;
    ErrorCapture errors;

    auto serverHeap = std::make_unique<NetXTcpTransport>(&ip, &pool); NetXTcpTransport& server = *serverHeap;
    DMQ_ASSERT_TRUE(server.Create(NetXTcpTransport::Type::SERVER, nullptr, 7010) == 0);
    server.SetRecvTimeout(50ms);

    dmq_netx_mock::AcceptFailure() = NX_NOT_ENABLED;
    ByteReader in;
    DmqHeader h;
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 3; ++i) {
        DMQ_ASSERT_TRUE(server.Receive(in, h) == -1);
    }
    DMQ_ASSERT_TRUE(std::chrono::steady_clock::now() - t0 >= 120ms);   // 3 x 50 ms, no spin
    DMQ_ASSERT_TRUE(errors.Count(TRANSPORT_ERR_ACCEPT_FAILED) == 1u);
    dmq_netx_mock::AcceptFailure() = 0;

    auto c1Heap = std::make_unique<NetXTcpTransport>(&ip, &pool); NetXTcpTransport& c1 = *c1Heap;
    std::atomic<int> rc1{ -1 };
    std::thread t1([&]() { rc1.store(c1.Create(NetXTcpTransport::Type::CLIENT, "127.0.0.1", 7010)); });
    for (int i = 0; i < 20 && !server.IsConnected(); ++i) {
        (void)server.Receive(in, h);
    }
    t1.join();
    DMQ_ASSERT_TRUE(rc1.load() == 0);
    DMQ_ASSERT_TRUE(server.IsConnected());
    DMQ_ASSERT_TRUE(errors.Count(TRANSPORT_ERR_ACCEPT_FAILED) == 1u);

    c1.Close();
    server.Close();
    DMQ_ASSERT_TRUE(pool.allocated.load() == 0);
    dmq_netx_mock::ActivePool() = nullptr;
}

// An address with anything after the fourth number is rejected (sscanf
// alone accepted "127.0.0.1junk"), as are a missing one and out-of-range parts.
void TestNetXStrictAddress()
{
    NX_IP ip;
    NX_PACKET_POOL pool;
    dmq_netx_mock::ActivePool() = &pool;

    // A server waiting in accept(), so an address parsed leniently would connect
    auto serverHeap = std::make_unique<NetXTcpTransport>(&ip, &pool); NetXTcpTransport& server = *serverHeap;
    DMQ_ASSERT_TRUE(server.Create(NetXTcpTransport::Type::SERVER, nullptr, 7011) == 0);
    server.SetRecvTimeout(0ms);
    ByteReader in;
    DmqHeader h;
    DMQ_ASSERT_TRUE(server.Receive(in, h) == ITransport::RECEIVE_NO_DATA);

    auto clientHeap = std::make_unique<NetXTcpTransport>(&ip, &pool); NetXTcpTransport& client = *clientHeap;
    DMQ_ASSERT_TRUE(client.Create(NetXTcpTransport::Type::CLIENT, "127.0.0.1junk", 7011) == -1);
    DMQ_ASSERT_TRUE(client.Create(NetXTcpTransport::Type::CLIENT, "127.0.0.256", 7011) == -1);
    DMQ_ASSERT_TRUE(client.Create(NetXTcpTransport::Type::CLIENT, nullptr, 7011) == -1);
    DMQ_ASSERT_TRUE(!client.IsConnected());
    // The same server takes a well-formed address
    DMQ_ASSERT_TRUE(client.Create(NetXTcpTransport::Type::CLIENT, "127.0.0.1", 7011) == 0);
    DMQ_ASSERT_TRUE(client.IsConnected());

    auto nullIpHeap = std::make_unique<NetXTcpTransport>(nullptr, &pool); NetXTcpTransport& nullIp = *nullIpHeap;
    DMQ_ASSERT_TRUE(nullIp.Create(NetXTcpTransport::Type::SERVER, nullptr, 7011) == -1);

    client.Close();
    server.Close();
    DMQ_ASSERT_TRUE(pool.allocated.load() == 0);
    dmq_netx_mock::ActivePool() = nullptr;
}

} // namespace

void McuTcpNetXTests()
{
    TestNetXRoundTripAndZeroByteAckSafety();
    TestNetXFragmentedAndCoalescedPackets();
    TestNetXServerAutoRelisten();
    TestNetXRelistenFailureNoSpin();
    TestNetXMidFrameStallWithinFrameTimeout();
    TestNetXNewPeerReplacesStaleConnection();
    TestNetXAcceptErrorReportedOnce();
    TestNetXIdleSpareKeepsListening();
    TestNetXSpareResetBeforeDisconnect();
    TestNetXCloseWhileAccepting();
    TestNetXStrictAddress();
}
