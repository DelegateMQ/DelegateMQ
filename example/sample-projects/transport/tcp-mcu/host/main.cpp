/// @file main.cpp
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief PC side of the tcp-mcu sample: drives the board's ArmLwipTcpTransport
/// over a real network with the desktop TCP transport (Win32TcpTransport on
/// Windows, LinuxTcpTransport on Linux), which uses the same wire format.
///
/// Usage: tcp_mcu_host <board-ip> [--pc-ip <a.b.c.d>] [--no-connect-back]
///
/// Tests, in order:
///   1. Echo of every payload size class up to the board's maximum (1526 B),
///      each frame ACKed by the board's transport and echoed by the firmware.
///   2. A burst of 64 frames sent back to back (TCP coalesces them on the
///      wire), all echoed in order and intact, plus round-trip timing.
///   3. An oversized frame (more than DMQ_TCP_BUFFER_SIZE): the board drops
///      that connection and keeps serving.
///   4. Multi-client SERVER: DMQ_TCP_MAX_CLIENTS (4) clients, the fifth
///      refused, replies broadcast to all, ACKs only to the sender, slots freed
///      on disconnect.
///   5. Ten connect / echo / close cycles.
///   6. CLIENT mode on the board: it connects back to this PC (port 9302).
///   7. LinkNode on both ends: 50 RELIABLE DataBus values each way and 20
///      ServiceLink requests over TCP.
///   8. Link supervision: heartbeats on both ends, then this end's connection
///      is dropped: OnLinkStateChanged reports it down, SetReconnect()
///      reconnects on its own, and requests flow again.
///
/// Exits 0 and prints "TCP-MCU HOST: ALL TESTS PASSED" when every test passes.

#include "delegate-mq/DelegateMQ.h"
#include "delegate-mq/extras/databus/DataBus.h"
#include "delegate-mq/extras/databus/LinkNode.h"
#include "delegate-mq/extras/databus/ServiceLink.h"
#include "delegate-mq/extras/util/NetworkConnect.h"
#include "TcpMcuProtocol.h"

#ifdef _WIN32
    #include <winsock2.h>
    #include <ws2tcpip.h>
#else
    #include <arpa/inet.h>
    #include <netinet/in.h>
    #include <sys/socket.h>
    #include <unistd.h>
#endif

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
using namespace tcp_mcu;
using dmq::transport::DmqHeader;
using dmq::transport::ITransport;
using dmq::databus::DataBus;
using dmq::databus::Reliability;

#ifdef _WIN32
using HostTcp = dmq::transport::Win32TcpTransport;
#else
using HostTcp = dmq::transport::LinuxTcpTransport;
#endif

namespace {

constexpr size_t BOARD_MAX_PAYLOAD = dmq::TCP_BUFFER_SIZE - DmqHeader::HEADER_SIZE;  // 1526

const char* g_boardIp = nullptr;
int g_failures = 0;

void Report(bool ok, const char* name, const char* detail = "")
{
    std::printf("[%s] %s%s%s\n", ok ? "PASS" : "FAIL", name, detail[0] ? ": " : "", detail);
    std::fflush(stdout);
    if (!ok) {
        ++g_failures;
    }
}

std::vector<char> Pattern(size_t n, uint32_t seed)
{
    std::vector<char> v(n);
    for (size_t i = 0; i < n; ++i) {
        v[i] = static_cast<char>((i * 31u + seed * 7u + 0x5Au) & 0xFFu);
    }
    return v;
}

bool SendFrame(HostTcp& t, uint16_t id, uint16_t seq, const char* data, size_t len)
{
    dmq::ByteWriter w;
    if (len > 0) {
        w.write(data, len);
    }
    return t.Send(w, DmqHeader(id, seq)) == 0;
}

/// Result of waiting for one frame
struct Frame {
    int rc = ITransport::RECEIVE_NO_DATA;  ///< 0 = got it, RECEIVE_NO_DATA = timed out, < 0 = connection lost
    DmqHeader hdr;
    std::vector<char> data;
};

/// Wait for the next non-ACK frame, counting ACKs (and their seq) on the way.
Frame NextFrame(HostTcp& t, std::chrono::milliseconds timeout, std::vector<uint16_t>* acks = nullptr)
{
    Frame f;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        dmq::ByteReader in;
        DmqHeader h;
        const int rc = t.Receive(in, h);
        if (rc == ITransport::RECEIVE_NO_DATA) {
            continue;
        }
        if (rc < 0) {
            f.rc = rc;
            return f;
        }
        if (h.GetId() == dmq::ACK_REMOTE_ID) {
            if (acks) {
                acks->push_back(h.GetSeqNum());
            }
            continue;
        }
        f.rc = 0;
        f.hdr = h;
        f.data.assign(in.data(), in.data() + in.size());
        return f;
    }
    return f;
}

/// Drain ACKs (and anything else) for a short while.
void Drain(HostTcp& t, std::chrono::milliseconds dur, std::vector<uint16_t>* acks = nullptr)
{
    const auto deadline = std::chrono::steady_clock::now() + dur;
    while (std::chrono::steady_clock::now() < deadline) {
        dmq::ByteReader in;
        DmqHeader h;
        const int rc = t.Receive(in, h);
        if (rc == 0 && h.GetId() == dmq::ACK_REMOTE_ID && acks) {
            acks->push_back(h.GetSeqNum());
        }
        if (rc < 0) {
            return;
        }
    }
}

bool Connect(HostTcp& t, uint16_t port)
{
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (t.Create(HostTcp::Type::CLIENT, g_boardIp, port) == 0) {
            // Keep the desktop transports' default receive timeout (2 s): their
            // Receive() polls for 1 ms, so this only bounds a frame that stalls
            // part way, and a Wi-Fi peer can pause a stream for 100+ ms.
            return true;
        }
        std::this_thread::sleep_for(200ms);
    }
    return false;
}

bool Echo(HostTcp& t, uint16_t seq, const std::vector<char>& payload, std::chrono::milliseconds timeout = 3000ms)
{
    std::vector<uint16_t> acks;
    if (!SendFrame(t, ID_ECHO, seq, payload.data(), payload.size())) {
        return false;
    }
    Frame f = NextFrame(t, timeout, &acks);
    if (f.rc != 0 || f.hdr.GetId() != ID_ECHO_REPLY || f.hdr.GetSeqNum() != seq || f.data != payload) {
        return false;
    }
    // The ACK is written before the echo is sent, so it is already here
    return acks.size() == 1 && acks[0] == seq;
}

int QueryClientCount(HostTcp& t)
{
    if (!SendFrame(t, ID_STATUS, 1, nullptr, 0)) {
        return -1;
    }
    for (;;) {
        Frame f = NextFrame(t, 2000ms);
        if (f.rc != 0) {
            return -1;
        }
        if (f.hdr.GetId() == ID_STATUS_REPLY && f.data.size() == 1) {
            return static_cast<unsigned char>(f.data[0]);
        }
    }
}

// ---------------------------------------------------------------------------
// 1. Echo of each payload size class
// ---------------------------------------------------------------------------
void TestEchoSizes()
{
    HostTcp t;
    if (!Connect(t, RAW_PORT)) {
        Report(false, "1 echo sizes", "connect failed");
        return;
    }
    const size_t sizes[] = { 0, 1, 2, 9, 10, 11, 100, 255, 256, 512, 1000, 1024, 1460, 1461, BOARD_MAX_PAYLOAD };
    uint16_t seq = 100;
    bool ok = true;
    char detail[128] = "";
    for (size_t n : sizes) {
        if (!Echo(t, seq, Pattern(n, seq))) {
            std::snprintf(detail, sizeof(detail), "size %zu failed", n);
            ok = false;
            break;
        }
        ++seq;
    }
    if (ok) {
        std::snprintf(detail, sizeof(detail), "%zu sizes, 0..%zu B, each ACKed once", sizeof(sizes) / sizeof(sizes[0]), BOARD_MAX_PAYLOAD);
    }
    Report(ok, "1 echo sizes", detail);
    t.Close();
}

// ---------------------------------------------------------------------------
// 2. Burst + round-trip time
// ---------------------------------------------------------------------------
void TestBurstAndTiming()
{
    HostTcp t;
    if (!Connect(t, RAW_PORT)) {
        Report(false, "2 burst", "connect failed");
        return;
    }

    constexpr int BURST = 64;
    std::vector<std::vector<char>> sent;
    bool sendOk = true;
    for (int i = 0; i < BURST; ++i) {
        sent.push_back(Pattern(200 + (i * 37) % 1300, 1000 + i));
        sendOk = sendOk && SendFrame(t, ID_ECHO, static_cast<uint16_t>(1000 + i), sent.back().data(), sent.back().size());
    }
    std::vector<uint16_t> acks;
    int got = 0;
    bool inOrder = true;
    while (got < BURST) {
        Frame f = NextFrame(t, 5000ms, &acks);
        if (f.rc != 0) {
            break;
        }
        if (f.hdr.GetId() != ID_ECHO_REPLY || f.hdr.GetSeqNum() != 1000 + got || f.data != sent[got]) {
            inOrder = false;
            break;
        }
        ++got;
    }
    Drain(t, 300ms, &acks);
    char detail[160];
    std::snprintf(detail, sizeof(detail), "%d/%d echoed in order, %zu ACKs", got, BURST, acks.size());
    Report(sendOk && inOrder && got == BURST && acks.size() == BURST, "2 burst of 64 frames", detail);

    // Round trip: 100 sequential 1000-byte echoes
    constexpr int N = 100;
    std::vector<double> ms;
    bool rttOk = true;
    for (int i = 0; i < N && rttOk; ++i) {
        const auto t0 = std::chrono::steady_clock::now();
        rttOk = Echo(t, static_cast<uint16_t>(2000 + i), Pattern(1000, i));
        ms.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    }
    double sum = 0, mx = 0;
    for (double v : ms) {
        sum += v;
        mx = (v > mx) ? v : mx;
    }
    std::snprintf(detail, sizeof(detail), "%d x 1000 B round trips, avg %.1f ms, max %.1f ms, ~%.0f kB/s each way",
                  static_cast<int>(ms.size()), sum / ms.size(), mx, 1000.0 / (sum / ms.size()));
    Report(rttOk, "2 round-trip timing", detail);
    t.Close();
}

// ---------------------------------------------------------------------------
// 3. Oversized frame drops only that connection
// ---------------------------------------------------------------------------
void TestOversize()
{
    HostTcp t;
    if (!Connect(t, RAW_PORT)) {
        Report(false, "3 oversize", "connect failed");
        return;
    }
    // Payload larger than the board's receive buffer (DMQ_TCP_BUFFER_SIZE)
    std::vector<char> big = Pattern(dmq::TCP_BUFFER_SIZE + 200, 3);
    const bool sent = SendFrame(t, ID_ECHO, 3, big.data(), big.size());
    Frame f = NextFrame(t, 3000ms);
    const bool dropped = (f.rc < 0);
    t.Close();

    HostTcp t2;
    const bool stillServing = Connect(t2, RAW_PORT) && Echo(t2, 4, Pattern(50, 4));
    t2.Close();

    char detail[128];
    std::snprintf(detail, sizeof(detail), "%zu B frame: connection dropped=%s, server still echoes=%s",
                  big.size(), dropped ? "yes" : "NO", stillServing ? "yes" : "NO");
    Report(sent && dropped && stillServing, "3 oversized frame", detail);
}

// ---------------------------------------------------------------------------
// 4. Multi-client SERVER
// ---------------------------------------------------------------------------
void TestMultiClient()
{
    constexpr size_t N = dmq::TCP_MAX_CLIENTS;
    std::unique_ptr<HostTcp> c[N];
    bool connected = true;
    for (size_t i = 0; i < N; ++i) {
        c[i] = std::make_unique<HostTcp>();
        connected = connected && Connect(*c[i], RAW_PORT);
    }
    // The board accepts inside its Receive() loop: wait until all are counted
    int count = -1;
    for (int i = 0; i < 20 && count != static_cast<int>(N); ++i) {
        count = QueryClientCount(*c[0]);
        if (count != static_cast<int>(N)) {
            std::this_thread::sleep_for(100ms);
        }
    }
    for (size_t i = 1; i < N; ++i) {
        Drain(*c[i], 100ms);  // STATUS replies are broadcast too
    }

    // One more: accepted by lwIP, then closed by the transport (slot table full)
    HostTcp extra;
    const bool extraTcpConnected = Connect(extra, RAW_PORT);
    Frame ef = NextFrame(extra, 3000ms);
    const bool extraRefused = extraTcpConnected && ef.rc < 0;
    extra.Close();

    // Echo from client 2: reply broadcast to all, ACK only to client 2
    std::vector<char> p = Pattern(300, 42);
    bool broadcastOk = SendFrame(*c[2], ID_ECHO, 4242, p.data(), p.size());
    bool ackOnlyToSender = true;
    for (size_t i = 0; i < N; ++i) {
        std::vector<uint16_t> acks;
        Frame f = NextFrame(*c[i], 3000ms, &acks);
        broadcastOk = broadcastOk && f.rc == 0 && f.hdr.GetId() == ID_ECHO_REPLY && f.hdr.GetSeqNum() == 4242 && f.data == p;
        Drain(*c[i], 100ms, &acks);
        size_t acks4242 = 0;
        for (uint16_t s : acks) {
            acks4242 += (s == 4242) ? 1u : 0u;
        }
        ackOnlyToSender = ackOnlyToSender && (acks4242 == ((i == 2) ? 1u : 0u));
    }

    // Close all but client 0: the board frees the slots
    for (size_t i = 1; i < N; ++i) {
        c[i]->Close();
    }
    int after = -1;
    for (int i = 0; i < 30 && after != 1; ++i) {
        after = QueryClientCount(*c[0]);
        if (after != 1) {
            std::this_thread::sleep_for(100ms);
        }
    }
    c[0]->Close();

    char detail[200];
    std::snprintf(detail, sizeof(detail),
                  "%zu connected (board count %d), 5th refused=%s, broadcast=%s, ACK only to sender=%s, count after closes=%d",
                  N, count, extraRefused ? "yes" : "NO", broadcastOk ? "ok" : "FAIL",
                  ackOnlyToSender ? "yes" : "NO", after);
    Report(connected && count == static_cast<int>(N) && extraRefused && broadcastOk && ackOnlyToSender && after == 1,
           "4 multi-client server", detail);
}

// ---------------------------------------------------------------------------
// 5. Reconnect cycles
// ---------------------------------------------------------------------------
void TestReconnect()
{
    int ok = 0;
    for (int i = 0; i < 10; ++i) {
        HostTcp t;
        if (Connect(t, RAW_PORT) && Echo(t, static_cast<uint16_t>(500 + i), Pattern(64, i))) {
            ++ok;
        }
        t.Close();
    }
    char detail[64];
    std::snprintf(detail, sizeof(detail), "%d/10 connect-echo-close cycles", ok);
    Report(ok == 10, "5 reconnect", detail);
}

// ---------------------------------------------------------------------------
// 6. The board as a CLIENT, connecting back to this PC
// ---------------------------------------------------------------------------
std::string LocalAddressToward(const char* remoteIp)
{
    std::string result;
#ifdef _WIN32
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return result;
#else
    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s < 0) return result;
#endif
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(9);
    inet_pton(AF_INET, remoteIp, &to.sin_addr);
    if (connect(s, reinterpret_cast<sockaddr*>(&to), sizeof(to)) == 0) {
        sockaddr_in local{};
        socklen_t len = sizeof(local);
        if (getsockname(s, reinterpret_cast<sockaddr*>(&local), &len) == 0) {
            char buf[INET_ADDRSTRLEN] = {};
            inet_ntop(AF_INET, &local.sin_addr, buf, sizeof(buf));
            result = buf;
        }
    }
#ifdef _WIN32
    closesocket(s);
#else
    close(s);
#endif
    return result;
}

void TestConnectBack(const std::string& pcIp)
{
    HostTcp server;
    if (server.Create(HostTcp::Type::SERVER, nullptr, PC_PORT) != 0) {
        Report(false, "6 board as CLIENT", "PC server bind failed");
        return;
    }

    HostTcp ctl;
    if (!Connect(ctl, RAW_PORT)) {
        Report(false, "6 board as CLIENT", "control connect failed");
        return;
    }
    const bool cmdSent = SendFrame(ctl, ID_CONNECT_BACK, 6, pcIp.c_str(), pcIp.size());

    // The PC server accepts inside Receive(); the board's first frame is HELLO
    Frame hello = NextFrame(server, 10000ms);
    const bool helloOk = hello.rc == 0 && hello.hdr.GetId() == ID_HELLO;

    // PC (SERVER) -> board (CLIENT) echo: exercises the CLIENT receive path
    int echoed = 0;
    for (int i = 0; helloOk && i < 20; ++i) {
        std::vector<char> p = Pattern(100 + i * 60, 600 + i);
        std::vector<uint16_t> acks;
        if (!SendFrame(server, ID_ECHO, static_cast<uint16_t>(600 + i), p.data(), p.size())) break;
        Frame f = NextFrame(server, 3000ms, &acks);
        if (f.rc == 0 && f.hdr.GetId() == ID_ECHO_REPLY && f.hdr.GetSeqNum() == 600 + i && f.data == p) {
            ++echoed;
        }
    }
    (void)SendFrame(server, ID_BYE, 7, nullptr, 0);
    Drain(server, 300ms);
    server.Close();
    ctl.Close();

    char detail[160];
    std::snprintf(detail, sizeof(detail), "board connected to %s:%u, HELLO=%s, %d/20 echoes over the board's CLIENT link",
                  pcIp.c_str(), static_cast<unsigned>(PC_PORT), helloOk ? "yes" : "NO", echoed);
    Report(cmdSent && helloOk && echoed == 20, "6 board as CLIENT", detail);
}

// ---------------------------------------------------------------------------
// 7. LinkNode on both ends: DataBus topics + ServiceLink
// ---------------------------------------------------------------------------
void TestLinkNode()
{
    using Link = dmq::databus::LinkNode<HostTcp>;
    DataBus::ResetForTesting();

    // Before the link that uses it: locals are destroyed in reverse order,
    // so the link (and its topics and service) goes first
    dmq::serialization::Serializer<void(int)> serInt;
    auto link = std::make_unique<Link>("Pc");

    if (!Connect(link->GetTransport(), LINK_PORT)) {
        Report(false, "7 LinkNode", "connect failed");
        return;
    }

    std::mutex mtx;
    std::vector<int> received;
    std::atomic<int> deliveryFailed{ 0 };

    link->Send<int>(PC_VALUE, RID_PC_VALUE, serInt, Reliability::RELIABLE);
    link->Receive<int>(MCU_VALUE, RID_MCU_VALUE, serInt);
    auto subConn = DataBus::Subscribe<int>(MCU_VALUE, [&](const int& v) {
        std::lock_guard<std::mutex> lock(mtx);
        received.push_back(v);
    });
    auto failConn = link->OnDeliveryFailed.Connect(dmq::MakeDelegate(
        std::function<void(const dmq::xstring&, dmq::DelegateRemoteId, uint16_t)>(
            [&](const dmq::xstring&, dmq::DelegateRemoteId, uint16_t) { deliveryFailed.fetch_add(1); })));

    link->Services().AddService<int, int>(SERVICE_ID, serInt, serInt);

    // Test 8's supervision: heartbeats (the board sends them too), and
    // reconnect by calling Create() again while the link is down
    std::atomic<int> ups{ 0 };
    std::atomic<int> downs{ 0 };
    auto stateConn = link->OnLinkStateChanged.Connect(dmq::MakeDelegate(
        std::function<void(const dmq::xstring&, bool)>([&](const dmq::xstring&, bool up) {
            (up ? ups : downs).fetch_add(1);
        })));
    link->SetHeartbeat(500ms, 2000ms);
    Link* linkPtr = link.get();
    link->SetReconnect(dmq::MakeDelegate(std::function<int()>([linkPtr] {
        return linkPtr->GetTransport().Create(HostTcp::Type::CLIENT, g_boardIp, LINK_PORT);
    })), 500ms);

    if (!link->Start("Board", Link::RecvMode::INTERNAL_THREAD)) {
        Report(false, "7 LinkNode", "Start() failed");
        return;
    }

    constexpr int N = 50;
    for (int i = 1; i <= N; ++i) {
        DataBus::Publish<int>(PC_VALUE, i);
        std::this_thread::sleep_for(10ms);
    }
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (std::chrono::steady_clock::now() < deadline) {
        {
            std::lock_guard<std::mutex> lock(mtx);
            if (received.size() >= N) break;
        }
        std::this_thread::sleep_for(20ms);
    }
    bool topicsOk;
    size_t got;
    {
        std::lock_guard<std::mutex> lock(mtx);
        got = received.size();
        topicsOk = (got == N);
        for (size_t i = 0; topicsOk && i < got; ++i) {
            topicsOk = (received[i] == static_cast<int>(i) + 1 + 1000);
        }
    }

    int rpcOk = 0;
    double rpcMs = 0;
    for (int i = 0; i < 20; ++i) {
        const auto t0 = std::chrono::steady_clock::now();
        auto rep = link->Services().Request<int, int>(SERVICE_ID, i * 3, std::chrono::milliseconds(3000));
        rpcMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (rep && *rep.value == i * 3 * 5 + 2) {
            ++rpcOk;
        }
    }

    const int failuresBefore8 = deliveryFailed.load();

    // 8. Drop the connection under the running LinkNode
    auto waitFor = [](auto pred, std::chrono::milliseconds timeout) {
        const auto end = std::chrono::steady_clock::now() + timeout;
        while (!pred() && std::chrono::steady_clock::now() < end) std::this_thread::sleep_for(20ms);
        return pred();
    };
    const bool upBefore = waitFor([&] { return link->IsLinkUp(); }, 3000ms);
    const int upsBefore = ups.load();
    link->GetTransport().Close();
    const auto t0 = std::chrono::steady_clock::now();
    const bool wentDown = waitFor([&] { return !link->IsLinkUp(); }, 3000ms);
    const bool cameBack = waitFor([&] { return link->IsLinkUp(); }, 15000ms);
    const double backMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    int rpcAfter = 0;
    for (int i = 0; i < 5; ++i) {
        auto rep = link->Services().Request<int, int>(SERVICE_ID, 100 + i, std::chrono::milliseconds(3000));
        if (rep && *rep.value == (100 + i) * 5 + 2) ++rpcAfter;
    }

    link->Stop();
    DataBus::ResetForTesting();

    char detail[200];
    std::snprintf(detail, sizeof(detail),
                  "%zu/%d RELIABLE values round-tripped in order, %d/20 service replies (avg %.1f ms), delivery failures %d",
                  got, N, rpcOk, rpcMs / 20.0, failuresBefore8);
    Report(topicsOk && rpcOk == 20 && failuresBefore8 == 0, "7 LinkNode + ServiceLink", detail);

    std::snprintf(detail, sizeof(detail),
                  "link up=%s, down after drop=%s, reconnected=%s in %.0f ms, %d/5 requests after, %d down / %d up events",
                  upBefore ? "yes" : "NO", wentDown ? "yes" : "NO", cameBack ? "yes" : "NO", backMs,
                  rpcAfter, downs.load(), ups.load());
    Report(upBefore && wentDown && cameBack && rpcAfter == 5 && ups.load() == upsBefore + 1,
           "8 link supervision (heartbeat + reconnect)", detail);
}

std::atomic<bool> g_timerExit{ false };

} // namespace

int main(int argc, char* argv[])
{
    if (argc < 2) {
        std::printf("Usage: %s <board-ip> [--pc-ip <a.b.c.d>] [--no-connect-back]\n", argv[0]);
        return 2;
    }
    g_boardIp = argv[1];
    std::string pcIp;
    bool connectBack = true;
    for (int i = 2; i < argc; ++i) {
        if (std::strcmp(argv[i], "--pc-ip") == 0 && i + 1 < argc) {
            pcIp = argv[++i];
        } else if (std::strcmp(argv[i], "--no-connect-back") == 0) {
            connectBack = false;
        }
    }

    dmq::util::NetworkContext networkContext;  // Winsock on Windows; nothing elsewhere

    // LinkNode's retry and receive timers need ProcessTimers()
    std::thread timerThread([] {
        while (!g_timerExit.load()) {
            dmq::util::Timer::ProcessTimers();
            std::this_thread::sleep_for(1ms);
        }
    });

    if (pcIp.empty()) {
        pcIp = LocalAddressToward(g_boardIp);
    }
    std::printf("TCP-MCU HOST: board %s, this PC %s\n", g_boardIp, pcIp.c_str());

    TestEchoSizes();
    TestBurstAndTiming();
    TestOversize();
    TestMultiClient();
    TestReconnect();
    if (connectBack) {
        TestConnectBack(pcIp);
    } else {
        std::printf("[SKIP] 6 board as CLIENT (--no-connect-back)\n");
    }
    TestLinkNode();

    g_timerExit.store(true);
    timerThread.join();

    if (g_failures == 0) {
        std::printf("TCP-MCU HOST: ALL TESTS PASSED\n");
        return 0;
    }
    std::printf("TCP-MCU HOST: %d TEST(S) FAILED\n", g_failures);
    return 1;
}
