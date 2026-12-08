/// @file host/main.cpp
/// @brief Windows / Linux host driver for the NUCLEO-H755ZI-Q
///        Windows <-> Cortex-M7 <-> Cortex-M4 DelegateMQ comms stress test.
///
/// @details
/// Exercises the full 3-node DelegateMQ DataBus path at maximum sustainable speed:
///
///   Host (Win32/Linux UDP) <==> Cortex-M7 (lwIP UDP + SRAM4 SHM) <==> Cortex-M4 (SRAM4 SHM + FreeRTOS)
///
/// Self-regulating backpressure:
///   - Adaptive AIMD sliding window of in-flight messages (`[1 .. maxWindow]`).
///   - Publisher threads run at full speed (no sleeps) whenever `inFlight < window`,
///     and block on a condition variable when the window is full.
///   - Additive increase ramps the window up while pongs return cleanly.
///   - Board-reported backpressure (`FLAG_M7_BACKPRESSURE` / `FLAG_M4_BACKPRESSURE`)
///     gently trims the window to ride at the board's sustainable ceiling.
///   - Any UDP timeout reclaims the lost credit and halves the window (multiplicative
///     decrease) so transient LAN/Wi-Fi/lwIP drops self-heal without stalling.
///   - Every packet carries a 64-byte deterministic pattern + FNV-1a checksum that M4
///     verifies, XOR-transforms (`^ 0xA5`), and re-checksums; the host verifies every
///     returned byte and checks that both M7 and M4 stamped the packet.

#include "delegate-mq/DelegateMQ.h"
#include "delegate-mq/extras/util/NetworkConnect.h"
#include "StressProtocol.h"

#include <atomic>
#include <chrono>
#include <csignal>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
    #include <winsock2.h>
    #include <ws2tcpip.h>
#else
    #include <arpa/inet.h>
    #include <sys/socket.h>
    #include <unistd.h>
#endif

using namespace dmq;
using namespace dmq::os;
using namespace dmq::transport;
using namespace dmq::databus;
using namespace dmq::serialization::serializer;
using namespace h755stress;

namespace {

std::atomic<bool> g_sigInt{ false };

void OnSignal(int)
{
    g_sigInt.store(true);
}

uint64_t NowUs()
{
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

/// Detect the local IPv4 address the OS routes toward `boardIp` (no packet sent).
bool DetectLocalIp(const std::string& boardIp, uint8_t outIp[4], std::string& outStr)
{
#if defined(_WIN32)
    SOCKET s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return false;
#else
    int s = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return false;
#endif
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(BOARD_UDP_PORT);
    if (inet_pton(AF_INET, boardIp.c_str(), &dst.sin_addr) != 1) {
#if defined(_WIN32)
        closesocket(s);
#else
        close(s);
#endif
        return false;
    }

    bool ok = false;
    if (::connect(s, reinterpret_cast<sockaddr*>(&dst), sizeof(dst)) == 0) {
        sockaddr_in local{};
#if defined(_WIN32)
        int len = sizeof(local);
#else
        socklen_t len = sizeof(local);
#endif
        if (::getsockname(s, reinterpret_cast<sockaddr*>(&local), &len) == 0) {
            uint32_t addr = local.sin_addr.s_addr; // network byte order
            std::memcpy(outIp, &addr, 4);
            char buf[INET_ADDRSTRLEN] = {};
            if (inet_ntop(AF_INET, &local.sin_addr, buf, sizeof(buf))) {
                outStr = buf;
                ok = true;
            }
        }
    }
#if defined(_WIN32)
    closesocket(s);
#else
    close(s);
#endif
    return ok;
}

bool ParseIpv4(const std::string& ipStr, uint8_t outIp[4])
{
    in_addr addr{};
    if (inet_pton(AF_INET, ipStr.c_str(), &addr) != 1)
        return false;
    std::memcpy(outIp, &addr.s_addr, 4);
    return true;
}

struct Config
{
    std::string boardIp      = "192.168.0.69";
    std::string localIp      = ""; // auto-detected if empty
    uint16_t    boardPort    = BOARD_UDP_PORT;
    uint16_t    hostPort     = HOST_UDP_PORT;
    int         durationSec  = 30;
    int         pubThreads   = 2;
    int         initWindow   = 8;
    int         maxWindow    = 24;
    int         pktTimeoutMs = 250;
    bool        autoWindow   = true;
};

void PrintUsage(const char* prog)
{
    std::cout
        << "Usage: " << prog << " [options]\n"
        << "  --board <ip>        Board IPv4 address (default: 192.168.0.69)\n"
        << "  --local-ip <ip>     Host IPv4 address (default: auto-detect)\n"
        << "  --board-port <port> Board UDP SUB port (default: " << BOARD_UDP_PORT << ")\n"
        << "  --host-port <port>  Host UDP SUB port  (default: " << HOST_UDP_PORT << ")\n"
        << "  --duration <sec>    Test duration in seconds, 0 = until Ctrl-C (default: 30)\n"
        << "  --threads <n>       Host publisher threads (default: 2)\n"
        << "  --window <n>        Initial in-flight window (default: 8)\n"
        << "  --max-window <n>    Max AIMD window (default: 24)\n"
        << "  --timeout-ms <ms>   Per-packet timeout before reclaiming credit (default: 250)\n"
        << "  --fixed-window      Disable AIMD auto-regulation (keep window fixed)\n"
        << "  --help              Show this help\n";
}

bool ParseArgs(int argc, char** argv, Config& cfg)
{
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto need = [&](const char* opt) -> const char* {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for " << opt << "\n";
                return nullptr;
            }
            return argv[++i];
        };
        if (a == "--board") {
            const char* v = need("--board"); if (!v) return false; cfg.boardIp = v;
        } else if (a == "--local-ip") {
            const char* v = need("--local-ip"); if (!v) return false; cfg.localIp = v;
        } else if (a == "--board-port") {
            const char* v = need("--board-port"); if (!v) return false; cfg.boardPort = static_cast<uint16_t>(std::atoi(v));
        } else if (a == "--host-port") {
            const char* v = need("--host-port"); if (!v) return false; cfg.hostPort = static_cast<uint16_t>(std::atoi(v));
        } else if (a == "--duration") {
            const char* v = need("--duration"); if (!v) return false; cfg.durationSec = std::atoi(v);
        } else if (a == "--threads") {
            const char* v = need("--threads"); if (!v) return false; cfg.pubThreads = std::max(1, std::atoi(v));
        } else if (a == "--window") {
            const char* v = need("--window"); if (!v) return false; cfg.initWindow = std::max(1, std::atoi(v));
        } else if (a == "--max-window") {
            const char* v = need("--max-window"); if (!v) return false; cfg.maxWindow = std::max(1, std::atoi(v));
        } else if (a == "--timeout-ms") {
            const char* v = need("--timeout-ms"); if (!v) return false; cfg.pktTimeoutMs = std::max(20, std::atoi(v));
        } else if (a == "--fixed-window") {
            cfg.autoWindow = false;
        } else if (a == "--help" || a == "-h") {
            PrintUsage(argv[0]);
            std::exit(0);
        } else {
            std::cerr << "Unknown option: " << a << "\n";
            return false;
        }
    }
    if (cfg.maxWindow < cfg.initWindow)
        cfg.maxWindow = cfg.initWindow;
    return true;
}

/// Adaptive AIMD flow-control window shared across publisher threads,
/// the pong receiver, and the timeout reaper.
class FlowController
{
public:
    FlowController(int initWindow, int maxWindow, bool autoWindow, int timeoutMs)
        : m_window(initWindow)
        , m_maxWindow(maxWindow)
        , m_autoWindow(autoWindow)
        , m_timeoutUs(static_cast<uint64_t>(timeoutMs) * 1000ULL)
        , m_minWindowSeen(initWindow)
        , m_maxWindowSeen(initWindow)
    {
    }

    /// Block until an in-flight slot is available (or `running` becomes false).
    /// Registers `seq` in the in-flight map and returns true, or false if stopping.
    bool Acquire(uint32_t seq, uint64_t nowUs, const std::atomic<bool>& running)
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        while (static_cast<int>(m_inFlight.size()) >= m_window && running.load()) {
            m_backpressureWaits++;
            m_cv.wait_for(lock, std::chrono::milliseconds(10));
        }
        if (!running.load())
            return false;
        m_inFlight[seq] = nowUs;
        return true;
    }

    /// Complete an in-flight packet when its Pong returns.
    /// Returns false if `seq` was already timed out or duplicated.
    bool Complete(uint32_t seq, bool boardBackpressure, uint64_t nowUs)
    {
        bool found = false;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto it = m_inFlight.find(seq);
            if (it != m_inFlight.end()) {
                m_inFlight.erase(it);
                found = true;
            }

            if (m_autoWindow && found) {
                if (boardBackpressure) {
                    // Gently trim window at most once per 100 ms so we hover right
                    // below the board's SHM/queue saturation point.
                    if (nowUs - m_lastAdjustUs >= 100000ULL) {
                        if (m_window > 1) {
                            m_window--;
                            m_minWindowSeen = std::min(m_minWindowSeen, m_window);
                        }
                        m_cleanSinceGrow = 0;
                        m_lastAdjustUs = nowUs;
                    }
                } else {
                    m_cleanSinceGrow++;
                    // Additive increase: grow by +1 after 2*window clean round-trips
                    // (rate-limited to once per 150 ms).
                    if (m_cleanSinceGrow >= m_window * 2 && (nowUs - m_lastAdjustUs >= 150000ULL)) {
                        if (m_window < m_maxWindow) {
                            m_window++;
                            m_maxWindowSeen = std::max(m_maxWindowSeen, m_window);
                        }
                        m_cleanSinceGrow = 0;
                        m_lastAdjustUs = nowUs;
                    }
                }
            }
        }
        m_cv.notify_all();
        return found;
    }

    /// Reclaim any in-flight packets older than `m_timeoutUs` (UDP loss recovery).
    /// Halves the window on loss (multiplicative decrease).
    uint32_t ReapTimeouts(uint64_t nowUs)
    {
        uint32_t expired = 0;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            for (auto it = m_inFlight.begin(); it != m_inFlight.end(); ) {
                if (nowUs >= it->second && (nowUs - it->second) >= m_timeoutUs) {
                    it = m_inFlight.erase(it);
                    expired++;
                } else {
                    ++it;
                }
            }
            if (expired > 0) {
                m_timeouts += expired;
                if (m_autoWindow) {
                    m_window = std::max(1, m_window / 2);
                    m_minWindowSeen = std::min(m_minWindowSeen, m_window);
                    m_cleanSinceGrow = 0;
                    m_lastAdjustUs = nowUs;
                }
            }
        }
        if (expired > 0)
            m_cv.notify_all();
        return expired;
    }

    void WakeAll() { m_cv.notify_all(); }

    size_t InFlightCount()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_inFlight.size();
    }

    int CurrentWindow()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_window;
    }

    uint64_t BackpressureWaits()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_backpressureWaits;
    }

    uint64_t Timeouts()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_timeouts;
    }

    std::pair<int, int> WindowMinMax()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return { m_minWindowSeen, m_maxWindowSeen };
    }

private:
    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::unordered_map<uint32_t, uint64_t> m_inFlight;
    int      m_window;
    int      m_maxWindow;
    bool     m_autoWindow;
    uint64_t m_timeoutUs;
    int      m_cleanSinceGrow = 0;
    uint64_t m_lastAdjustUs   = 0;
    uint64_t m_backpressureWaits = 0;
    uint64_t m_timeouts       = 0;
    int      m_minWindowSeen;
    int      m_maxWindowSeen;
};

} // namespace

int main(int argc, char** argv)
{
    std::signal(SIGINT, OnSignal);
    dmq::Init();

    Config cfg;
    if (!ParseArgs(argc, argv, cfg)) {
        PrintUsage(argv[0]);
        return 1;
    }

    dmq::util::NetworkContext netCtx;

    uint8_t localIpBytes[4] = {};
    if (cfg.localIp.empty()) {
        if (!DetectLocalIp(cfg.boardIp, localIpBytes, cfg.localIp)) {
            std::cerr << "ERROR: could not auto-detect local IP for route to "
                      << cfg.boardIp << ". Pass --local-ip <ip>.\n";
            return 1;
        }
    } else if (!ParseIpv4(cfg.localIp, localIpBytes)) {
        std::cerr << "ERROR: invalid --local-ip: " << cfg.localIp << "\n";
        return 1;
    }

    const uint32_t sessionId = static_cast<uint32_t>(NowUs() & 0xFFFFFFFFULL) ^ 0x5A3C96A5u;

    std::cout << "======================================================================\n";
    std::cout << "   DelegateMQ NUCLEO-H755ZI-Q Comms Stress Test (Host <> M7 <> M4)\n";
    std::cout << "======================================================================\n";
    std::cout << "Board:      " << cfg.boardIp << ":" << cfg.boardPort << " (Ethernet UDP)\n";
    std::cout << "Host:       " << cfg.localIp << ":" << cfg.hostPort << "\n";
    std::cout << "Session:    0x" << std::hex << sessionId << std::dec << "\n";
    std::cout << "Duration:   " << (cfg.durationSec > 0 ? std::to_string(cfg.durationSec) + "s" : "continuous (Ctrl-C to stop)") << "\n";
    std::cout << "Publishers: " << cfg.pubThreads << " threads | Window: " << cfg.initWindow
              << (cfg.autoWindow ? (" (AIMD 1.." + std::to_string(cfg.maxWindow) + ")") : " (fixed)")
              << " | Pkt timeout: " << cfg.pktTimeoutMs << " ms\n";
    std::cout << "----------------------------------------------------------------------\n";

    // Transports: PUB -> board:5050, SUB <- local:5051.
    // Disable auto-ACKs on SUB (we verify end-to-end Pong + AIMD window).
    UdpTransport udpPub;
    UdpTransport udpSub;
    if (udpPub.Create(UdpTransport::Type::PUB, cfg.boardIp.c_str(), cfg.boardPort) != 0) {
        std::cerr << "ERROR: failed to open UDP PUB to " << cfg.boardIp << ":" << cfg.boardPort << "\n";
        return 1;
    }
    if (udpSub.Create(UdpTransport::Type::SUB, "0.0.0.0", cfg.hostPort) != 0) {
        std::cerr << "ERROR: failed to bind UDP SUB on port " << cfg.hostPort << "\n";
        return 1;
    }
    udpSub.SetSendTransport(nullptr);
    udpSub.SetRecvTimeout(std::chrono::milliseconds(50));

    // DelegateMQ DataBus wiring
    DataBus::ResetForTesting();
    Serializer<void(StressControl)>    serCtrl;
    Serializer<void(StressControlAck)> serCtrlAck;
    Serializer<void(StressPacket)>     serPacket;

    // Dedicated send thread with FullPolicy::TIMEOUT serializes concurrent
    // publisher threads onto the UDP PUB socket with automatic queue backpressure.
    Thread udpSendThread("HostUdpTx", 64, FullPolicy::TIMEOUT);
    udpSendThread.CreateThread();

    auto pubParticipant = std::make_shared<Participant>(udpPub);
    pubParticipant->AddRemoteTopic(TOPIC_CONTROL, RID_CONTROL);
    pubParticipant->AddRemoteTopic(TOPIC_PING,    RID_PING);
    pubParticipant->SetSendThread(&udpSendThread);
    DataBus::AddParticipant(pubParticipant);
    DataBus::RegisterSerializer<StressControl>(TOPIC_CONTROL, serCtrl);
    DataBus::RegisterSerializer<StressPacket>(TOPIC_PING,     serPacket);

    auto subParticipant = std::make_shared<Participant>(udpSub);
    // Short duplicate history window so rapid restarts don't drop seq 1..N.
    subParticipant->SetSeqHistoryExpiry(std::chrono::milliseconds(200));
    DataBus::AddIncomingTopic<StressControlAck>(TOPIC_CONTROL_ACK, RID_CONTROL_ACK, *subParticipant, serCtrlAck);
    DataBus::AddIncomingTopic<StressPacket>(TOPIC_PONG,            RID_PONG,        *subParticipant, serPacket);

    std::atomic<uint64_t> busErrors{ 0 };
    auto errConn = DataBus::SubscribeError([&](const dmq::xstring&, DelegateError) {
        busErrors++;
    });

    // Handshake state
    std::mutex ackMutex;
    std::condition_variable ackCv;
    bool gotStartAck = false;
    bool gotStopAck  = false;
    StressControlAck finalAck{};

    auto ctrlAckConn = DataBus::Subscribe<StressControlAck>(TOPIC_CONTROL_ACK, [&](const StressControlAck& ack) {
        if (ack.sessionId != sessionId)
            return;
        std::lock_guard<std::mutex> lock(ackMutex);
        if (ack.command == CMD_START) {
            gotStartAck = true;
        } else if (ack.command == CMD_STOP) {
            finalAck = ack;
            gotStopAck = true;
        }
        ackCv.notify_all();
    });

    // Live counters
    FlowController flow(cfg.initWindow, cfg.maxWindow, cfg.autoWindow, cfg.pktTimeoutMs);

    std::atomic<uint64_t> sentCount{ 0 };
    std::atomic<uint64_t> recvCount{ 0 };
    std::atomic<uint64_t> lateOrDupCount{ 0 };
    std::atomic<uint64_t> crcErrCount{ 0 };
    std::atomic<uint64_t> m7BpEvents{ 0 };
    std::atomic<uint64_t> m4BpEvents{ 0 };

    // Latest board stats piggybacked on Pongs
    std::atomic<uint32_t> lastM7Rx{ 0 }, lastM7ShmFull{ 0 }, lastM7UdpRetry{ 0 };
    std::atomic<uint32_t> lastM4Rx{ 0 }, lastM4ShmFull{ 0 }, lastM4CrcErr{ 0 };

    // RTT statistics (microseconds)
    std::mutex rttMutex;
    uint64_t rttSumUs = 0, rttSamples = 0;
    uint64_t rttMinUs = UINT64_MAX, rttMaxUs = 0;
    // Per-interval RTT
    uint64_t ivRttSumUs = 0, ivRttSamples = 0;
    uint64_t ivRttMinUs = UINT64_MAX, ivRttMaxUs = 0;

    auto pongConn = DataBus::Subscribe<StressPacket>(TOPIC_PONG, [&](const StressPacket& pkt) {
        if (pkt.sessionId != sessionId)
            return;
        const uint64_t nowUs = NowUs();
        const bool m7Bp = (pkt.flags & FLAG_M7_BACKPRESSURE) != 0;
        const bool m4Bp = (pkt.flags & FLAG_M4_BACKPRESSURE) != 0;
        if (m7Bp) m7BpEvents++;
        if (m4Bp) m4BpEvents++;

        lastM7Rx.store(pkt.m7RxCount, std::memory_order_relaxed);
        lastM7ShmFull.store(pkt.m7ShmFull, std::memory_order_relaxed);
        lastM7UdpRetry.store(pkt.m7UdpRetry, std::memory_order_relaxed);
        lastM4Rx.store(pkt.m4RxCount, std::memory_order_relaxed);
        lastM4ShmFull.store(pkt.m4ShmFull, std::memory_order_relaxed);
        lastM4CrcErr.store(pkt.m4CrcErr, std::memory_order_relaxed);

        if (!pkt.VerifyPong()) {
            crcErrCount++;
        }

        const bool inWindow = flow.Complete(pkt.seq, m7Bp || m4Bp, nowUs);
        if (inWindow) {
            recvCount++;
            if (nowUs >= pkt.hostSendUs) {
                const uint64_t rtt = nowUs - pkt.hostSendUs;
                std::lock_guard<std::mutex> lock(rttMutex);
                rttSumUs += rtt;
                rttSamples++;
                if (rtt < rttMinUs) rttMinUs = rtt;
                if (rtt > rttMaxUs) rttMaxUs = rtt;
                ivRttSumUs += rtt;
                ivRttSamples++;
                if (rtt < ivRttMinUs) ivRttMinUs = rtt;
                if (rtt > ivRttMaxUs) ivRttMaxUs = rtt;
            }
        } else {
            lateOrDupCount++;
        }
    });

    // Start UDP receive thread
    std::atomic<bool> rxRunning{ true };
    std::thread rxThread([&]() {
        while (rxRunning.load()) {
            subParticipant->ProcessIncoming();
        }
    });

    // 1. Handshake with M7 -> M4 -> M7 -> Host
    std::cout << "Handshaking with H755 (Host -> M7 -> M4 -> M7 -> Host)..." << std::flush;
    StressControl startCtrl;
    startCtrl.sessionId = sessionId;
    std::memcpy(startCtrl.hostIp, localIpBytes, 4);
    startCtrl.hostPort  = cfg.hostPort;
    startCtrl.command   = CMD_START;

    for (int attempt = 0; attempt < 40 && !g_sigInt.load(); ++attempt) {
        DataBus::Publish<StressControl>(TOPIC_CONTROL, startCtrl);
        std::unique_lock<std::mutex> lock(ackMutex);
        if (ackCv.wait_for(lock, std::chrono::milliseconds(250), [&] { return gotStartAck; }))
            break;
    }

    if (!gotStartAck) {
        std::cout << " FAILED!\n";
        std::cerr << "ERROR: no START_ACK from H755 within 10s. Check board IP ("
                  << cfg.boardIp << "), firewall for UDP " << cfg.hostPort
                  << ", and board console.\n";
        rxRunning = false;
        subParticipant->SetStopping(true);   // the close below ends Receive(): not a fault
        udpSub.Close();
        if (rxThread.joinable()) rxThread.join();
        udpSendThread.ExitThread();
        return 1;
    }
    std::cout << " OK! (both M7 and M4 ready)\n\n";

    // 2. Launch publisher threads and timeout reaper
    std::atomic<bool>     pubRunning{ true };
    std::atomic<uint32_t> nextSeq{ 1 };

    std::thread reaperThread([&]() {
        while (pubRunning.load() || flow.InFlightCount() > 0) {
            flow.ReapTimeouts(NowUs());
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
            if (!pubRunning.load() && flow.InFlightCount() == 0)
                break;
        }
    });

    std::vector<std::thread> pubThreads;
    pubThreads.reserve(cfg.pubThreads);
    for (int t = 0; t < cfg.pubThreads; ++t) {
        pubThreads.emplace_back([&, t]() {
            const uint16_t cid = static_cast<uint16_t>(t);
            while (pubRunning.load() && !g_sigInt.load()) {
                const uint32_t seq = nextSeq.fetch_add(1, std::memory_order_relaxed);
                const uint64_t nowUs = NowUs();
                if (!flow.Acquire(seq, nowUs, pubRunning))
                    break;
                StressPacket pkt;
                pkt.FillPing(sessionId, seq, cid, NowUs());
                sentCount++;
                DataBus::Publish<StressPacket>(TOPIC_PING, pkt);
            }
        });
    }

    // 3. Periodic progress output (every 1 second, matching stress_test_*.cpp)
    const auto testStart = std::chrono::steady_clock::now();
    uint64_t prevRecv = 0;
    int zeroRateStreak = 0;
    int maxZeroRateStreak = 0;
    bool stalledAbort = false;
    constexpr int MAX_STALL_SECONDS = 5;

    while (!g_sigInt.load()) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now() - testStart).count();

        const uint64_t sent = sentCount.load();
        const uint64_t recv = recvCount.load();
        const uint64_t ivRecv = recv - prevRecv;
        prevRecv = recv;

        if (ivRecv == 0) {
            zeroRateStreak++;
            if (zeroRateStreak > maxZeroRateStreak)
                maxZeroRateStreak = zeroRateStreak;
        } else {
            zeroRateStreak = 0;
        }

        uint64_t avgRtt = 0, minRtt = 0, maxRtt = 0;
        {
            std::lock_guard<std::mutex> lock(rttMutex);
            if (ivRttSamples > 0) {
                avgRtt = ivRttSumUs / ivRttSamples;
                minRtt = ivRttMinUs;
                maxRtt = ivRttMaxUs;
            }
            ivRttSumUs = 0;
            ivRttSamples = 0;
            ivRttMinUs = UINT64_MAX;
            ivRttMaxUs = 0;
        }

        const double kbPerSec = (static_cast<double>(ivRecv) * 2.0 * 122.0) / 1024.0; // ping+pong wire bytes

        std::cout << "[" << std::setw(3) << elapsed << "s] "
                  << "Sent:" << std::setw(7) << sent << " | "
                  << "Recv:" << std::setw(7) << recv << " | "
                  << "Rate:" << std::setw(5) << ivRecv << " rt/s ("
                  << std::fixed << std::setprecision(1) << std::setw(5) << kbPerSec << " KB/s) | "
                  << "Win:" << std::setw(2) << flow.CurrentWindow() << " | "
                  << "RTT(us):" << std::setw(5) << avgRtt << "/" << minRtt << "/" << maxRtt << " | "
                  << "BP(H/M7/M4):" << flow.BackpressureWaits() << "/"
                  << lastM7ShmFull.load() << "/" << lastM4ShmFull.load() << " | "
                  << "Drop:" << flow.Timeouts() << " | "
                  << "Err:" << (crcErrCount.load() + lastM4CrcErr.load())
                  << "\n" << std::flush;

        if (zeroRateStreak >= MAX_STALL_SECONDS) {
            std::cerr << "\n[ERROR] Link stalled: 0 rt/s for " << zeroRateStreak
                      << " consecutive seconds (board unresponsive/halted). Aborting run.\n";
            stalledAbort = true;
            break;
        }

        if (cfg.durationSec > 0 && elapsed >= cfg.durationSec)
            break;
    }

    // 4. Clean shutdown & drain
    const double totalSec = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - testStart).count();

    std::cout << "\nStopping publishers and draining in-flight packets...\n";
    pubRunning = false;
    flow.WakeAll();
    for (auto& t : pubThreads) {
        if (t.joinable()) t.join();
    }

    // Wait up to 1.5s for in-flight replies to drain
    const auto drainDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
    while (flow.InFlightCount() > 0 && std::chrono::steady_clock::now() < drainDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (reaperThread.joinable())
        reaperThread.join();

    // Fetch final exact board counters via CMD_STOP
    StressControl stopCtrl = startCtrl;
    stopCtrl.command = CMD_STOP;
    for (int attempt = 0; attempt < 12; ++attempt) {
        DataBus::Publish<StressControl>(TOPIC_CONTROL, stopCtrl);
        std::unique_lock<std::mutex> lock(ackMutex);
        if (ackCv.wait_for(lock, std::chrono::milliseconds(200), [&] { return gotStopAck; }))
            break;
    }

    rxRunning = false;
    subParticipant->SetStopping(true);   // the close below ends Receive(): not a fault
    udpSub.Close();
    if (rxThread.joinable()) rxThread.join();
    udpSendThread.ExitThread();

    // 5. Final Integrity Report
    const uint64_t totalSent = sentCount.load();
    const uint64_t totalRecv = recvCount.load();
    const uint64_t totalDrop = flow.Timeouts();
    const uint64_t totalLate = lateOrDupCount.load();
    const uint64_t totalCrc  = crcErrCount.load();
    const uint64_t totalBus  = busErrors.load();
    const auto [winMin, winMax] = flow.WindowMinMax();
    const double avgRate = (totalSec > 0.0) ? (static_cast<double>(totalRecv) / totalSec) : 0.0;
    const double lossPct = (totalSent > 0) ? (100.0 * static_cast<double>(totalSent - totalRecv) / static_cast<double>(totalSent)) : 100.0;
    const uint64_t overallAvgRtt = (rttSamples > 0) ? (rttSumUs / rttSamples) : 0;

    std::cout << "======================================================================\n";
    std::cout << "Final H755 Comms Stress Test Report (Windows <> M7 <> M4)\n";
    std::cout << "----------------------------------------------------------------------\n";
    std::cout << "Elapsed:             " << std::fixed << std::setprecision(2) << totalSec << " s\n";
    std::cout << "Round-trips Sent:    " << totalSent << "\n";
    std::cout << "Round-trips Recv:    " << totalRecv << " (" << std::setprecision(1) << avgRate << " rt/s, "
              << (avgRate * 2.0) << " one-way msg/s)\n";
    std::cout << "Timeouts / Loss:     " << totalDrop << " (" << std::setprecision(3) << lossPct << "%) | Late/Dup: " << totalLate << "\n";
    std::cout << "RTT (us) min/avg/max:" << (rttSamples ? rttMinUs : 0) << " / " << overallAvgRtt << " / " << rttMaxUs << "\n";
    std::cout << "Window min/cur/max:  " << winMin << " / " << flow.CurrentWindow() << " / " << winMax << "\n";
    std::cout << "Host BP Waits:       " << flow.BackpressureWaits() << "\n";
    std::cout << "Host Integrity Errs: " << totalCrc << " | DataBus Errs: " << totalBus << "\n";
    if (gotStopAck) {
        std::cout << "----------------------------------------------------------------------\n";
        std::cout << "Cortex-M7 (Gateway): Rx=" << finalAck.m7RxCount
                  << " Tx=" << finalAck.m7TxCount
                  << " ShmFullBP=" << finalAck.m7ShmFull
                  << " UdpRetryBP=" << finalAck.m7UdpRetry
                  << " QDrop=" << finalAck.m7QueueDrop
                  << " CrcErr=" << finalAck.m7CrcErr << "\n";
        std::cout << "Cortex-M4 (Worker):  Rx=" << finalAck.m4RxCount
                  << " Tx=" << finalAck.m4TxCount
                  << " ShmFullBP=" << finalAck.m4ShmFull
                  << " QDrop=" << finalAck.m4QueueDrop
                  << " CrcErr=" << finalAck.m4CrcErr
                  << " MinFreeStack=" << (finalAck.m4FreeStack * 4) << " B\n";
    } else {
        std::cout << "Board Final Stats:   (STOP_ACK not received; last Pong M7 Rx="
                  << lastM7Rx.load() << " M4 Rx=" << lastM4Rx.load() << ")\n";
    }
    std::cout << "----------------------------------------------------------------------\n";

    std::vector<std::string> failReasons;
    if (totalRecv == 0)
        failReasons.push_back("no replies received");
    if (stalledAbort || maxZeroRateStreak >= 3)
        failReasons.push_back("link stalled (" + std::to_string(maxZeroRateStreak) + "s at 0 rt/s)");
    if (!gotStopAck)
        failReasons.push_back("STOP_ACK not received (board unresponsive or halted)");
    if (totalCrc != 0)
        failReasons.push_back("host integrity/CRC errors: " + std::to_string(totalCrc));
    if (totalBus != 0)
        failReasons.push_back("DataBus errors: " + std::to_string(totalBus));
    if (gotStopAck) {
        if (finalAck.m7CrcErr != 0)
            failReasons.push_back("M7 CRC errors: " + std::to_string(finalAck.m7CrcErr));
        if (finalAck.m4CrcErr != 0)
            failReasons.push_back("M4 CRC errors: " + std::to_string(finalAck.m4CrcErr));
        if (finalAck.m7QueueDrop != 0)
            failReasons.push_back("M7 queue drops: " + std::to_string(finalAck.m7QueueDrop));
        if (finalAck.m4QueueDrop != 0)
            failReasons.push_back("M4 queue drops: " + std::to_string(finalAck.m4QueueDrop));
    } else if (lastM4CrcErr.load() != 0) {
        failReasons.push_back("M4 CRC errors: " + std::to_string(lastM4CrcErr.load()));
    }
    if (lossPct >= 1.0) {
        std::ostringstream oss;
        oss << "packet loss " << std::fixed << std::setprecision(2) << lossPct << "% >= 1.00%";
        failReasons.push_back(oss.str());
    }

    const bool pass = failReasons.empty();

    if (pass) {
        std::cout << "[SUCCESS] H755 WINDOWS <> M7 <> M4 STRESS TEST PASSED.\n";
    } else {
        std::cout << "[FAILURE] H755 STRESS TEST FAILED:\n";
        for (const auto& r : failReasons)
            std::cout << "  - " << r << "\n";
    }
    std::cout << "======================================================================\n";

    return pass ? 0 : 1;
}
