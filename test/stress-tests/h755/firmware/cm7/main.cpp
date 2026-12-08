/// @file firmware/cm7/main.cpp
/// @brief NUCLEO-H755ZI-Q Cortex-M7 Gateway for the Windows <-> M7 <-> M4
///        DelegateMQ comms stress test.
///
/// Pipeline on Cortex-M7 (400 MHz):
///   Host (Ethernet UDP) -> UdpRxTask -> DataBus ("stress/ping_in")
///     -> M7ToM4 thread (FullPolicy::TIMEOUT) -> verify Ping & stamp M7
///     -> DataBus ("stress/ping_m4") -> BackpressureShmTransport (SRAM4 + HSEM1)
///     -> Cortex-M4
///
///   Cortex-M4 -> HSEM2 doorbell -> ShmRxTask -> DataBus ("stress/pong_m4")
///     -> M7ToHost thread (FullPolicy::TIMEOUT) -> attach M7 stats
///     -> DataBus ("stress/pong_out") -> BackpressureUdpTransport (lwIP UDP)
///     -> Host

#include "delegate-mq/DelegateMQ.h"
#include "delegate-mq/extras/util/LogSinks.h"
#include "StressProtocol.h"
#include "Shared.h"
#include "BackpressureShmTransport.h"
#include "delegate-mq/port/transport/shm-ring/Stm32HsemSignal.h"
#include "system.h"
#include "board.h"
#include "net.h"

#include "FreeRTOS.h"
#include "task.h"
#include "timers.h"

#include <atomic>
#include <cstdio>
#include <cstring>

#if defined(__GLIBCXX__)
static_assert(__gnu_cxx::__default_lock_policy == __gnu_cxx::_S_atomic,
              "std::shared_ptr must use _S_atomic refcounting under FreeRTOS");
#endif

using namespace dmq;
using namespace dmq::os;
using namespace dmq::transport;
using namespace dmq::databus;
using namespace dmq::serialization::serializer;
using namespace h755stress;

namespace {

constexpr uint32_t DHCP_TIMEOUT_MS      = 15000;
constexpr uint32_t STARTUP_STACK_WORDS  = 2048;
constexpr uint32_t RX_STACK_WORDS       = 1536;
constexpr uint32_t CONSOLE_STACK_WORDS  = 1024;
constexpr int      PRIORITY_LINK        = 4; // below tcpip (5) & timer (6)
constexpr int      PRIORITY_CONSOLE     = 2;
constexpr auto     WATCHDOG_TIMEOUT     = std::chrono::seconds(10);

// Internal M7 topic names to keep inbound/outbound paths distinct without echo
constexpr const char* TOPIC_CTRL_IN      = "m7/ctrl_in";
constexpr const char* TOPIC_PING_IN      = "m7/ping_in";
constexpr const char* TOPIC_CTRL_TO_M4   = "m7/ctrl_m4";
constexpr const char* TOPIC_PING_TO_M4   = "m7/ping_m4";
constexpr const char* TOPIC_ACK_FROM_M4  = "m7/ack_m4";
constexpr const char* TOPIC_PONG_FROM_M4 = "m7/pong_m4";
constexpr const char* TOPIC_ACK_TO_HOST  = "m7/ack_host";
constexpr const char* TOPIC_PONG_TO_HOST = "m7/pong_host";

/// Thin UDP PUB wrapper that retries briefly on transient lwIP buffer
/// exhaustion and counts backpressure events.
class BackpressureUdpTransport : public ITransport
{
public:
    int CreatePub(const char* addr, uint16_t port)
    {
        dmq::LockGuard<dmq::Mutex> lock(m_lock);
        const int rc = m_udp.Create(UdpTransport::Type::PUB, addr, port);
        m_ready = (rc == 0);
        return rc;
    }

    int Send(const dmq::ByteWriter& os, const DmqHeader& header) override
    {
        dmq::LockGuard<dmq::Mutex> lock(m_lock);
        if (!m_ready)
            return -1;

        constexpr uint32_t MAX_WAIT_MS = 200;
        const TickType_t startTick = xTaskGetTickCount();
        for (;;) {
            const int rc = m_udp.Send(os, header);
            if (rc == 0)
                return 0;

            m_retryCount.store(m_retryCount.load(std::memory_order_relaxed) + 1u,
                               std::memory_order_relaxed);
            m_bpFlag.store(1u, std::memory_order_relaxed);
            vTaskDelay(1);

            const TickType_t elapsedMs = (xTaskGetTickCount() - startTick) * portTICK_PERIOD_MS;
            if (elapsedMs >= MAX_WAIT_MS)
                return rc;
        }
    }

    int Receive(dmq::ByteReader& is, DmqHeader& header) override
    {
        is.assign(nullptr, 0);
        (void)header;
        return RECEIVE_NO_DATA;
    }

    uint32_t GetRetryCount() const { return m_retryCount.load(std::memory_order_relaxed); }

    bool TakeBackpressureFlag()
    {
        if (m_bpFlag.load(std::memory_order_relaxed) == 0u)
            return false;
        m_bpFlag.store(0u, std::memory_order_relaxed);
        return true;
    }

    void ResetStats()
    {
        m_retryCount.store(0u, std::memory_order_relaxed);
        m_bpFlag.store(0u, std::memory_order_relaxed);
    }

private:
    dmq::Mutex   m_lock;
    UdpTransport m_udp;
    bool         m_ready = false;
    std::atomic<uint32_t> m_retryCount{ 0 };
    std::atomic<uint32_t> m_bpFlag{ 0 };
};

// Static globals (live for lifetime of firmware)
dmq::transport::Stm32HsemSignal s_shmSignal(h755::HSEM_DOORBELL_M7, h755::HSEM_DOORBELL_M4);
h755::BackpressureShmTransport s_shmTransport;
UdpTransport                   s_udpSub;
BackpressureUdpTransport       s_udpPub;

std::shared_ptr<Participant>   s_udpSubPart;
std::shared_ptr<Participant>   s_udpPubPart;
std::shared_ptr<Participant>   s_shmPart;

// Counters (32-bit atomics only — ARM Cortex-M has no 64-bit LDREX/STREX)
std::atomic<uint32_t> s_activeSession{ 0 };
std::atomic<uint32_t> s_m7RxCount{ 0 };
std::atomic<uint32_t> s_m7TxCount{ 0 };
std::atomic<uint32_t> s_m7QueueDrop{ 0 };
std::atomic<uint32_t> s_m7CrcErr{ 0 };
std::atomic<uint32_t> s_m7QueueBpFlag{ 0 };

void ResetM7Stats(uint32_t sessionId)
{
    s_activeSession.store(sessionId, std::memory_order_relaxed);
    s_m7RxCount.store(0u, std::memory_order_relaxed);
    s_m7TxCount.store(0u, std::memory_order_relaxed);
    s_m7QueueDrop.store(0u, std::memory_order_relaxed);
    s_m7CrcErr.store(0u, std::memory_order_relaxed);
    s_m7QueueBpFlag.store(0u, std::memory_order_relaxed);
    s_shmTransport.ResetStats();
    s_udpPub.ResetStats();
}

void OnQueueDropped(size_t)
{
    s_m7QueueDrop.store(s_m7QueueDrop.load(std::memory_order_relaxed) + 1u,
                        std::memory_order_relaxed);
    s_m7QueueBpFlag.store(1u, std::memory_order_relaxed);
}

// Inbound from Host -> M7ToM4 worker -> SRAM4 SHM -> M4
void OnControlFromHost(const StressControl& ctrl)
{
    if (ctrl.command == CMD_START) {
        char hostIpStr[20];
        snprintf(hostIpStr, sizeof(hostIpStr), "%u.%u.%u.%u",
                 ctrl.hostIp[0], ctrl.hostIp[1], ctrl.hostIp[2], ctrl.hostIp[3]);

        if (s_activeSession.load(std::memory_order_relaxed) != ctrl.sessionId) {
            ResetM7Stats(ctrl.sessionId);
            if (s_udpPub.CreatePub(hostIpStr, ctrl.hostPort) == 0) {
                printf("[M7] Session 0x%08lx START -> host %s:%u\n",
                       static_cast<unsigned long>(ctrl.sessionId), hostIpStr, ctrl.hostPort);
            } else {
                printf("[M7] ERROR: failed to open UDP PUB to %s:%u\n", hostIpStr, ctrl.hostPort);
            }
        }
    } else if (ctrl.command == CMD_STOP) {
        printf("[M7] Session 0x%08lx STOP requested (rx=%lu tx=%lu shmBP=%lu udpBP=%lu crcErr=%lu)\n",
               static_cast<unsigned long>(ctrl.sessionId),
               static_cast<unsigned long>(s_m7RxCount.load(std::memory_order_relaxed)),
               static_cast<unsigned long>(s_m7TxCount.load(std::memory_order_relaxed)),
               static_cast<unsigned long>(s_shmTransport.GetBackpressureCount()),
               static_cast<unsigned long>(s_udpPub.GetRetryCount()),
               static_cast<unsigned long>(s_m7CrcErr.load(std::memory_order_relaxed)));
    }

    // Forward control command to Cortex-M4
    DataBus::Publish<StressControl>(TOPIC_CTRL_TO_M4, ctrl);
}

void OnPingFromHost(const StressPacket& inPkt)
{
    StressPacket pkt = inPkt;
    if (!pkt.VerifyPing()) {
        s_m7CrcErr.store(s_m7CrcErr.load(std::memory_order_relaxed) + 1u,
                         std::memory_order_relaxed);
    }

    s_m7RxCount.store(s_m7RxCount.load(std::memory_order_relaxed) + 1u,
                      std::memory_order_relaxed);
    pkt.flags |= FLAG_M7_STAMPED;

    // Forward to M4 over BackpressureShmTransport
    DataBus::Publish<StressPacket>(TOPIC_PING_TO_M4, pkt);
}

// Inbound from M4 -> M7ToHost worker -> lwIP UDP -> Host
void OnCtrlAckFromM4(const StressControlAck& inAck)
{
    StressControlAck ack = inAck;
    ack.m7RxCount   = s_m7RxCount.load(std::memory_order_relaxed);
    ack.m7TxCount   = s_m7TxCount.load(std::memory_order_relaxed);
    ack.m7ShmFull   = s_shmTransport.GetBackpressureCount();
    ack.m7UdpRetry  = s_udpPub.GetRetryCount();
    ack.m7QueueDrop = s_m7QueueDrop.load(std::memory_order_relaxed);
    ack.m7CrcErr    = s_m7CrcErr.load(std::memory_order_relaxed);
    DataBus::Publish<StressControlAck>(TOPIC_ACK_TO_HOST, ack);
}

void OnPongFromM4(const StressPacket& inPkt)
{
    StressPacket pkt = inPkt;
    const uint32_t tx = s_m7TxCount.load(std::memory_order_relaxed) + 1u;
    s_m7TxCount.store(tx, std::memory_order_relaxed);

    pkt.m7RxCount  = s_m7RxCount.load(std::memory_order_relaxed);
    pkt.m7ShmFull  = s_shmTransport.GetBackpressureCount();
    pkt.m7UdpRetry = s_udpPub.GetRetryCount();

    const bool qBp = (s_m7QueueBpFlag.exchange(0u, std::memory_order_relaxed) != 0u);
    if (s_shmTransport.TakeBackpressureFlag() || s_udpPub.TakeBackpressureFlag() || qBp)
        pkt.flags |= FLAG_M7_BACKPRESSURE;

    DataBus::Publish<StressPacket>(TOPIC_PONG_TO_HOST, pkt);
}

void UdpRxTask(void*)
{
    for (;;)
        s_udpSubPart->ProcessIncoming();
}

void ShmRxTask(void*)
{
    for (;;)
        s_shmPart->ProcessIncoming();
}

/// Drain M4 console ring from SRAM4 and print lines marked [M4].
void DrainM4Console()
{
    static char line[160];
    static size_t len = 0;
    h755::ConsoleRing& r = h755::GetShared().console;
    uint32_t tail = r.tail.load(std::memory_order_relaxed);
    const uint32_t head = r.head.load(std::memory_order_acquire);
    for (; tail != head; tail++) {
        const char c = r.buf[tail & (h755::ConsoleRing::SIZE - 1)];
        if (c == '\n' || len == sizeof(line) - 1) {
            line[len] = '\0';
            printf("[M4] %s\n", line);
            len = 0;
            if (c == '\n')
                continue;
        }
        line[len++] = c;
    }
    r.tail.store(tail, std::memory_order_release);
}

void CheckM4Fault()
{
    static bool reported = false;
    const h755::M4Fault& f = h755::GetShared().m4Fault;
    if (reported || f.magic != h755::M4Fault::FAULT_MAGIC)
        return;
    reported = true;
    char file[sizeof(f.file) + 1];
    memcpy(file, f.file, sizeof(f.file));
    file[sizeof(f.file)] = '\0';
    printf("[M4] FAULT: %s line %lu (Cortex-M4 halted)\n",
           file, static_cast<unsigned long>(f.line));
}

void ConsoleAndStatsTask(void*)
{
    uint32_t prevTx = 0;
    for (uint32_t tick = 1; ; ++tick) {
        DrainM4Console();
        if (tick % 25 == 0)
            CheckM4Fault();
        if (tick % 50 == 0)
            BoardLedToggle(LED_GREEN);

        // Print periodic progress every 5 seconds while traffic is active
        if (tick % 250 == 0) {
            const uint32_t tx = s_m7TxCount.load(std::memory_order_relaxed);
            if (tx != prevTx) {
                const uint32_t rate = (tx - prevTx) / 5u;
                prevTx = tx;
                printf("[M7] rx=%lu tx=%lu rate=%lu rt/s shmBP=%lu udpBP=%lu qDrop=%lu crcErr=%lu\n",
                       static_cast<unsigned long>(s_m7RxCount.load(std::memory_order_relaxed)),
                       static_cast<unsigned long>(tx),
                       static_cast<unsigned long>(rate),
                       static_cast<unsigned long>(s_shmTransport.GetBackpressureCount()),
                       static_cast<unsigned long>(s_udpPub.GetRetryCount()),
                       static_cast<unsigned long>(s_m7QueueDrop.load(std::memory_order_relaxed)),
                       static_cast<unsigned long>(s_m7CrcErr.load(std::memory_order_relaxed)));
            }
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

void SysTimerCallback(TimerHandle_t)
{
    dmq::util::Timer::ProcessTimers();
}

void StartupTask(void*)
{
    dmq::Init();
    dmq::log::InitStdioSink();

    // Cycle counter for lwIP RNG seeding
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->LAR = 0xC5ACCE55;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;

    // 1. Open SRAM4 shared-memory link to M4 (Side A)
    s_shmSignal.Start();
    if (s_shmTransport.Create(h755::GetShared().block, h755::ShmTransport::Side::A, &s_shmSignal) != 0)
        BoardHalt("can't open SRAM4 SHM link (side A)", nullptr, 0);

    // 2. Start console/M4-drain task early so M4 startup prints appear
    BaseType_t ok = xTaskCreate(ConsoleAndStatsTask, "Console", CONSOLE_STACK_WORDS,
                                nullptr, PRIORITY_CONSOLE, nullptr);
    configASSERT(ok == pdPASS);

    // 3. Bring up Ethernet + DHCP
    char address[16];
    const bool gotAddress = NetStart(DHCP_TIMEOUT_MS);
    NetGetAddress(address, sizeof(address));
    if (gotAddress)
        printf("Ethernet: address %s (DHCP)\n", address);
    else
        printf("Ethernet: no DHCP address within %lu s; still trying\n",
               static_cast<unsigned long>(DHCP_TIMEOUT_MS / 1000));

    // 4. Open UDP SUB socket for incoming traffic from Host
    if (s_udpSub.Create(UdpTransport::Type::SUB, "0.0.0.0", BOARD_UDP_PORT) != 0)
        BoardHalt("can't open UDP SUB socket", nullptr, 0);
    s_udpSub.SetSendTransport(nullptr); // no redundant transport ACKs
    s_udpSub.SetRecvTimeout(std::chrono::milliseconds(100));

    // 5. Wire DelegateMQ DataBus participants & worker threads (FullPolicy::TIMEOUT)
    static Serializer<void(StressControl)>    serCtrl;
    static Serializer<void(StressControlAck)> serCtrlAck;
    static Serializer<void(StressPacket)>     serPacket;

    static Thread m7ToM4Thread("M7ToM4", 16, FullPolicy::TIMEOUT, std::chrono::milliseconds(500));
    static Thread m7ToHostThread("M7ToHost", 16, FullPolicy::TIMEOUT, std::chrono::milliseconds(500));
    m7ToM4Thread.SetThreadPriority(PRIORITY_LINK);
    m7ToHostThread.SetThreadPriority(PRIORITY_LINK);
    m7ToM4Thread.SetDroppedHandler(MakeDelegate(&OnQueueDropped));
    m7ToHostThread.SetDroppedHandler(MakeDelegate(&OnQueueDropped));
    m7ToM4Thread.CreateThread(WATCHDOG_TIMEOUT);
    m7ToHostThread.CreateThread(WATCHDOG_TIMEOUT);

    // Outbound to M4 (SHM) and inbound from M4 (SHM) share s_shmPart
    s_shmPart = dmq::xmake_shared<Participant>(s_shmTransport);
    s_shmPart->SetSeqHistoryExpiry(std::chrono::milliseconds(200));
    s_shmPart->AddRemoteTopic(TOPIC_CTRL_TO_M4, RID_CONTROL);
    s_shmPart->AddRemoteTopic(TOPIC_PING_TO_M4, RID_PING);
    DataBus::AddParticipant(s_shmPart);
    DataBus::RegisterSerializer<StressControl>(TOPIC_CTRL_TO_M4, serCtrl);
    DataBus::RegisterSerializer<StressPacket>(TOPIC_PING_TO_M4,  serPacket);
    DataBus::AddIncomingTopic<StressControlAck>(TOPIC_ACK_FROM_M4,  RID_CONTROL_ACK, *s_shmPart, serCtrlAck);
    DataBus::AddIncomingTopic<StressPacket>(TOPIC_PONG_FROM_M4,     RID_PONG,        *s_shmPart, serPacket);

    // Outbound to Host (UDP PUB)
    s_udpPubPart = dmq::xmake_shared<Participant>(s_udpPub);
    s_udpPubPart->AddRemoteTopic(TOPIC_ACK_TO_HOST,  RID_CONTROL_ACK);
    s_udpPubPart->AddRemoteTopic(TOPIC_PONG_TO_HOST, RID_PONG);
    DataBus::AddParticipant(s_udpPubPart);
    DataBus::RegisterSerializer<StressControlAck>(TOPIC_ACK_TO_HOST, serCtrlAck);
    DataBus::RegisterSerializer<StressPacket>(TOPIC_PONG_TO_HOST,    serPacket);

    // Inbound from Host (UDP SUB)
    s_udpSubPart = dmq::xmake_shared<Participant>(s_udpSub);
    s_udpSubPart->SetSeqHistoryExpiry(std::chrono::milliseconds(200));
    DataBus::AddIncomingTopic<StressControl>(TOPIC_CTRL_IN, RID_CONTROL, *s_udpSubPart, serCtrl);
    DataBus::AddIncomingTopic<StressPacket>(TOPIC_PING_IN,  RID_PING,    *s_udpSubPart, serPacket);

    // Subscribe M7 worker threads (static ScopedConnections stay alive forever)
    static ScopedConnection c1 = DataBus::Subscribe<StressControl>(
        TOPIC_CTRL_IN, MakeDelegate(&OnControlFromHost), &m7ToM4Thread);
    static ScopedConnection c2 = DataBus::Subscribe<StressPacket>(
        TOPIC_PING_IN, MakeDelegate(&OnPingFromHost), &m7ToM4Thread);
    static ScopedConnection c3 = DataBus::Subscribe<StressControlAck>(
        TOPIC_ACK_FROM_M4, MakeDelegate(&OnCtrlAckFromM4), &m7ToHostThread);
    static ScopedConnection c4 = DataBus::Subscribe<StressPacket>(
        TOPIC_PONG_FROM_M4, MakeDelegate(&OnPongFromM4), &m7ToHostThread);
    (void)c1; (void)c2; (void)c3; (void)c4;

    // 6. Launch dedicated RX tasks (UDP and SHM)
    ok = xTaskCreate(ShmRxTask, "ShmRx", RX_STACK_WORDS, nullptr, PRIORITY_LINK, nullptr);
    configASSERT(ok == pdPASS);
    ok = xTaskCreate(UdpRxTask, "UdpRx", RX_STACK_WORDS, nullptr, PRIORITY_LINK, nullptr);
    configASSERT(ok == pdPASS);

    NetGetAddress(address, sizeof(address));
    printf("H755 STRESS READY IP=%s PORT=%u\n", address, BOARD_UDP_PORT);

    // Watchdog loop
    vTaskPrioritySet(nullptr, PRIORITY_LINK + 1);
    for (;;) {
        Thread::WatchdogCheckAll();
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

} // namespace

// DelegateMQ fault entry points (DMQ_CUSTOM_FAULT_HANDLER)
namespace dmq::util {
DMQ_NORETURN void FaultHandler(const char* file, unsigned short line) { BoardHalt("DelegateMQ fault", file, line); }
void InstallCrashHandlers() {}
}
extern "C" DMQ_NORETURN void FaultHandler(const char* file, unsigned short line) { BoardHalt("DelegateMQ fault", file, line); }
extern "C" DMQ_NORETURN void WatchdogHandler(const char* threadName) { BoardHalt("thread watchdog expired", threadName, 0); }
extern "C" void InstallCrashHandlers() {}

static void SharedPrepare()
{
    h755::Shared& shared = h755::GetShared();
    shared.block.magic.store(0u, std::memory_order_relaxed);
    shared.console.head.store(0u, std::memory_order_relaxed);
    shared.console.tail.store(0u, std::memory_order_relaxed);
    shared.console.dropped.store(0u, std::memory_order_relaxed);
    shared.m4Fault.magic = 0u;
    __DSB();
}

// HSEM doorbell interrupt forwarding (CM7 uses HSEM1_IRQHandler)
extern "C" void HAL_HSEM_FreeCallback(uint32_t SemMask) { s_shmSignal.OnFreeFromIsr(SemMask); }
extern "C" void HSEM1_IRQHandler(void) { HAL_HSEM_IRQHandler(); }

int main()
{
    SystemSetup();
    SharedPrepare();
    SystemReleaseCm4();
    dmq::SetLogHandler(&dmq::log::StdioSink);
    printf("\nNUCLEO-H755ZI-Q Comms Stress Test (Host <-> M7 <-> M4)\n");

    TimerHandle_t sysTimer = xTimerCreate("SysTimer", pdMS_TO_TICKS(10),
                                          pdTRUE, nullptr, SysTimerCallback);
    configASSERT(sysTimer && xTimerStart(sysTimer, 0) == pdPASS);

    BaseType_t ok = xTaskCreate(StartupTask, "Startup", STARTUP_STACK_WORDS, nullptr,
                                configMAX_PRIORITIES - 1, nullptr);
    configASSERT(ok == pdPASS);
    vTaskStartScheduler();
    BoardHalt("vTaskStartScheduler() returned", nullptr, 0);
}
