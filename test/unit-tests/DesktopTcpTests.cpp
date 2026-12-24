/// @file DesktopTcpTests.cpp
/// @brief Loopback tests of the desktop TCP transport (Win32TcpTransport or
/// LinuxTcpTransport, the platform's TcpTransport) over real sockets.
///
/// The shared logic (common/SocketTcpTransport.h) is unit-tested with an
/// in-memory socket simulator (McuTcpLwipTests.cpp); these check the Winsock
/// and POSIX adapters: a round trip both ways, the receive timeout honored in
/// slices, Close() ending a Receive() in progress, a bounded send to a peer
/// that stops reading, and a client dropped when its peer goes.

#include "delegate-mq/DelegateMQ.h"
#include "delegate-mq/extras/util/NetworkConnect.h"

#if defined(_WIN32) || defined(_WIN64)
#include "delegate-mq/port/transport/win32-tcp/Win32TcpTransport.h"
#elif defined(__linux__)
#include "delegate-mq/port/transport/linux-tcp/LinuxTcpTransport.h"
#endif

#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

#if defined(_WIN32) || defined(_WIN64) || defined(__linux__)

using namespace dmq;
using namespace dmq::transport;
using namespace std::chrono_literals;

namespace {

using Tcp = TcpTransport;

/// Polls the server until it has accepted n clients (each Receive() accepts).
bool AcceptClients(Tcp& server, size_t n)
{
    ByteReader in;
    DmqHeader h;
    for (int i = 0; i < 100 && server.GetClientCount() < n; ++i) {
        (void)server.Receive(in, h);
    }
    return server.GetClientCount() == n;
}

/// Receives until a frame arrives (or tries run out).
int ReceiveFrame(Tcp& t, ByteReader& in, DmqHeader& h)
{
    int rc = ITransport::RECEIVE_NO_DATA;
    for (int i = 0; i < 100 && rc == ITransport::RECEIVE_NO_DATA; ++i) {
        rc = t.Receive(in, h);
    }
    return rc;
}

void TestRoundTrip()
{
    auto server = std::make_unique<Tcp>();
    auto client = std::make_unique<Tcp>();
    DMQ_ASSERT_TRUE(server->Create(Tcp::Type::SERVER, "127.0.0.1", 28311) == 0);
    DMQ_ASSERT_TRUE(client->Create(Tcp::Type::CLIENT, "127.0.0.1", 28311) == 0);
    server->SetRecvTimeout(20ms);
    client->SetRecvTimeout(20ms);
    client->SetSendTransport(nullptr);   // no ACKs: only frames on the stream
    server->SetSendTransport(nullptr);
    DMQ_ASSERT_TRUE(AcceptClients(*server, 1));
    DMQ_ASSERT_TRUE(client->IsConnected());

    ByteWriter w;
    const char up[] = "client to server";
    w.write(up, sizeof(up));
    DMQ_ASSERT_TRUE(client->Send(w, DmqHeader(21, 1)) == 0);
    ByteReader in;
    DmqHeader h;
    DMQ_ASSERT_TRUE(ReceiveFrame(*server, in, h) == 0);
    DMQ_ASSERT_TRUE(h.GetId() == 21 && in.size() == sizeof(up));
    DMQ_ASSERT_TRUE(std::memcmp(in.data(), up, sizeof(up)) == 0);

    // A large frame the other way: a whole DMQ_MAX_MESSAGE_SIZE message, up to
    // 20000 bytes (beyond the old 4 KB desktop buffer; 4096 with DMQ_ALLOCATOR)
    const size_t bigLen = (dmq::MAX_MESSAGE_SIZE < 20000u) ? dmq::MAX_MESSAGE_SIZE : 20000u;
    std::vector<char> big(bigLen, 'b');
    ByteWriter wb;
    wb.write(big.data(), big.size());
    DMQ_ASSERT_TRUE(!wb.fail());
    DMQ_ASSERT_TRUE(server->Send(wb, DmqHeader(22, 1)) == 0);
    DMQ_ASSERT_TRUE(ReceiveFrame(*client, in, h) == 0);
    DMQ_ASSERT_TRUE(h.GetId() == 22 && in.size() == big.size());

    client->Close();
    server->Close();
}

// Receive() waits for its timeout in slices: it returns RECEIVE_NO_DATA after
// about the timeout (the old Linux client polled 1 ms whatever the timeout),
// and Close() on another thread ends a long one at once.
void TestTimeoutAndCloseWakesReceive()
{
    auto server = std::make_unique<Tcp>();
    auto client = std::make_unique<Tcp>();
    DMQ_ASSERT_TRUE(server->Create(Tcp::Type::SERVER, "127.0.0.1", 28312) == 0);
    DMQ_ASSERT_TRUE(client->Create(Tcp::Type::CLIENT, "127.0.0.1", 28312) == 0);
    server->SetRecvTimeout(20ms);
    DMQ_ASSERT_TRUE(AcceptClients(*server, 1));

    ByteReader in;
    DmqHeader h;
    client->SetRecvTimeout(100ms);
    auto t0 = std::chrono::steady_clock::now();
    DMQ_ASSERT_TRUE(client->Receive(in, h) == ITransport::RECEIVE_NO_DATA);
    auto elapsed = std::chrono::steady_clock::now() - t0;
    DMQ_ASSERT_TRUE(elapsed >= 90ms && elapsed < 1s);

    client->SetRecvTimeout(10s);
    std::atomic<int> rc{ 99 };
    std::atomic<bool> started{ false };
    std::thread rx([&]() { started = true; rc.store(client->Receive(in, h)); });
    while (!started.load())
        std::this_thread::yield();
    std::this_thread::sleep_for(100ms);     // inside its wait
    t0 = std::chrono::steady_clock::now();
    client->Close();
    rx.join();
    DMQ_ASSERT_TRUE(std::chrono::steady_clock::now() - t0 < 1s);
    DMQ_ASSERT_TRUE(rc.load() != 0);

    server->Close();
}

// A peer that stops reading: Send() fails within DMQ_TCP_SEND_TIMEOUT_MS
// instead of blocking (holding the send lock, so Close() hung).
void TestSendToStalledPeerIsBounded()
{
    auto server = std::make_unique<Tcp>();
    auto client = std::make_unique<Tcp>();
    DMQ_ASSERT_TRUE(server->Create(Tcp::Type::SERVER, "127.0.0.1", 28313) == 0);
    DMQ_ASSERT_TRUE(client->Create(Tcp::Type::CLIENT, "127.0.0.1", 28313) == 0);
    server->SetRecvTimeout(20ms);
    server->SetSendTransport(nullptr);
    DMQ_ASSERT_TRUE(AcceptClients(*server, 1));

    // The client never reads: fill the socket buffers until a send fails.
    // Chunks as large as a message may be (4096 bytes with DMQ_ALLOCATOR),
    // up to about 120 MB in all: more than any loopback buffer holds.
    const size_t chunkLen = (dmq::MAX_MESSAGE_SIZE < 60000u) ? dmq::MAX_MESSAGE_SIZE : 60000u;
    std::vector<char> chunk(chunkLen, 's');
    ByteWriter w;
    w.write(chunk.data(), chunk.size());
    DMQ_ASSERT_TRUE(!w.fail());
    const int maxSends = static_cast<int>(120000000u / chunkLen);
    int rc = 0;
    auto lastStart = std::chrono::steady_clock::now();
    for (int i = 0; i < maxSends && rc == 0; ++i) {
        lastStart = std::chrono::steady_clock::now();
        rc = server->Send(w, DmqHeader(23, static_cast<uint16_t>(i)));
    }
    DMQ_ASSERT_TRUE(rc == -1);
    DMQ_ASSERT_TRUE(std::chrono::steady_clock::now() - lastStart < dmq::TCP_SEND_TIMEOUT + 1s);

    client->Close();
    server->Close();
}

// A client that closes is dropped by the server, which keeps serving others.
void TestPeerCloseDropsClient()
{
    auto server = std::make_unique<Tcp>();
    auto c1 = std::make_unique<Tcp>();
    auto c2 = std::make_unique<Tcp>();
    DMQ_ASSERT_TRUE(server->Create(Tcp::Type::SERVER, "127.0.0.1", 28314) == 0);
    server->SetRecvTimeout(20ms);
    server->SetSendTransport(nullptr);
    DMQ_ASSERT_TRUE(c1->Create(Tcp::Type::CLIENT, "127.0.0.1", 28314) == 0);
    DMQ_ASSERT_TRUE(c2->Create(Tcp::Type::CLIENT, "127.0.0.1", 28314) == 0);
    DMQ_ASSERT_TRUE(AcceptClients(*server, 2));

    c1->Close();
    ByteReader in;
    DmqHeader h;
    for (int i = 0; i < 50 && server->GetClientCount() != 1u; ++i) {
        (void)server->Receive(in, h);
    }
    DMQ_ASSERT_TRUE(server->GetClientCount() == 1u);

    ByteWriter w;
    w.write("c2", 2);
    DMQ_ASSERT_TRUE(c2->Send(w, DmqHeader(24, 1)) == 0);
    DMQ_ASSERT_TRUE(ReceiveFrame(*server, in, h) == 0 && h.GetId() == 24);

    c2->Close();
    server->Close();
}

} // namespace

void DesktopTcpTests()
{
    dmq::util::NetworkContext net;   // WSAStartup() on Windows
    DMQ_ASSERT_TRUE(net.Ok());
    TestRoundTrip();
    TestTimeoutAndCloseWakesReceive();
    TestSendToStalledPeerIsBounded();
    TestPeerCloseDropsClient();
}

#else

void DesktopTcpTests() {}

#endif
