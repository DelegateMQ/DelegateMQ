/// @file McuTcpLwipTests.cpp
/// @brief Zero-hardware unit tests for ArmLwipTcpTransport using an in-memory
/// lwIP socket simulator (mocks/lwip/lwip/sockets.h).
///
/// Covers:
/// - ITransport & LinkNode transport API compatibility
/// - SERVER <-> CLIENT bidirectional framing & zero-payload ACKs
/// - Fragmented 1-byte reads and 3-byte short writes
/// - Multi-client SERVER up to MAX_CLIENTS (4), rejecting client #5, fair round-robin
/// - Targeted ACK back only to the sending client (not broadcast)
/// - Oversized payload rejection, invalid IP rejection, disconnect (-2) cleanup
/// - Close() interrupting a blocked Receive() promptly
/// - Send() on a SERVER not created or closed, a connection that failed a
///   send, poll() failing and a listen socket in error (reported once, no spin)

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/extras/util/Fault.h"
#include "delegate-mq/port/transport/arm-lwip-tcp/ArmLwipTcpTransport.h"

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

// Verify LinkNode API contract without pulling host Winsock/BSD headers
template <typename T, typename = void>
struct HasLinkNodeApi : std::false_type {};
template <typename T>
struct HasLinkNodeApi<T, std::void_t<
    decltype(std::declval<T&>().SetTransportMonitor(static_cast<ITransportMonitor*>(nullptr))),
    decltype(std::declval<T&>().Close())>> : std::true_type {};

static_assert(std::is_base_of<ITransport, ArmLwipTcpTransport>::value,
              "ArmLwipTcpTransport must derive from ITransport");
static_assert(HasLinkNodeApi<ArmLwipTcpTransport>::value,
              "ArmLwipTcpTransport must satisfy LinkNode transport API");

void TestBasicRoundTripAndAck()
{
    dmq_tcp_sim::Simulator::Instance().Reset();

    auto serverHeap = std::make_unique<ArmLwipTcpTransport>(); ArmLwipTcpTransport& server = *serverHeap;
    auto clientHeap = std::make_unique<ArmLwipTcpTransport>(); ArmLwipTcpTransport& client = *clientHeap;
    CountingMonitor clientMon;
    client.SetTransportMonitor(&clientMon);

    // Invalid IP for CLIENT must fail
    DMQ_ASSERT_TRUE(client.Create(ArmLwipTcpTransport::Type::CLIENT, "999.1.2.3", 5000) == -1);
    DMQ_ASSERT_TRUE(client.Create(ArmLwipTcpTransport::Type::CLIENT, nullptr, 5000) == -1);

    // SERVER accepts nullptr / "" as INADDR_ANY
    DMQ_ASSERT_TRUE(server.Create(ArmLwipTcpTransport::Type::SERVER, nullptr, 5000) == 0);
    server.SetRecvTimeout(50ms);

    DMQ_ASSERT_TRUE(client.Create(ArmLwipTcpTransport::Type::CLIENT, "127.0.0.1", 5000) == 0);
    client.SetRecvTimeout(50ms);
    DMQ_ASSERT_TRUE(client.IsConnected());
    DMQ_ASSERT_TRUE(client.GetClientCount() == 1u);

    // Oversized payload must be rejected before touching the socket
    {
        ByteWriter big;
        std::vector<char> junk(ArmLwipTcpTransport::BUFFER_SIZE, 'X');
        big.write(junk.data(), junk.size());
        DmqHeader h(1, 1);
        DMQ_ASSERT_TRUE(client.Send(big, h) == -1);
    }

    // Client -> Server message
    ByteWriter out;
    const char msg[] = "Hello lwIP TCP!";
    out.write(msg, sizeof(msg));
    DmqHeader sendHdr(42, 7);
    DMQ_ASSERT_TRUE(client.Send(out, sendHdr) == 0);

    // Server accepts client and receives message (may need one Receive() to accept,
    // or accept + receive in the same Receive() call)
    ByteReader in;
    DmqHeader recvHdr;
    int rc = server.Receive(in, recvHdr);
    if (rc == ITransport::RECEIVE_NO_DATA) {
        rc = server.Receive(in, recvHdr);
    }
    DMQ_ASSERT_TRUE(rc == 0);
    DMQ_ASSERT_TRUE(server.IsConnected());
    DMQ_ASSERT_TRUE(server.GetClientCount() == 1u);
    DMQ_ASSERT_TRUE(recvHdr.GetId() == 42);
    DMQ_ASSERT_TRUE(recvHdr.GetSeqNum() == 7);
    DMQ_ASSERT_TRUE(in.size() == sizeof(msg));
    DMQ_ASSERT_TRUE(std::memcmp(in.data(), msg, sizeof(msg)) == 0);

    // Server auto-sent ACK back to client; client receives ACK and notifies monitor
    ByteReader ackIn;
    DmqHeader ackHdr;
    DMQ_ASSERT_TRUE(client.Receive(ackIn, ackHdr) == 0);
    DMQ_ASSERT_TRUE(ackHdr.GetId() == dmq::ACK_REMOTE_ID);
    DMQ_ASSERT_TRUE(ackHdr.GetSeqNum() == 7);
    DMQ_ASSERT_TRUE(ackIn.size() == 0);
    DMQ_ASSERT_TRUE(clientMon.removedCount.load() == 1);
    DMQ_ASSERT_TRUE(clientMon.lastSeq.load() == 7);

    // Idle receive returns RECEIVE_NO_DATA
    DMQ_ASSERT_TRUE(client.Receive(ackIn, ackHdr) == ITransport::RECEIVE_NO_DATA);

    client.Close();
    server.Close();
}

void TestFragmentedReadsAndShortWrites()
{
    dmq_tcp_sim::Simulator::Instance().Reset();
    // Force 3-byte short writes and 1-byte fragmented reads!
    dmq_tcp_sim::Simulator::Instance().SetChunkLimits(3, 1);

    auto serverHeap = std::make_unique<ArmLwipTcpTransport>(); ArmLwipTcpTransport& server = *serverHeap;
    auto clientHeap = std::make_unique<ArmLwipTcpTransport>(); ArmLwipTcpTransport& client = *clientHeap;
    DMQ_ASSERT_TRUE(server.Create(ArmLwipTcpTransport::Type::SERVER, "127.0.0.1", 5001) == 0);
    DMQ_ASSERT_TRUE(client.Create(ArmLwipTcpTransport::Type::CLIENT, "127.0.0.1", 5001) == 0);
    server.SetRecvTimeout(50ms);
    client.SetRecvTimeout(50ms);

    // Send 200-byte pattern across 1-byte reads / 3-byte writes
    std::vector<char> payload(200);
    for (size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<char>((i * 37u) & 0xFFu);
    }

    ByteWriter out;
    out.write(payload.data(), payload.size());
    DmqHeader sendHdr(99, 123);
    DMQ_ASSERT_TRUE(client.Send(out, sendHdr) == 0);

    ByteReader in;
    DmqHeader recvHdr;
    int rc = server.Receive(in, recvHdr);
    if (rc == ITransport::RECEIVE_NO_DATA) {
        rc = server.Receive(in, recvHdr);
    }
    DMQ_ASSERT_TRUE(rc == 0);
    DMQ_ASSERT_TRUE(recvHdr.GetId() == 99);
    DMQ_ASSERT_TRUE(recvHdr.GetSeqNum() == 123);
    DMQ_ASSERT_TRUE(in.size() == payload.size());
    DMQ_ASSERT_TRUE(std::memcmp(in.data(), payload.data(), payload.size()) == 0);

    // Server -> Client reply also fragmented
    ByteWriter replyOut;
    const char reply[] = "fragmented-reply-ok";
    replyOut.write(reply, sizeof(reply));
    DmqHeader repHdr(100, 124);
    DMQ_ASSERT_TRUE(server.Send(replyOut, repHdr) == 0);

    // Client drains ACK for seq 123, then gets reply
    ByteReader r1;
    DmqHeader h1;
    DMQ_ASSERT_TRUE(client.Receive(r1, h1) == 0);
    DMQ_ASSERT_TRUE(h1.GetId() == dmq::ACK_REMOTE_ID);

    ByteReader r2;
    DmqHeader h2;
    DMQ_ASSERT_TRUE(client.Receive(r2, h2) == 0);
    DMQ_ASSERT_TRUE(h2.GetId() == 100);
    DMQ_ASSERT_TRUE(r2.size() == sizeof(reply));
    DMQ_ASSERT_TRUE(std::memcmp(r2.data(), reply, sizeof(reply)) == 0);

    client.Close();
    server.Close();
}

void TestMultiClientCapAndDisconnect()
{
    dmq_tcp_sim::Simulator::Instance().Reset();

    auto serverHeap = std::make_unique<ArmLwipTcpTransport>(); ArmLwipTcpTransport& server = *serverHeap;
    DMQ_ASSERT_TRUE(server.Create(ArmLwipTcpTransport::Type::SERVER, nullptr, 5002) == 0);
    server.SetRecvTimeout(20ms);

    // Connect MAX_CLIENTS clients
    constexpr size_t N = ArmLwipTcpTransport::MAX_CLIENTS;
    // On the heap: with the desktop defaults (16 clients, 64 KB buffers) the
    // array is about 2 MB
    std::vector<ArmLwipTcpTransport> clients(N);
    for (size_t i = 0; i < N; ++i) {
        DMQ_ASSERT_TRUE(clients[i].Create(ArmLwipTcpTransport::Type::CLIENT, "127.0.0.1", 5002) == 0);
        clients[i].SetRecvTimeout(20ms);
        ByteReader dummy;
        DmqHeader h;
        (void)server.Receive(dummy, h); // accepts one queued client
    }
    DMQ_ASSERT_TRUE(server.GetClientCount() == N);

    // Client #(N+1) exceeds MAX_CLIENTS: server accepts & immediately closes it
    auto extraHeap = std::make_unique<ArmLwipTcpTransport>(); ArmLwipTcpTransport& extra = *extraHeap;
    DMQ_ASSERT_TRUE(extra.Create(ArmLwipTcpTransport::Type::CLIENT, "127.0.0.1", 5002) == 0);
    extra.SetRecvTimeout(20ms);
    {
        ByteReader dummy;
        DmqHeader h;
        (void)server.Receive(dummy, h);
    }
    DMQ_ASSERT_TRUE(server.GetClientCount() == N);
    {
        ByteReader dummy;
        DmqHeader h;
        DMQ_ASSERT_TRUE(extra.Receive(dummy, h) == -2); // server dropped excess client
        DMQ_ASSERT_TRUE(!extra.IsConnected());
    }

    // Client 0 sends; ACK must go ONLY to client 0 (not broadcast to client 1!)
    ByteWriter w;
    const char tag[] = "from-c0";
    w.write(tag, sizeof(tag));
    DMQ_ASSERT_TRUE(clients[0].Send(w, DmqHeader(10, 55)) == 0);

    ByteReader srvIn;
    DmqHeader srvHdr;
    DMQ_ASSERT_TRUE(server.Receive(srvIn, srvHdr) == 0);
    DMQ_ASSERT_TRUE(srvHdr.GetId() == 10);

    ByteReader c0In, c1In;
    DmqHeader c0Hdr, c1Hdr;
    DMQ_ASSERT_TRUE(clients[0].Receive(c0In, c0Hdr) == 0);
    DMQ_ASSERT_TRUE(c0Hdr.GetId() == dmq::ACK_REMOTE_ID && c0Hdr.GetSeqNum() == 55);
    if (N > 1) {
        DMQ_ASSERT_TRUE(clients[1].Receive(c1In, c1Hdr) == ITransport::RECEIVE_NO_DATA);
    }

    // Disconnect client 0; server detects EOF and drops slot
    clients[0].Close();
    {
        ByteReader dummy;
        DmqHeader h;
        (void)server.Receive(dummy, h);
    }
    DMQ_ASSERT_TRUE(server.GetClientCount() == N - 1);

    for (size_t i = 1; i < N; ++i) clients[i].Close();
    extra.Close();
    server.Close();
}

void TestCloseUnblocksReceive()
{
    dmq_tcp_sim::Simulator::Instance().Reset();

    auto serverHeap = std::make_unique<ArmLwipTcpTransport>(); ArmLwipTcpTransport& server = *serverHeap;
    auto clientHeap = std::make_unique<ArmLwipTcpTransport>(); ArmLwipTcpTransport& client = *clientHeap;
    DMQ_ASSERT_TRUE(server.Create(ArmLwipTcpTransport::Type::SERVER, "127.0.0.1", 5003) == 0);
    DMQ_ASSERT_TRUE(client.Create(ArmLwipTcpTransport::Type::CLIENT, "127.0.0.1", 5003) == 0);
    client.SetRecvTimeout(2000ms); // long timeout

    std::atomic<int> rc{ 99 };
    std::thread rx([&]() {
        ByteReader in;
        DmqHeader h;
        rc.store(client.Receive(in, h));
    });

    std::this_thread::sleep_for(25ms);
    const auto t0 = std::chrono::steady_clock::now();
    client.Close();
    rx.join();
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();

    DMQ_ASSERT_TRUE(rc.load() == -1);
    DMQ_ASSERT_TRUE(elapsed < 500); // woke via poll slice, well below 2000 ms

    server.Close();
}

// A raw mock socket connected to the server, so a test can write a partial frame
int ConnectRawSocket(uint16_t port)
{
    int fd = lwip_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    struct sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    inet_aton("127.0.0.1", &sa.sin_addr);
    DMQ_ASSERT_TRUE(lwip_connect(fd, reinterpret_cast<struct sockaddr*>(&sa), sizeof(sa)) == 0);
    return fd;
}

// Regression (found on an ESP32-S3 over Wi-Fi): a frame that pauses part way
// for longer than the receive timeout, but within DMQ_TCP_FRAME_TIMEOUT_MS,
// must still arrive. The transport used to drop the connection after one
// receive timeout (100 ms by default) mid-frame.
void TestMidFrameStallWithinFrameTimeout()
{
    dmq_tcp_sim::Simulator::Instance().Reset();

    auto serverHeap = std::make_unique<ArmLwipTcpTransport>(); ArmLwipTcpTransport& server = *serverHeap;
    DMQ_ASSERT_TRUE(server.Create(ArmLwipTcpTransport::Type::SERVER, "127.0.0.1", 5004) == 0);
    server.SetRecvTimeout(20ms);
    const int fd = ConnectRawSocket(5004);

    char frame[DmqHeader::HEADER_SIZE + 100];
    DmqHeader h(77, 5);
    h.SetLength(100);
    h.Encode(frame);
    for (size_t i = 0; i < 100; ++i) frame[DmqHeader::HEADER_SIZE + i] = static_cast<char>(i * 3);

    std::thread writer([&]() {
        (void)lwip_send(fd, frame, DmqHeader::HEADER_SIZE + 40, 0);
        std::this_thread::sleep_for(150ms);   // > receive timeout, < frame timeout
        (void)lwip_send(fd, frame + DmqHeader::HEADER_SIZE + 40, 60, 0);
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
    DMQ_ASSERT_TRUE(rh.GetId() == 77 && rh.GetSeqNum() == 5);
    DMQ_ASSERT_TRUE(in.size() == 100);
    DMQ_ASSERT_TRUE(std::memcmp(in.data(), frame + DmqHeader::HEADER_SIZE, 100) == 0);
    DMQ_ASSERT_TRUE(server.GetClientCount() == 1u);

    (void)lwip_close(fd);
    server.Close();
}

// A frame that stops part way for good is dropped after DMQ_TCP_FRAME_TIMEOUT_MS
// (TCP has no resync point), not before.
void TestMidFrameStallBeyondFrameTimeoutDrops()
{
    dmq_tcp_sim::Simulator::Instance().Reset();

    auto serverHeap = std::make_unique<ArmLwipTcpTransport>(); ArmLwipTcpTransport& server = *serverHeap;
    DMQ_ASSERT_TRUE(server.Create(ArmLwipTcpTransport::Type::SERVER, "127.0.0.1", 5005) == 0);
    server.SetRecvTimeout(20ms);
    const int fd = ConnectRawSocket(5005);

    char frame[DmqHeader::HEADER_SIZE + 100] = {};
    DmqHeader h(78, 6);
    h.SetLength(100);
    h.Encode(frame);
    (void)lwip_send(fd, frame, DmqHeader::HEADER_SIZE + 40, 0);   // the rest never comes

    ByteReader in;
    DmqHeader rh;
    // The first Receive() accepts the client and blocks inside the partial
    // frame until the frame deadline, then drops it (count back to 0)
    const auto t0 = std::chrono::steady_clock::now();
    do {
        DMQ_ASSERT_TRUE(server.Receive(in, rh) != 0);   // never a frame
    } while (server.GetClientCount() != 0u &&
             std::chrono::steady_clock::now() - t0 < dmq::TCP_FRAME_TIMEOUT + 1s);
    const auto elapsed = std::chrono::steady_clock::now() - t0;

    DMQ_ASSERT_TRUE(server.GetClientCount() == 0u);
    DMQ_ASSERT_TRUE(elapsed >= dmq::TCP_FRAME_TIMEOUT - 100ms);   // not dropped early
    DMQ_ASSERT_TRUE(elapsed < dmq::TCP_FRAME_TIMEOUT + 1s);

    (void)lwip_close(fd);
    server.Close();
}

// A peer whose receive buffer is full for a while (it reads again within
// DMQ_TCP_SEND_TIMEOUT_MS) gets the whole frame: Send() waits for room.
void TestSendWaitsForSlowPeer()
{
    dmq_tcp_sim::Simulator::Instance().Reset();
    dmq_tcp_sim::Simulator::Instance().SetSendCapacity(64);   // peer buffer: 64 bytes

    auto serverHeap = std::make_unique<ArmLwipTcpTransport>(); ArmLwipTcpTransport& server = *serverHeap;
    DMQ_ASSERT_TRUE(server.Create(ArmLwipTcpTransport::Type::SERVER, "127.0.0.1", 5006) == 0);
    server.SetRecvTimeout(20ms);
    const int fd = ConnectRawSocket(5006);
    {
        ByteReader in;
        DmqHeader h;
        (void)server.Receive(in, h);   // accept
    }
    DMQ_ASSERT_TRUE(server.GetClientCount() == 1u);

    // The peer reads nothing for 300 ms, then drains
    std::vector<char> got;
    std::thread reader([&]() {
        std::this_thread::sleep_for(300ms);
        char buf[64];
        const auto end = std::chrono::steady_clock::now() + 3s;
        while (got.size() < DmqHeader::HEADER_SIZE + 500 && std::chrono::steady_clock::now() < end) {
            const ssize_t r = lwip_recv(fd, buf, sizeof(buf), 0);
            if (r > 0) got.insert(got.end(), buf, buf + r);
        }
    });

    std::vector<char> payload(500, 'p');
    ByteWriter w;
    w.write(payload.data(), payload.size());
    const auto t0 = std::chrono::steady_clock::now();
    DMQ_ASSERT_TRUE(server.Send(w, DmqHeader(60, 1)) == 0);
    const auto waited = std::chrono::steady_clock::now() - t0;
    reader.join();

    DMQ_ASSERT_TRUE(waited >= 250ms);                       // it did wait for room
    DMQ_ASSERT_TRUE(got.size() == DmqHeader::HEADER_SIZE + 500);
    DMQ_ASSERT_TRUE(std::memcmp(got.data() + DmqHeader::HEADER_SIZE, payload.data(), 500) == 0);
    DMQ_ASSERT_TRUE(server.GetClientCount() == 1u);

    (void)lwip_close(fd);
    server.Close();
    dmq_tcp_sim::Simulator::Instance().SetSendCapacity(0);
}

// A peer that never reads: Send() gives up after DMQ_TCP_SEND_TIMEOUT_MS
// (it used to block until TCP itself gave up, minutes on a real stack), and
// the connection is shut down and then dropped by Receive().
void TestSendStalledPeerDropped()
{
    dmq_tcp_sim::Simulator::Instance().Reset();
    dmq_tcp_sim::Simulator::Instance().SetSendCapacity(64);

    auto clientHeap = std::make_unique<ArmLwipTcpTransport>(); ArmLwipTcpTransport& client = *clientHeap;
    auto serverHeap = std::make_unique<ArmLwipTcpTransport>(); ArmLwipTcpTransport& server = *serverHeap;
    DMQ_ASSERT_TRUE(server.Create(ArmLwipTcpTransport::Type::SERVER, "127.0.0.1", 5007) == 0);
    DMQ_ASSERT_TRUE(client.Create(ArmLwipTcpTransport::Type::CLIENT, "127.0.0.1", 5007) == 0);
    client.SetRecvTimeout(20ms);
    // The server never calls Receive(): it never reads what the client sends

    std::vector<char> payload(500, 's');
    ByteWriter w;
    w.write(payload.data(), payload.size());
    const auto t0 = std::chrono::steady_clock::now();
    DMQ_ASSERT_TRUE(client.Send(w, DmqHeader(61, 1)) == -1);
    const auto elapsed = std::chrono::steady_clock::now() - t0;
    DMQ_ASSERT_TRUE(elapsed >= dmq::TCP_SEND_TIMEOUT - 100ms);
    DMQ_ASSERT_TRUE(elapsed < dmq::TCP_SEND_TIMEOUT + 1s);

    // The failed connection counts as gone at once, and a second Send()
    // fails without waiting out the send timeout again
    DMQ_ASSERT_TRUE(!client.IsConnected());
    const auto t1 = std::chrono::steady_clock::now();
    DMQ_ASSERT_TRUE(client.Send(w, DmqHeader(61, 2)) == -1);
    DMQ_ASSERT_TRUE(std::chrono::steady_clock::now() - t1 < 100ms);

    // Receive() sees the shut-down connection and drops it
    ByteReader in;
    DmqHeader h;
    DMQ_ASSERT_TRUE(client.Receive(in, h) == -2);
    DMQ_ASSERT_TRUE(!client.IsConnected());

    client.Close();
    server.Close();
    dmq_tcp_sim::Simulator::Instance().SetSendCapacity(0);
}

// accept() failing (e.g. ENFILE, the stack's descriptor table full) leaves the
// connection queued and the listen socket readable. The server must back off
// (retry about every 100 ms) instead of spinning on poll() + accept().
void TestAcceptFailureBacksOff()
{
    auto& sim = dmq_tcp_sim::Simulator::Instance();
    sim.Reset();

    auto serverHeap = std::make_unique<ArmLwipTcpTransport>(); ArmLwipTcpTransport& server = *serverHeap;
    auto clientHeap = std::make_unique<ArmLwipTcpTransport>(); ArmLwipTcpTransport& client = *clientHeap;
    DMQ_ASSERT_TRUE(server.Create(ArmLwipTcpTransport::Type::SERVER, "127.0.0.1", 5010) == 0);
    DMQ_ASSERT_TRUE(client.Create(ArmLwipTcpTransport::Type::CLIENT, "127.0.0.1", 5010) == 0);

    sim.SetAcceptError(ENFILE);
    server.SetRecvTimeout(300ms);
    const int calls0 = sim.GetAcceptCalls();
    ByteReader in;
    DmqHeader h;
    DMQ_ASSERT_TRUE(server.Receive(in, h) == ITransport::RECEIVE_NO_DATA);
    const int calls = sim.GetAcceptCalls() - calls0;
    DMQ_ASSERT_TRUE(calls >= 1 && calls <= 5);     // ~3 in 300 ms; a busy loop makes thousands
    DMQ_ASSERT_TRUE(server.GetAcceptFailureCount() == static_cast<uint32_t>(calls));
    DMQ_ASSERT_TRUE(server.GetClientCount() == 0u);

    // Descriptors free again: the queued connection is accepted
    sim.SetAcceptError(0);
    DMQ_ASSERT_TRUE(server.Receive(in, h) == ITransport::RECEIVE_NO_DATA);
    DMQ_ASSERT_TRUE(server.GetClientCount() == 1u);

    client.Close();
    server.Close();
}

// A stack that refuses SO_RCVTIMEO would leave recv() blocking with no bound:
// a CLIENT fails Create(), and a SERVER rejects the connection.
void TestRecvTimeoutRefused()
{
    auto& sim = dmq_tcp_sim::Simulator::Instance();
    sim.Reset();

    auto serverHeap = std::make_unique<ArmLwipTcpTransport>(); ArmLwipTcpTransport& server = *serverHeap;
    DMQ_ASSERT_TRUE(server.Create(ArmLwipTcpTransport::Type::SERVER, "127.0.0.1", 5011) == 0);

    sim.SetRcvTimeoFails(true);
    auto refusedHeap = std::make_unique<ArmLwipTcpTransport>(); ArmLwipTcpTransport& refused = *refusedHeap;
    DMQ_ASSERT_TRUE(refused.Create(ArmLwipTcpTransport::Type::CLIENT, "127.0.0.1", 5011) == -1);
    DMQ_ASSERT_TRUE(!refused.IsConnected());

    // The server side: the client connects, then the server's option fails
    sim.SetRcvTimeoFails(false);
    auto clientHeap = std::make_unique<ArmLwipTcpTransport>(); ArmLwipTcpTransport& client = *clientHeap;
    DMQ_ASSERT_TRUE(client.Create(ArmLwipTcpTransport::Type::CLIENT, "127.0.0.1", 5011) == 0);
    sim.SetRcvTimeoFails(true);
    server.SetRecvTimeout(50ms);
    ByteReader in;
    DmqHeader h;
    (void)server.Receive(in, h);
    DMQ_ASSERT_TRUE(server.GetClientCount() == 0u);
    sim.SetRcvTimeoFails(false);

    client.Close();
    server.Close();
}

// A SERVER that was never created, or was closed, fails Send(); one that is
// open with no client returns 0 (a broadcast to nobody, documented).
void TestSendOnClosedServer()
{
    dmq_tcp_sim::Simulator::Instance().Reset();

    auto serverHeap = std::make_unique<ArmLwipTcpTransport>(); ArmLwipTcpTransport& server = *serverHeap;
    ByteWriter w;
    w.write("x", 1);
    DMQ_ASSERT_TRUE(server.Send(w, DmqHeader(70, 1)) == -1);    // never created

    DMQ_ASSERT_TRUE(server.Create(ArmLwipTcpTransport::Type::SERVER, "127.0.0.1", 5012) == 0);
    DMQ_ASSERT_TRUE(server.Send(w, DmqHeader(70, 2)) == 0);     // open, no client
    server.Close();
    DMQ_ASSERT_TRUE(server.Send(w, DmqHeader(70, 3)) == -1);    // closed

    // A failed ByteWriter fails even with no client to send to
    DMQ_ASSERT_TRUE(server.Create(ArmLwipTcpTransport::Type::SERVER, "127.0.0.1", 5012) == 0);
    ByteWriter bad;
    bad.setfail();
    DMQ_ASSERT_TRUE(server.Send(bad, DmqHeader(70, 4)) == -1);
    server.Close();
}

// poll() failing fails at once on every call: Receive() reports it once,
// sleeps out a slice each time (no busy loop), and works again once poll does.
void TestPollFailureReportedOnce()
{
    auto& sim = dmq_tcp_sim::Simulator::Instance();
    sim.Reset();
    ErrorCapture errors;

    auto serverHeap = std::make_unique<ArmLwipTcpTransport>(); ArmLwipTcpTransport& server = *serverHeap;
    auto clientHeap = std::make_unique<ArmLwipTcpTransport>(); ArmLwipTcpTransport& client = *clientHeap;
    DMQ_ASSERT_TRUE(server.Create(ArmLwipTcpTransport::Type::SERVER, "127.0.0.1", 5013) == 0);
    DMQ_ASSERT_TRUE(client.Create(ArmLwipTcpTransport::Type::CLIENT, "127.0.0.1", 5013) == 0);
    server.SetRecvTimeout(50ms);
    client.SetRecvTimeout(50ms);

    sim.SetPollError(EIO);
    ByteReader in;
    DmqHeader h;
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 5; ++i) {
        DMQ_ASSERT_TRUE(server.Receive(in, h) == -1);
        DMQ_ASSERT_TRUE(client.Receive(in, h) == -1);
    }
    DMQ_ASSERT_TRUE(std::chrono::steady_clock::now() - t0 >= 90ms);   // 10 calls x 10 ms slice
    DMQ_ASSERT_TRUE(errors.Count(TRANSPORT_ERR_RECV_FAILED) == 2u);    // once per transport
    DMQ_ASSERT_TRUE(client.IsConnected());

    // poll() works again: the server accepts and the message gets through
    sim.SetPollError(0);
    ByteWriter w;
    w.write("hi", 2);
    DMQ_ASSERT_TRUE(client.Send(w, DmqHeader(71, 1)) == 0);
    int rc = ITransport::RECEIVE_NO_DATA;
    for (int i = 0; i < 5 && rc != 0; ++i) {
        rc = server.Receive(in, h);
    }
    DMQ_ASSERT_TRUE(rc == 0 && h.GetId() == 71);

    // A second failure run is reported again
    sim.SetPollError(EIO);
    DMQ_ASSERT_TRUE(server.Receive(in, h) == -1);
    DMQ_ASSERT_TRUE(errors.Count(TRANSPORT_ERR_RECV_FAILED) == 3u);
    sim.SetPollError(0);

    client.Close();
    server.Close();
}

// A listen socket in error: reported once, the server backs off from it and
// keeps serving its connected client.
void TestListenErrorKeepsClients()
{
    auto& sim = dmq_tcp_sim::Simulator::Instance();
    sim.Reset();
    ErrorCapture errors;

    auto serverHeap = std::make_unique<ArmLwipTcpTransport>(); ArmLwipTcpTransport& server = *serverHeap;
    auto clientHeap = std::make_unique<ArmLwipTcpTransport>(); ArmLwipTcpTransport& client = *clientHeap;
    DMQ_ASSERT_TRUE(server.Create(ArmLwipTcpTransport::Type::SERVER, "127.0.0.1", 5014) == 0);
    DMQ_ASSERT_TRUE(client.Create(ArmLwipTcpTransport::Type::CLIENT, "127.0.0.1", 5014) == 0);
    server.SetRecvTimeout(50ms);
    ByteReader in;
    DmqHeader h;
    (void)server.Receive(in, h);   // accept
    DMQ_ASSERT_TRUE(server.GetClientCount() == 1u);

    sim.SetListenError(true);
    for (int i = 0; i < 3; ++i) {
        DMQ_ASSERT_TRUE(server.Receive(in, h) == ITransport::RECEIVE_NO_DATA);
    }
    DMQ_ASSERT_TRUE(errors.Count(TRANSPORT_ERR_ACCEPT_FAILED) == 1u);

    ByteWriter w;
    w.write("ok", 2);
    DMQ_ASSERT_TRUE(client.Send(w, DmqHeader(72, 1)) == 0);
    DMQ_ASSERT_TRUE(server.Receive(in, h) == 0 && h.GetId() == 72);

    // No clients left: Receive() still waits out its timeout, no spin
    sim.SetListenError(true);
    client.Close();
    DMQ_ASSERT_TRUE(server.Receive(in, h) == ITransport::RECEIVE_NO_DATA);   // drops the client
    const auto t0 = std::chrono::steady_clock::now();
    const int polls = sim.GetPollCalls();
    DMQ_ASSERT_TRUE(server.Receive(in, h) == ITransport::RECEIVE_NO_DATA);
    DMQ_ASSERT_TRUE(std::chrono::steady_clock::now() - t0 >= 40ms);
    DMQ_ASSERT_TRUE(sim.GetPollCalls() - polls <= 2);   // slept out, not polled in a loop
    DMQ_ASSERT_TRUE(errors.Count(TRANSPORT_ERR_ACCEPT_FAILED) == 1u);
    sim.SetListenError(false);
    server.Close();
}

// A failed send leaves a connection dead (shut down) until Receive() closes
// it. Receive() accepted before closing those, so with every slot dead a new
// client was rejected, and a frame a dead client had sent was still delivered
// (and ACKed into the dead socket). Dead slots are now closed first.
void TestDeadSlotsFreedBeforeAccept()
{
    auto& sim = dmq_tcp_sim::Simulator::Instance();
    sim.Reset();
    ErrorCapture errors;

    auto serverHeap = std::make_unique<ArmLwipTcpTransport>(); ArmLwipTcpTransport& server = *serverHeap;
    DMQ_ASSERT_TRUE(server.Create(ArmLwipTcpTransport::Type::SERVER, nullptr, 5015) == 0);
    server.SetRecvTimeout(20ms);
    ByteReader in;
    DmqHeader h;

    constexpr size_t N = ArmLwipTcpTransport::MAX_CLIENTS;
    // Heap: with the desktop defaults each transport is ~131 KB
    auto clientsHeap = std::make_unique<ArmLwipTcpTransport[]>(N);
    ArmLwipTcpTransport* const clients = clientsHeap.get();
    for (size_t i = 0; i < N; ++i) {
        DMQ_ASSERT_TRUE(clients[i].Create(ArmLwipTcpTransport::Type::CLIENT, "127.0.0.1", 5015) == 0);
        (void)server.Receive(in, h);   // accepts it
    }
    DMQ_ASSERT_TRUE(server.GetClientCount() == N);

    // Client 0 sends a frame the server hasn't read; then every client goes
    ByteWriter w;
    w.write("old", 3);
    DMQ_ASSERT_TRUE(clients[0].Send(w, DmqHeader(80, 1)) == 0);
    for (size_t i = 0; i < N; ++i) {
        clients[i].Close();
    }
    // The server's broadcast fails on each: every slot is dead
    DMQ_ASSERT_TRUE(server.Send(w, DmqHeader(81, 1)) == -1);
    DMQ_ASSERT_TRUE(server.GetClientCount() == 0u);

    // A new client gets a slot, and the dead client's frame isn't delivered
    auto newcomerHeap = std::make_unique<ArmLwipTcpTransport>(); ArmLwipTcpTransport& newcomer = *newcomerHeap;
    DMQ_ASSERT_TRUE(newcomer.Create(ArmLwipTcpTransport::Type::CLIENT, "127.0.0.1", 5015) == 0);
    DMQ_ASSERT_TRUE(server.Receive(in, h) == ITransport::RECEIVE_NO_DATA);
    DMQ_ASSERT_TRUE(server.GetClientCount() == 1u);
    DMQ_ASSERT_TRUE(errors.Count(TRANSPORT_ERR_CLIENT_REJECTED) == 0);

    ByteWriter w2;
    w2.write("new", 3);
    DMQ_ASSERT_TRUE(newcomer.Send(w2, DmqHeader(82, 1)) == 0);
    DMQ_ASSERT_TRUE(server.Receive(in, h) == 0 && h.GetId() == 82);

    newcomer.Close();
    server.Close();
}

// One Receive() that closes every dead slot and finds the listen socket in
// error reports the error. Reports used to queue in a 4-entry list that the
// closed slots filled, so the error was latched but never reported.
void TestReportsKeptWhenSlotsReaped()
{
    auto& sim = dmq_tcp_sim::Simulator::Instance();
    sim.Reset();
    ErrorCapture errors;

    auto serverHeap = std::make_unique<ArmLwipTcpTransport>(); ArmLwipTcpTransport& server = *serverHeap;
    DMQ_ASSERT_TRUE(server.Create(ArmLwipTcpTransport::Type::SERVER, nullptr, 5016) == 0);
    server.SetRecvTimeout(20ms);
    ByteReader in;
    DmqHeader h;

    constexpr size_t N = ArmLwipTcpTransport::MAX_CLIENTS;
    // Heap: with the desktop defaults each transport is ~131 KB
    auto clientsHeap = std::make_unique<ArmLwipTcpTransport[]>(N);
    ArmLwipTcpTransport* const clients = clientsHeap.get();
    for (size_t i = 0; i < N; ++i) {
        DMQ_ASSERT_TRUE(clients[i].Create(ArmLwipTcpTransport::Type::CLIENT, "127.0.0.1", 5016) == 0);
        (void)server.Receive(in, h);   // accepts it
    }
    for (size_t i = 0; i < N; ++i) {
        clients[i].Close();
    }
    ByteWriter w;
    w.write("x", 1);
    DMQ_ASSERT_TRUE(server.Send(w, DmqHeader(83, 1)) == -1);   // every slot dead

    sim.SetListenError(true);
    DMQ_ASSERT_TRUE(server.Receive(in, h) == ITransport::RECEIVE_NO_DATA);
    DMQ_ASSERT_TRUE(errors.Count(TRANSPORT_ERR_ACCEPT_FAILED) == 1u);
    sim.SetListenError(false);
    server.Close();
}

// Issue #51: Create() closed the old sockets before taking its locks, so two
// Create() calls on different threads could both close nothing and then each
// open a socket; the second overwrote (leaked) the first's.
// Each Create() logs an INF line, and the tests below make thousands of them:
// drops INF lines while alive and forwards the rest to the previous handler,
// restored after (also if the test throws, so a later pass never saves this
// filter as its "previous" handler).
class DropInfLogs
{
public:
    DropInfLogs() { s_prev = dmq::GetLogHandler(); dmq::SetLogHandler(&Filter); }
    ~DropInfLogs() { dmq::SetLogHandler(s_prev.load()); }
    DropInfLogs(const DropInfLogs&) = delete;
    DropInfLogs& operator=(const DropInfLogs&) = delete;

private:
    static void Filter(dmq::LogLevel level, const char* tag, const char* msg)
    {
        if (level == dmq::LogLevel::INF)
            return;
        if (const dmq::LogHandler prev = s_prev.load())
            prev(level, tag, msg);
    }
    static inline std::atomic<dmq::LogHandler> s_prev{ nullptr };
};

// Issue #51: Create() closed the old sockets before taking its locks, so two
// Create() calls on different threads could both close nothing and then each
// open a socket; the second overwrote (leaked) the first's.
void TestConcurrentCreateNoLeak()
{
    auto& sim = dmq_tcp_sim::Simulator::Instance();
    sim.Reset();

    auto serverHeap = std::make_unique<ArmLwipTcpTransport>(); ArmLwipTcpTransport& server = *serverHeap;
    auto clientHeap = std::make_unique<ArmLwipTcpTransport>(); ArmLwipTcpTransport& client = *clientHeap;
    DMQ_ASSERT_TRUE(server.Create(ArmLwipTcpTransport::Type::SERVER, "127.0.0.1", 5017) == 0);

    // The window is narrow (between closing and taking the locks): the old code
    // leaked about once per 800 calls here, so this many make a miss unlikely
    static constexpr int ITERATIONS = 2000;
    std::atomic<int> failures{ 0 };
    auto creator = [&client, &failures]() {
        for (int i = 0; i < ITERATIONS; ++i) {
            if (client.Create(ArmLwipTcpTransport::Type::CLIENT, "127.0.0.1", 5017) != 0)
                failures.fetch_add(1);
            std::this_thread::yield();
        }
    };
    {
        DropInfLogs quiet;
        std::thread a(creator);
        std::thread b(creator);
        a.join();
        b.join();
    }
    DMQ_ASSERT_TRUE(failures.load() == 0);

    // One client socket left open: the last Create()'s
    client.Close();
    // Closing the listener closes the connections still queued on it
    server.Close();
    DMQ_ASSERT_TRUE(sim.GetOpenCount() == 0);
}

// The same for a SERVER: each Create() replaces the listener on the same port.
// Before #51 the second call's bind() could find the port still held by the
// first call's listener and fail.
void TestConcurrentServerCreate()
{
    auto& sim = dmq_tcp_sim::Simulator::Instance();
    sim.Reset();

    auto serverHeap = std::make_unique<ArmLwipTcpTransport>(); ArmLwipTcpTransport& server = *serverHeap;
    static constexpr int ITERATIONS = 200;
    std::atomic<int> failures{ 0 };
    auto creator = [&server, &failures]() {
        for (int i = 0; i < ITERATIONS; ++i) {
            if (server.Create(ArmLwipTcpTransport::Type::SERVER, "127.0.0.1", 5018) != 0)
                failures.fetch_add(1);
            std::this_thread::yield();
        }
    };
    {
        DropInfLogs quiet;
        std::thread a(creator);
        std::thread b(creator);
        a.join();
        b.join();
    }
    DMQ_ASSERT_TRUE(failures.load() == 0);
    DMQ_ASSERT_TRUE(sim.GetOpenCount() == 1);   // the last listener
    server.Close();
    DMQ_ASSERT_TRUE(sim.GetOpenCount() == 0);
}

// Create() on a transport whose Receive() is blocked on another thread wakes
// it within a poll slice (m_closing), as Close() does, instead of waiting out
// the receive timeout for m_recvMutex.
void TestCreateUnblocksReceive()
{
    dmq_tcp_sim::Simulator::Instance().Reset();

    auto serverHeap = std::make_unique<ArmLwipTcpTransport>(); ArmLwipTcpTransport& server = *serverHeap;
    auto clientHeap = std::make_unique<ArmLwipTcpTransport>(); ArmLwipTcpTransport& client = *clientHeap;
    DMQ_ASSERT_TRUE(server.Create(ArmLwipTcpTransport::Type::SERVER, "127.0.0.1", 5019) == 0);
    DMQ_ASSERT_TRUE(client.Create(ArmLwipTcpTransport::Type::CLIENT, "127.0.0.1", 5019) == 0);
    client.SetRecvTimeout(2000ms); // long timeout

    std::atomic<bool> returned{ false };
    std::thread rx([&]() {
        ByteReader in;
        DmqHeader h;
        (void)client.Receive(in, h);   // the result is the closed socket's; only the timing matters
        returned = true;
    });

    std::this_thread::sleep_for(25ms);
    const auto t0 = std::chrono::steady_clock::now();
    DMQ_ASSERT_TRUE(client.Create(ArmLwipTcpTransport::Type::CLIENT, "127.0.0.1", 5019) == 0);
    rx.join();
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();

    DMQ_ASSERT_TRUE(returned.load());
    DMQ_ASSERT_TRUE(elapsed < 500); // woke via poll slice, well below 2000 ms

    client.Close();
    server.Close();
}

} // namespace

void McuTcpLwipTests()
{
    TestBasicRoundTripAndAck();
    TestFragmentedReadsAndShortWrites();
    TestMultiClientCapAndDisconnect();
    TestCloseUnblocksReceive();
    TestMidFrameStallWithinFrameTimeout();
    TestMidFrameStallBeyondFrameTimeoutDrops();
    TestSendWaitsForSlowPeer();
    TestSendStalledPeerDropped();
    TestAcceptFailureBacksOff();
    TestRecvTimeoutRefused();
    TestSendOnClosedServer();
    TestPollFailureReportedOnce();
    TestListenErrorKeepsClients();
    TestDeadSlotsFreedBeforeAccept();
    TestReportsKeptWhenSlotsReaped();
    TestConcurrentCreateNoLeak();
    TestConcurrentServerCreate();
    TestCreateUnblocksReceive();
}
