/// @file host/main.cpp
/// @brief Windows / Linux host driver for the STM32F4 Discovery (STM32F407VG)
///        Host <-> USART6 (FramedStreamTransport) + FreeRTOS Multi-Thread
///        + 1 kHz HW Timer ISR + Static-Pool Zero-Heap stress test.
///
/// Self-regulating backpressure:
///   - Adaptive AIMD sliding window (`[1 .. maxWindow]`) shared across publisher
///     threads, pong receiver, and timeout reaper.
///   - Additive increase ramps the window up while pongs return cleanly.
///   - Board-reported backpressure (`FLAG_F4_BACKPRESSURE`) trims the window.
///   - Any timeout reclaims the lost credit and halves the window.
///   - Verifies STOP_ACK, 0 CRC / DataBus / queue / UART / ISR-order / ISR-context
///     errors, 0 post-init heap allocations, and ~1 kHz TIM6 ISR delivery.

#include "delegate-mq/DelegateMQ.h"
#include "StressProtocol.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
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

using namespace dmq;
using namespace dmq::os;
using namespace dmq::transport;
using namespace dmq::databus;
using namespace dmq::serialization::serializer;
using namespace stm32f4stress;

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

struct Config
{
#if defined(_WIN32)
    std::string port     = "COM3";
#else
    std::string port     = "/dev/ttyUSB0";
#endif
    int      baud         = DEFAULT_BAUD;
    int      durationSec  = 30;    // 0 = run until Ctrl-C
    int      pubThreads   = 2;
    int      initWindow   = 4;
    int      maxWindow    = 8;
    bool     autoWindow   = true;
    int      pktTimeoutMs = 1500;
    double   maxLossPct   = 0.5;
};

void PrintUsage(const char* prog)
{
    std::cout
        << "Usage: " << prog << " [options]\n"
        << "  --port <name>       Serial port (default COM3 / /dev/ttyUSB0)\n"
        << "  --baud <rate>       Baud rate (default " << DEFAULT_BAUD << ")\n"
        << "  --duration <sec>    Duration in seconds; 0 = run until Ctrl-C (default 30)\n"
        << "  --publishers <n>    Publisher threads (default 2)\n"
        << "  --window <n>        Initial in-flight window (default 4)\n"
        << "  --max-window <n>    Maximum AIMD window (default 8)\n"
        << "  --fixed-window      Disable AIMD auto-tuning\n"
        << "  --timeout-ms <ms>   Per-packet timeout before credit reclaim (default 1500)\n"
        << "  --max-loss-pct <p>  Max acceptable packet loss % (default 0.5)\n";
}

bool ParseArgs(int argc, char* argv[], Config& cfg)
{
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto need = [&](const char* name) -> const char* {
            if (i + 1 >= argc) {
                std::cerr << "ERROR: " << name << " requires a value\n";
                return nullptr;
            }
            return argv[++i];
        };
        if (a == "--port") {
            const char* v = need("--port"); if (!v) return false;
            cfg.port = v;
        } else if (a == "--baud") {
            const char* v = need("--baud"); if (!v) return false;
            cfg.baud = std::atoi(v);
        } else if (a == "--duration") {
            const char* v = need("--duration"); if (!v) return false;
            cfg.durationSec = std::atoi(v);
        } else if (a == "--publishers") {
            const char* v = need("--publishers"); if (!v) return false;
            cfg.pubThreads = std::max(1, std::atoi(v));
        } else if (a == "--window") {
            const char* v = need("--window"); if (!v) return false;
            cfg.initWindow = std::max(1, std::atoi(v));
        } else if (a == "--max-window") {
            const char* v = need("--max-window"); if (!v) return false;
            cfg.maxWindow = std::max(1, std::atoi(v));
        } else if (a == "--fixed-window") {
            cfg.autoWindow = false;
        } else if (a == "--timeout-ms") {
            const char* v = need("--timeout-ms"); if (!v) return false;
            cfg.pktTimeoutMs = std::max(200, std::atoi(v));
        } else if (a == "--max-loss-pct") {
            const char* v = need("--max-loss-pct"); if (!v) return false;
            cfg.maxLossPct = std::atof(v);
        } else if (a == "-h" || a == "--help") {
            PrintUsage(argv[0]);
            std::exit(0);
        } else {
            std::cerr << "Unknown argument: " << a << "\n";
            PrintUsage(argv[0]);
            return false;
        }
    }
    if (cfg.initWindow > cfg.maxWindow)
        cfg.maxWindow = cfg.initWindow;
    return true;
}

class FlowController
{
public:
    FlowController(int initWindow, int maxWindow, bool autoWindow, int pktTimeoutMs)
        : m_window(initWindow)
        , m_maxWindow(maxWindow)
        , m_autoWindow(autoWindow)
        , m_timeoutUs(static_cast<uint64_t>(pktTimeoutMs) * 1000ULL)
        , m_minWindowSeen(initWindow)
        , m_maxWindowSeen(initWindow)
    {}

    bool Acquire(uint32_t seq, uint64_t nowUs, const std::atomic<bool>& stop)
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        while (!stop.load() && static_cast<int>(m_inFlight.size()) >= m_window) {
            m_backpressureWaits++;
            m_cv.wait_for(lock, std::chrono::milliseconds(5));
        }
        if (stop.load())
            return false;
        m_inFlight[seq] = nowUs;
        return true;
    }

    bool OnReply(uint32_t seq, uint64_t nowUs, bool boardBackpressure, uint64_t& rttUsOut)
    {
        bool found = false;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto it = m_inFlight.find(seq);
            if (it != m_inFlight.end()) {
                rttUsOut = (nowUs >= it->second) ? (nowUs - it->second) : 0;
                m_inFlight.erase(it);
                found = true;
            }
            if (m_autoWindow && found) {
                if (boardBackpressure) {
                    if (nowUs - m_lastAdjustUs >= 200000ULL) {
                        if (m_window > 1) {
                            m_window--;
                            m_minWindowSeen = std::min(m_minWindowSeen, m_window);
                        }
                        m_cleanSinceGrow = 0;
                        m_lastAdjustUs = nowUs;
                    }
                } else {
                    m_cleanSinceGrow++;
                    if (m_cleanSinceGrow >= m_window * 2 && (nowUs - m_lastAdjustUs >= 300000ULL)) {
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
    int      m_cleanSinceGrow    = 0;
    uint64_t m_lastAdjustUs      = 0;
    uint64_t m_backpressureWaits = 0;
    uint64_t m_timeouts          = 0;
    int      m_minWindowSeen;
    int      m_maxWindowSeen;
};

} // namespace

int main(int argc, char* argv[])
{
    Config cfg;
    if (!ParseArgs(argc, argv, cfg))
        return 2;

    std::signal(SIGINT, OnSignal);
    dmq::Init();

    const uint32_t sessionId = static_cast<uint32_t>(NowUs() & 0xFFFFFFFFULL) ^ 0xF407D15Cu;

    std::cout << "======================================================================\n";
    std::cout << "  DelegateMQ STM32F4 Discovery Stress Test (USART6 + ISR + StaticPool)\n";
    std::cout << "======================================================================\n";
    std::cout << "Port:       " << cfg.port << " @ " << cfg.baud << " 8N1 (FramedStreamTransport)\n";
    std::cout << "Session:    0x" << std::hex << std::setw(8) << std::setfill('0') << sessionId
              << std::dec << std::setfill(' ') << "\n";
    std::cout << "Duration:   " << (cfg.durationSec > 0 ? std::to_string(cfg.durationSec) + "s" : "continuous") << "\n";
    std::cout << "Publishers: " << cfg.pubThreads << " threads | Window: " << cfg.initWindow
              << (cfg.autoWindow ? " (AIMD 1.." + std::to_string(cfg.maxWindow) + ")" : " (fixed)")
              << " | Pkt timeout: " << cfg.pktTimeoutMs << " ms\n";
    std::cout << "----------------------------------------------------------------------\n";

    // Serial transport (disable auto-ACKs: end-to-end Pong + AIMD window verifies every frame)
    SerialTransport serial;
    if (serial.Create(cfg.port.c_str(), cfg.baud) != 0) {
        std::cerr << "ERROR: Failed to open serial port " << cfg.port << " @ " << cfg.baud << "\n";
        return 1;
    }
    serial.SetSendTransport(nullptr);
    serial.SetRecvTimeout(std::chrono::milliseconds(20));
    serial.SetFrameTimeout(std::chrono::milliseconds(1000));

    std::atomic<uint64_t> hostStreamErrs{ 0 };
    serial.SetRecvErrorHandler(MakeDelegate(std::function<void(StreamError)>([&](StreamError) {
        hostStreamErrs++;
    })));

    // Dedicated serial send thread with TIMEOUT backpressure
    Thread serialSendThread("HostSerialTx", 64, FullPolicy::TIMEOUT, std::chrono::milliseconds(1000));
    serialSendThread.CreateThread();

    Serializer<void(StressControl)>    serCtrl;
    Serializer<void(StressControlAck)> serCtrlAck;
    Serializer<void(StressPacket)>     serPacket;

    DataBus::ResetForTesting();

    auto participant = std::make_shared<Participant>(serial);
    participant->SetSendThread(&serialSendThread);
    participant->SetSeqHistoryExpiry(std::chrono::milliseconds(200));
    participant->AddRemoteTopic(TOPIC_CONTROL, RID_CONTROL);
    participant->AddRemoteTopic(TOPIC_PING,    RID_PING);
    DataBus::AddParticipant(participant);
    DataBus::RegisterSerializer<StressControl>(TOPIC_CONTROL, serCtrl);
    DataBus::RegisterSerializer<StressPacket>(TOPIC_PING,     serPacket);

    DataBus::AddIncomingTopic<StressControlAck>(TOPIC_CONTROL_ACK, RID_CONTROL_ACK, *participant, serCtrlAck);
    DataBus::AddIncomingTopic<StressPacket>(TOPIC_PONG,            RID_PONG,        *participant, serPacket);

    std::atomic<uint64_t> busErrors{ 0 };
    auto errConn = DataBus::SubscribeError([&](const dmq::xstring& topic, DelegateError err) {
        busErrors++;
        std::cerr << "[DataBus ERROR] topic=" << topic.c_str() << " code=" << static_cast<int>(err) << "\n";
    });

    // Handshake state
    std::mutex ackMutex;
    std::condition_variable ackCv;
    bool gotStartAck = false;
    bool gotStopAck  = false;
    StressControlAck startAck{};
    StressControlAck finalAck{};

    auto ctrlAckConn = DataBus::Subscribe<StressControlAck>(TOPIC_CONTROL_ACK, [&](const StressControlAck& ack) {
        if (ack.sessionId != sessionId)
            return;
        std::lock_guard<std::mutex> lock(ackMutex);
        if (ack.command == CMD_START) {
            startAck = ack;
            gotStartAck = true;
        } else if (ack.command == CMD_STOP) {
            finalAck = ack;
            gotStopAck = true;
        }
        ackCv.notify_all();
    });

    FlowController flow(cfg.initWindow, cfg.maxWindow, cfg.autoWindow, cfg.pktTimeoutMs);

    std::atomic<uint64_t> sentCount{ 0 };
    std::atomic<uint64_t> recvCount{ 0 };
    std::atomic<uint64_t> lateOrDupCount{ 0 };
    std::atomic<uint64_t> crcErrCount{ 0 };
    std::atomic<uint64_t> f4BpEvents{ 0 };
    std::atomic<uint32_t> lastIsrCount{ 0 };
    std::atomic<uint32_t> lastPostInitAllocs{ 0 };

    std::mutex rttMutex;
    uint64_t rttSumUs = 0, rttSamples = 0;
    uint64_t rttMinUs = UINT64_MAX, rttMaxUs = 0;
    uint64_t ivRttSumUs = 0, ivRttSamples = 0;
    uint64_t ivRttMinUs = UINT64_MAX, ivRttMaxUs = 0;

    auto pongConn = DataBus::Subscribe<StressPacket>(TOPIC_PONG, [&](const StressPacket& pkt) {
        if (pkt.sessionId != sessionId)
            return;
        const uint64_t nowUs = NowUs();
        const bool bp = (pkt.flags & FLAG_F4_BACKPRESSURE) != 0;
        if (bp) f4BpEvents++;

        if (!pkt.VerifyPong()) {
            crcErrCount++;
            uint64_t dummy = 0;
            flow.OnReply(pkt.seq, nowUs, true, dummy);
            return;
        }

        lastIsrCount.store(pkt.isrCount, std::memory_order_relaxed);
        lastPostInitAllocs.store(pkt.postInitAllocs, std::memory_order_relaxed);

        uint64_t rttUs = 0;
        if (flow.OnReply(pkt.seq, nowUs, bp, rttUs)) {
            recvCount++;
            std::lock_guard<std::mutex> lock(rttMutex);
            rttSumUs += rttUs;
            rttSamples++;
            rttMinUs = std::min(rttMinUs, rttUs);
            rttMaxUs = std::max(rttMaxUs, rttUs);
            ivRttSumUs += rttUs;
            ivRttSamples++;
            ivRttMinUs = std::min(ivRttMinUs, rttUs);
            ivRttMaxUs = std::max(ivRttMaxUs, rttUs);
        } else {
            lateOrDupCount++;
        }
    });

    // Dedicated serial RX thread
    std::atomic<bool> rxStop{ false };
    std::thread rxThread([&]() {
        while (!rxStop.load())
            participant->ProcessIncoming();
    });

    // Step 1: START handshake (retry up to 10s so board finishes boot)
    std::cout << "Handshaking with STM32F4 Discovery on " << cfg.port << " (START)... " << std::flush;
    bool started = false;
    for (int attempt = 1; attempt <= 20 && !g_sigInt.load(); ++attempt) {
        StressControl startCmd;
        startCmd.sessionId = sessionId;
        startCmd.command   = CMD_START;
        startCmd.seq       = static_cast<uint32_t>(attempt);
        DataBus::Publish<StressControl>(TOPIC_CONTROL, startCmd);

        std::unique_lock<std::mutex> lock(ackMutex);
        if (ackCv.wait_for(lock, std::chrono::milliseconds(500), [&]() { return gotStartAck; })) {
            started = true;
            break;
        }
    }

    if (!started) {
        std::cout << "FAILED\n";
        std::cerr << "ERROR: No START_ACK from STM32F4 Discovery on " << cfg.port
                  << " after 10s (check wiring/flashing).\n";
        rxStop.store(true);
        rxThread.join();
        serialSendThread.ExitThread();
        participant->SetStopping(true);   // the close below ends Receive(): not a fault
        serial.Close();
        return 1;
    }
    std::cout << "OK\n";

    // Ignore any startup framing noise before handshake completed
    const uint64_t hostStreamErrBase = hostStreamErrs.load();

    // Step 2: Launch publisher threads + timeout reaper
    std::atomic<bool> pubStop{ false };
    std::atomic<uint32_t> nextSeq{ 1 };

    std::vector<std::thread> pubThreads;
    pubThreads.reserve(static_cast<size_t>(cfg.pubThreads));
    for (int t = 0; t < cfg.pubThreads; ++t) {
        pubThreads.emplace_back([&]() {
            while (!pubStop.load() && !g_sigInt.load()) {
                const uint32_t seq = nextSeq.fetch_add(1u, std::memory_order_relaxed);
                const uint64_t nowUs = NowUs();
                if (!flow.Acquire(seq, nowUs, pubStop))
                    break;
                StressPacket ping;
                ping.FillPing(sessionId, seq, nowUs);
                sentCount++;
                DataBus::Publish<StressPacket>(TOPIC_PING, ping);
            }
        });
    }

    std::thread reaperThread([&]() {
        while (!pubStop.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            flow.ReapTimeouts(NowUs());
        }
    });

    // Step 3: 1-second progress telemetry + stall detection
    const auto startTime = std::chrono::steady_clock::now();
    auto lastTick = startTime;
    uint64_t prevRecv = 0;
    int zeroSecStreak = 0;
    bool stalled = false;

    while (!g_sigInt.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        const auto now = std::chrono::steady_clock::now();
        const double elapsed = std::chrono::duration<double>(now - startTime).count();
        const double dt      = std::chrono::duration<double>(now - lastTick).count();

        if (dt >= 1.0) {
            const uint64_t r  = recvCount.load();
            const uint64_t s  = sentCount.load();
            const uint64_t dr = r - prevRecv;
            const double rate = static_cast<double>(dr) / dt;
            prevRecv = r;
            lastTick = now;

            double avgMs = 0.0, maxMs = 0.0;
            {
                std::lock_guard<std::mutex> lock(rttMutex);
                if (ivRttSamples > 0) {
                    avgMs = (static_cast<double>(ivRttSumUs) / static_cast<double>(ivRttSamples)) / 1000.0;
                    maxMs = static_cast<double>(ivRttMaxUs) / 1000.0;
                }
                ivRttSumUs = 0; ivRttSamples = 0;
                ivRttMinUs = UINT64_MAX; ivRttMaxUs = 0;
            }

            std::cout << "[" << std::setw(5) << std::fixed << std::setprecision(1) << elapsed << "s] "
                      << std::setw(6) << std::setprecision(0) << rate << " rt/s | "
                      << "tx=" << s << " rx=" << r
                      << " win=" << flow.CurrentWindow()
                      << " if=" << flow.InFlightCount()
                      << " | rtt=" << std::setprecision(1) << avgMs << "/" << maxMs << "ms"
                      << " | isr=" << lastIsrCount.load()
                      << " alloc=" << lastPostInitAllocs.load()
                      << " to=" << flow.Timeouts()
                      << " crc=" << crcErrCount.load() << "\n";

            if (dr == 0) {
                zeroSecStreak++;
                if (zeroSecStreak >= 5) {
                    std::cerr << "ERROR: Traffic stalled (0 rt/s for 5 consecutive seconds)!\n";
                    stalled = true;
                    break;
                }
            } else {
                zeroSecStreak = 0;
            }
        }

        if (cfg.durationSec > 0 && elapsed >= static_cast<double>(cfg.durationSec))
            break;
    }

    const double actualSec = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - startTime).count();

    // Step 4: Stop publishers & drain in-flight replies
    pubStop.store(true);
    flow.WakeAll();
    for (auto& t : pubThreads) t.join();
    reaperThread.join();

    const auto drainStart = std::chrono::steady_clock::now();
    while (flow.InFlightCount() > 0 &&
           std::chrono::duration<double>(std::chrono::steady_clock::now() - drainStart).count() < 2.0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    // Step 5: STOP handshake to collect final STM32F4 health/pool/ISR/heap counters
    bool stoppedClean = false;
    for (int attempt = 1; attempt <= 10; ++attempt) {
        StressControl stopCmd;
        stopCmd.sessionId = sessionId;
        stopCmd.command   = CMD_STOP;
        stopCmd.seq       = static_cast<uint32_t>(attempt);
        DataBus::Publish<StressControl>(TOPIC_CONTROL, stopCmd);

        std::unique_lock<std::mutex> lock(ackMutex);
        if (ackCv.wait_for(lock, std::chrono::milliseconds(500), [&]() { return gotStopAck; })) {
            stoppedClean = true;
            break;
        }
    }

    rxStop.store(true);
    rxThread.join();

    const uint64_t finalSent = sentCount.load();
    const uint64_t finalRecv = recvCount.load();
    const uint64_t lost = (finalSent > finalRecv) ? (finalSent - finalRecv) : 0;
    const double lossPct = (finalSent > 0) ? (100.0 * static_cast<double>(lost) / static_cast<double>(finalSent)) : 100.0;
    const double avgRate = (actualSec > 0.0) ? (static_cast<double>(finalRecv) / actualSec) : 0.0;
    const uint64_t sessionHostStreamErrs = hostStreamErrs.load() - hostStreamErrBase;

    double overallAvgMs = 0.0, overallMinMs = 0.0, overallMaxMs = 0.0;
    {
        std::lock_guard<std::mutex> lock(rttMutex);
        if (rttSamples > 0) {
            overallAvgMs = (static_cast<double>(rttSumUs) / static_cast<double>(rttSamples)) / 1000.0;
            overallMinMs = static_cast<double>(rttMinUs) / 1000.0;
            overallMaxMs = static_cast<double>(rttMaxUs) / 1000.0;
        }
    }

    const auto winRange = flow.WindowMinMax();
    const double poolPct = (finalAck.maxPoolCap > 0u)
        ? (100.0 * static_cast<double>(finalAck.maxPoolUsed) / static_cast<double>(finalAck.maxPoolCap))
        : 0.0;

    std::cout << "======================================================================\n";
    std::cout << "                     STM32F4 DISCOVERY STRESS SUMMARY\n";
    std::cout << "======================================================================\n";
    std::cout << std::fixed << std::setprecision(2);
    std::cout << "Duration:            " << actualSec << " s\n";
    std::cout << "Round-trips:         " << finalRecv << " / " << finalSent
              << " (" << std::setprecision(1) << avgRate << " rt/s, loss="
              << std::setprecision(3) << lossPct << "%)\n";
    std::cout << "RTT (min/avg/max):   " << std::setprecision(2) << overallMinMs << " / "
              << overallAvgMs << " / " << overallMaxMs << " ms\n";
    std::cout << "AIMD Window:         min=" << winRange.first << " max=" << winRange.second
              << " final=" << flow.CurrentWindow()
              << " | BP waits=" << flow.BackpressureWaits()
              << " timeouts=" << flow.Timeouts()
              << " late/dup=" << lateOrDupCount.load() << "\n";
    std::cout << "Host Errors:         crc=" << crcErrCount.load()
              << " bus=" << busErrors.load()
              << " serialFrame=" << sessionHostStreamErrs
              << " f4BP=" << f4BpEvents.load() << "\n";
    if (stoppedClean) {
        std::cout << "STM32F4 Workers:     rx=" << finalAck.rxCount
                  << " tx=" << finalAck.txCount
                  << " workerA=" << finalAck.workerACount
                  << " workerB=" << finalAck.workerBCount
                  << " crcErr=" << finalAck.crcErr
                  << " qDrop=" << finalAck.queueDrop << "\n";
        std::cout << "STM32F4 USART6:      recvErr=" << finalAck.uartRecvErr
                  << " sendErr=" << finalAck.uartSendErr
                  << " rxOverflow=" << finalAck.uartRxOverflow
                  << " lineErr=" << finalAck.uartLineErr << "\n";
        std::cout << "STM32F4 TIM6 ISR:    isr=" << finalAck.isrCount
                  << " ring=" << finalAck.ringCount
                  << " orderErr=" << finalAck.isrOrderErr
                  << " ctxErr=" << finalAck.isrContextErr
                  << " dropped=" << finalAck.isrDropped << "\n";
        std::cout << "STM32F4 Memory:      postInitAllocs=" << finalAck.postInitAllocs
                  << " freeHeap=" << finalAck.freeHeapBytes << "B"
                  << " (min=" << finalAck.minFreeHeapBytes << "B, startMin=" << startAck.minFreeHeapBytes << "B)\n";
        std::cout << "STM32F4 StaticPools: peakBytes=" << finalAck.poolPeakBytes << "B"
                  << " | fullest=" << finalAck.maxPoolBlockSize << "B pool "
                  << finalAck.maxPoolUsed << "/" << finalAck.maxPoolCap
                  << " (" << std::setprecision(1) << poolPct << "%)"
                  << " | minStackFree=" << finalAck.minFreeStackWords << " words\n";
    } else {
        std::cout << "STM32F4 STOP_ACK:    MISSING (board may have faulted or disconnected!)\n";
    }
    std::cout << "======================================================================\n";

    // Strict pass/fail criteria
    std::vector<std::string> failures;
    if (stalled)                                  failures.push_back("traffic stalled");
    if (!stoppedClean)                            failures.push_back("missing STOP_ACK");
    if (finalRecv == 0)                           failures.push_back("zero round-trips completed");
    if (lossPct > cfg.maxLossPct)                 failures.push_back("packet loss exceeded limit");
    if (crcErrCount.load() > 0)                   failures.push_back("host CRC/transform errors");
    if (busErrors.load() > 0)                     failures.push_back("host DataBus errors");
    if (sessionHostStreamErrs > 0)                failures.push_back("host serial framing errors");
    if (stoppedClean) {
        if (finalAck.crcErr > 0)                  failures.push_back("STM32F4 CRC errors");
        if (finalAck.queueDrop > 0)               failures.push_back("STM32F4 queue drops");
        if (finalAck.uartRecvErr > 0)             failures.push_back("STM32F4 UART recv errors");
        if (finalAck.uartSendErr > 0)             failures.push_back("STM32F4 UART send errors");
        if (finalAck.uartRxOverflow > 0)          failures.push_back("STM32F4 UART RX ring overflow");
        if (finalAck.isrOrderErr > 0)             failures.push_back("TIM6 ISR/SpscRing order errors");
        if (finalAck.isrContextErr > 0)           failures.push_back("TIM6 ISR context errors");
        if (finalAck.isrDropped > 0)              failures.push_back("TIM6 IsrDelegate/SpscRing drops");
        if (finalAck.postInitAllocs > 0)          failures.push_back("post-init dynamic heap allocations > 0");
        if (finalAck.minFreeHeapBytes < startAck.minFreeHeapBytes)
                                                  failures.push_back("FreeRTOS heap min dropped during session");
        if (finalAck.workerACount == 0 || finalAck.workerBCount == 0)
                                                  failures.push_back("WorkerA/WorkerB did not both run");
        const uint32_t expectedIsrMin = static_cast<uint32_t>(actualSec * 500.0); // >=500 Hz floor for 1 kHz TIM6
        if (finalAck.isrCount < expectedIsrMin)   failures.push_back("TIM6 1 kHz ISR count too low");
        if (finalAck.ringCount + 64u < finalAck.isrCount)
                                                  failures.push_back("SpscRing count lagged behind ISR count");
        if (finalAck.minFreeStackWords < 64u)     failures.push_back("STM32F4 task stack dangerously low");
    }

    // Clean shutdown
    DataBus::ResetForTesting();
    serialSendThread.ExitThread();
    participant->SetStopping(true);   // the close below ends Receive(): not a fault
    serial.Close();

    if (!failures.empty()) {
        std::cout << "RESULT: FAIL (";
        for (size_t i = 0; i < failures.size(); ++i) {
            if (i > 0) std::cout << ", ";
            std::cout << failures[i];
        }
        std::cout << ")\n";
        return 1;
    }

    std::cout << "RESULT: PASS\n";
    return 0;
}
