/// @file DesktopIpcTests.cpp
/// @brief Loopback tests of the desktop datagram and IPC transports over real
/// sockets and pipes: UDP (Win32UdpTransport / LinuxUdpTransport), multicast,
/// the Win32 named pipe and the Linux Unix domain socket.
///
/// Each checks a round trip (a message as large as DMQ_MAX_MESSAGE_SIZE allows
/// where the transport carries one), SetRecvTimeout(0) checking once without
/// waiting, Close() ending a Receive() in progress, and that a Receive() that
/// can't get anything waits out its timeout rather than returning at once.

#include "delegate-mq/DelegateMQ.h"
#include "delegate-mq/extras/util/NetworkConnect.h"

#if defined(_WIN32) || defined(_WIN64)
#include "delegate-mq/port/transport/win32-udp/Win32UdpTransport.h"
#include "delegate-mq/port/transport/win32-udp/MulticastTransport.h"
#include "delegate-mq/port/transport/win32-pipe/Win32PipeTransport.h"
#elif defined(__linux__)
#include "delegate-mq/port/transport/linux-udp/LinuxUdpTransport.h"
#include "delegate-mq/port/transport/linux-udp/MulticastTransport.h"
#include "delegate-mq/port/transport/linux-uds/LinuxUdsTransport.h"
#endif

#include <atomic>
#include <chrono>
#include <cstring>
#include <iostream>
#include <memory>
#include <thread>
#include <vector>

#if defined(_WIN32) || defined(_WIN64) || defined(__linux__)

using namespace dmq;
using namespace dmq::transport;
using namespace std::chrono_literals;

namespace {

#if defined(_WIN32) || defined(_WIN64)
using Udp = Win32UdpTransport;
#else
using Udp = LinuxUdpTransport;
#endif

using Clock = std::chrono::steady_clock;

/// Receives until a message arrives (or tries run out).
template <class T>
int ReceiveMsg(T& t, ByteReader& in, DmqHeader& h)
{
    int rc = ITransport::RECEIVE_NO_DATA;
    for (int i = 0; i < 100 && rc == ITransport::RECEIVE_NO_DATA; ++i) {
        rc = t.Receive(in, h);
    }
    return rc;
}

/// A Receive() on another thread with a long timeout returns soon after Close().
template <class T>
void CheckCloseWakesReceive(T& t)
{
    t.SetRecvTimeout(5000ms);
    std::atomic<bool> started{ false };
    std::atomic<int> rc{ 1 };
    std::thread rx([&] {
        ByteReader in;
        DmqHeader h;
        started = true;
        rc = t.Receive(in, h);
    });
    while (!started.load())
        std::this_thread::yield();
    std::this_thread::sleep_for(50ms);      // inside its wait
    const auto t0 = Clock::now();
    t.Close();
    rx.join();
    DMQ_ASSERT_TRUE(Clock::now() - t0 < 1000ms);
    DMQ_ASSERT_TRUE(rc.load() != 0);
}

void TestUdp()
{
    constexpr uint16_t PORT = 28321;
    auto sub = std::make_unique<Udp>();
    auto pub = std::make_unique<Udp>();
    DMQ_ASSERT_TRUE(sub->Create(Udp::Type::SUB, nullptr, PORT) == 0);
    DMQ_ASSERT_TRUE(pub->Create(Udp::Type::PUB, "127.0.0.1", PORT) == 0);
    sub->SetSendTransport(nullptr);     // no ACKs: the PUB below receives nothing
    ByteReader in;
    DmqHeader h;

    // A PUB that hasn't sent can receive nothing: it waits out its timeout
    // (an unbound Winsock socket used to return at once, so a loop spun)
    pub->SetRecvTimeout(50ms);
    auto t0 = Clock::now();
    DMQ_ASSERT_TRUE(pub->Receive(in, h) == ITransport::RECEIVE_NO_DATA);
    DMQ_ASSERT_TRUE(Clock::now() - t0 >= 40ms);

    // 0: checks once, no wait
    sub->SetRecvTimeout(0ms);
    t0 = Clock::now();
    DMQ_ASSERT_TRUE(sub->Receive(in, h) == ITransport::RECEIVE_NO_DATA);
    DMQ_ASSERT_TRUE(Clock::now() - t0 < 200ms);

    // Round trip, small and large (the buffers hold a whole message now)
    sub->SetRecvTimeout(100ms);
    ByteWriter w;
    w.write("udp", 3);
    DMQ_ASSERT_TRUE(pub->Send(w, DmqHeader(31, 1)) == 0);
    DMQ_ASSERT_TRUE(ReceiveMsg(*sub, in, h) == 0 && h.GetId() == 31 && in.remaining() == 3u);

    const size_t bigLen = (dmq::MAX_MESSAGE_SIZE < 20000u) ? dmq::MAX_MESSAGE_SIZE : 20000u;
    std::vector<char> big(bigLen, 'u');
    ByteWriter wb;
    wb.write(big.data(), big.size());
    DMQ_ASSERT_TRUE(pub->Send(wb, DmqHeader(32, 2)) == 0);
    DMQ_ASSERT_TRUE(ReceiveMsg(*sub, in, h) == 0 && h.GetId() == 32 && in.remaining() == bigLen);

#if defined(__linux__)
    // A SUB address that doesn't parse fails rather than binding every interface
    Udp bad;
    DMQ_ASSERT_TRUE(bad.Create(Udp::Type::SUB, "1.2.3", PORT + 1) == -1);
#endif

    CheckCloseWakesReceive(*sub);
    pub->Close();
}

void TestMulticast()
{
    // Needs a multicast-capable interface; skipped where joining fails (CI containers)
    MulticastTransport sub;
    if (sub.Create(MulticastTransport::Type::SUB, "239.255.0.41", 28322) != 0) {
        std::cout << "DesktopIpc: multicast join failed, multicast test skipped" << std::endl;
        return;
    }
    ByteReader in;
    DmqHeader h;
    sub.SetRecvTimeout(0ms);
    const auto t0 = Clock::now();
    DMQ_ASSERT_TRUE(sub.Receive(in, h) == ITransport::RECEIVE_NO_DATA);
    DMQ_ASSERT_TRUE(Clock::now() - t0 < 200ms);
    CheckCloseWakesReceive(sub);
}

#if defined(_WIN32) || defined(_WIN64)
void TestPipe()
{
    const char* NAME = "\\\\.\\pipe\\dmq-unit-test-41";
    auto server = std::make_unique<Win32PipeTransport>();
    auto client = std::make_unique<Win32PipeTransport>();
    DMQ_ASSERT_TRUE(server->Create(Win32PipeTransport::Type::SUB, NAME) == 0);
    DMQ_ASSERT_TRUE(client->Create(Win32PipeTransport::Type::PUB, NAME) == 0);
    ByteReader in;
    DmqHeader h;

    // Default 100 ms wait; 0 checks once
    auto t0 = Clock::now();
    DMQ_ASSERT_TRUE(server->Receive(in, h) == ITransport::RECEIVE_NO_DATA);
    DMQ_ASSERT_TRUE(Clock::now() - t0 >= 80ms);
    server->SetRecvTimeout(0ms);
    t0 = Clock::now();
    DMQ_ASSERT_TRUE(server->Receive(in, h) == ITransport::RECEIVE_NO_DATA);
    DMQ_ASSERT_TRUE(Clock::now() - t0 < 60ms);

    // Both ways, and a message as large as DMQ_MAX_MESSAGE_SIZE
    server->SetRecvTimeout(100ms);
    ByteWriter w;
    w.write("pipe", 4);
    DMQ_ASSERT_TRUE(client->Send(w, DmqHeader(41, 1)) == 0);
    DMQ_ASSERT_TRUE(ReceiveMsg(*server, in, h) == 0 && h.GetId() == 41 && in.remaining() == 4u);
    DMQ_ASSERT_TRUE(server->Send(w, DmqHeader(42, 2)) == 0);
    DMQ_ASSERT_TRUE(ReceiveMsg(*client, in, h) == 0 && h.GetId() == 42);

    std::vector<char> big(dmq::MAX_MESSAGE_SIZE, 'p');
    ByteWriter wb;
    wb.write(big.data(), big.size());
    DMQ_ASSERT_TRUE(!wb.fail());
    DMQ_ASSERT_TRUE(client->Send(wb, DmqHeader(43, 3)) == 0);
    DMQ_ASSERT_TRUE(ReceiveMsg(*server, in, h) == 0 && h.GetId() == 43 && in.remaining() == big.size());

    // A client that writes and closes at once: its message is still
    // delivered (it was thrown away with the pipe instance), and the server
    // then listens again for the next client
    DMQ_ASSERT_TRUE(client->Send(w, DmqHeader(44, 4)) == 0);
    client->Close();
    DMQ_ASSERT_TRUE(ReceiveMsg(*server, in, h) == 0 && h.GetId() == 44 && in.remaining() == 4u);
    DMQ_ASSERT_TRUE(server->Receive(in, h) == ITransport::RECEIVE_NO_DATA);   // resets the instance
    auto client2 = std::make_unique<Win32PipeTransport>();
    DMQ_ASSERT_TRUE(client2->Create(Win32PipeTransport::Type::PUB, NAME) == 0);
    DMQ_ASSERT_TRUE(client2->Send(w, DmqHeader(45, 5)) == 0);
    DMQ_ASSERT_TRUE(ReceiveMsg(*server, in, h) == 0 && h.GetId() == 45);

    // The server goes: the client's Receive() fails, but waits out its
    // timeout each time instead of returning at once (a polling loop spun)
    server->Close();
    client2->SetRecvTimeout(30ms);
    t0 = Clock::now();
    for (int i = 0; i < 3; ++i)
        DMQ_ASSERT_TRUE(client2->Receive(in, h) == -1);
    DMQ_ASSERT_TRUE(Clock::now() - t0 >= 80ms);
    client2->Close();

    // Close() ends a Receive() waiting for a client
    auto lone = std::make_unique<Win32PipeTransport>();
    DMQ_ASSERT_TRUE(lone->Create(Win32PipeTransport::Type::SUB, NAME) == 0);
    CheckCloseWakesReceive(*lone);
}
#endif

#if defined(__linux__)
void TestUds()
{
    const char* A = "/tmp/dmq-unit-test-41-a.sock";
    const char* B = "/tmp/dmq-unit-test-41-b.sock";
    auto a = std::make_unique<LinuxUdsTransport>();
    auto b = std::make_unique<LinuxUdsTransport>();
    DMQ_ASSERT_TRUE(a->Create(LinuxUdsTransport::Type::SUB, A, B) == 0);
    DMQ_ASSERT_TRUE(b->Create(LinuxUdsTransport::Type::PUB, B, A) == 0);
    ByteReader in;
    DmqHeader h;

    // Default 100 ms wait; 0 checks once
    auto t0 = Clock::now();
    DMQ_ASSERT_TRUE(a->Receive(in, h) == ITransport::RECEIVE_NO_DATA);
    DMQ_ASSERT_TRUE(Clock::now() - t0 >= 80ms);
    a->SetRecvTimeout(0ms);
    t0 = Clock::now();
    DMQ_ASSERT_TRUE(a->Receive(in, h) == ITransport::RECEIVE_NO_DATA);
    DMQ_ASSERT_TRUE(Clock::now() - t0 < 60ms);

    // Both ways, and a message as large as DMQ_MAX_MESSAGE_SIZE (the buffer
    // was 65536 bytes, short of a 65535-byte payload plus its header)
    a->SetRecvTimeout(100ms);
    ByteWriter w;
    w.write("uds", 3);
    DMQ_ASSERT_TRUE(b->Send(w, DmqHeader(51, 1)) == 0);
    DMQ_ASSERT_TRUE(ReceiveMsg(*a, in, h) == 0 && h.GetId() == 51);
    DMQ_ASSERT_TRUE(a->Send(w, DmqHeader(52, 2)) == 0);
    DMQ_ASSERT_TRUE(ReceiveMsg(*b, in, h) == 0 && h.GetId() == 52);

    std::vector<char> big(dmq::MAX_MESSAGE_SIZE, 'd');
    ByteWriter wb;
    wb.write(big.data(), big.size());
    DMQ_ASSERT_TRUE(b->Send(wb, DmqHeader(53, 3)) == 0);
    DMQ_ASSERT_TRUE(ReceiveMsg(*a, in, h) == 0 && h.GetId() == 53 && in.remaining() == big.size());

    // An empty path is refused
    LinuxUdsTransport empty;
    DMQ_ASSERT_TRUE(empty.Create(LinuxUdsTransport::Type::SUB, "", nullptr) == -1);

    CheckCloseWakesReceive(*a);
    b->Close();
}
#endif

} // namespace

void DesktopIpcTests()
{
    dmq::util::NetworkContext net;   // WSAStartup() on Windows
    DMQ_ASSERT_TRUE(net.Ok());
    TestUdp();
    TestMulticast();
#if defined(_WIN32) || defined(_WIN64)
    TestPipe();
#else
    TestUds();
#endif
    std::cout << "DesktopIpcTests() complete!" << std::endl;
}

#else

void DesktopIpcTests() {}

#endif
