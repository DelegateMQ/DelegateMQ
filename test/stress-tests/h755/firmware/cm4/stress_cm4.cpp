/// @file firmware/cm4/stress_cm4.cpp
/// @brief NUCLEO-H755ZI-Q Cortex-M4 Worker for the Windows <-> M7 <-> M4
///        DelegateMQ comms stress test.
///
/// Pipeline on Cortex-M4 (200 MHz):
///   Cortex-M7 -> HSEM1 doorbell -> ShmRxTask -> DataBus ("stress/ping")
///     -> M4Work thread (FullPolicy::TIMEOUT) -> verify CRC, XOR payload ^ 0xA5,
///        recompute CRC, stamp M4 stats
///     -> DataBus ("stress/pong") -> BackpressureShmTransport (SRAM4 + HSEM2)
///     -> Cortex-M7

#include "delegate-mq/DelegateMQ.h"
#include "delegate-mq/extras/util/LogSinks.h"
#include "StressProtocol.h"
#include "Shared.h"
#include "BackpressureShmTransport.h"
#include "delegate-mq/port/transport/shm-ring/Stm32HsemSignal.h"

#include "stm32h7xx_hal.h"
#include "FreeRTOS.h"
#include "task.h"
#include "timers.h"
#include "semphr.h"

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

constexpr uint32_t STARTUP_STACK_WORDS = 1024;
constexpr uint32_t RX_STACK_WORDS      = 1536;
constexpr uint32_t ATTACH_POLL_MS      = 10;
constexpr int      PRIORITY_LINK       = 4;
constexpr auto     WATCHDOG_TIMEOUT    = std::chrono::seconds(10);

dmq::transport::Stm32HsemSignal s_shmSignal(h755::HSEM_DOORBELL_M4, h755::HSEM_DOORBELL_M7);
h755::BackpressureShmTransport s_shmTransport;
std::shared_ptr<Participant>   s_shmPart;

// 32-bit atomics only (Cortex-M4 has no 64-bit LDREX/STREX)
std::atomic<uint32_t> s_activeSession{ 0 };
std::atomic<uint32_t> s_m4RxCount{ 0 };
std::atomic<uint32_t> s_m4TxCount{ 0 };
std::atomic<uint32_t> s_m4QueueDrop{ 0 };
std::atomic<uint32_t> s_m4CrcErr{ 0 };
std::atomic<uint32_t> s_m4QueueBpFlag{ 0 };

void ResetM4Stats(uint32_t sessionId)
{
    s_activeSession.store(sessionId, std::memory_order_relaxed);
    s_m4RxCount.store(0u, std::memory_order_relaxed);
    s_m4TxCount.store(0u, std::memory_order_relaxed);
    s_m4QueueDrop.store(0u, std::memory_order_relaxed);
    s_m4CrcErr.store(0u, std::memory_order_relaxed);
    s_m4QueueBpFlag.store(0u, std::memory_order_relaxed);
    s_shmTransport.ResetStats();
}

void OnM4QueueDropped(size_t)
{
    s_m4QueueDrop.store(s_m4QueueDrop.load(std::memory_order_relaxed) + 1u,
                        std::memory_order_relaxed);
    s_m4QueueBpFlag.store(1u, std::memory_order_relaxed);
}

void OnControl(const StressControl& ctrl)
{
    if (ctrl.command == CMD_START) {
        if (s_activeSession.load(std::memory_order_relaxed) != ctrl.sessionId) {
            ResetM4Stats(ctrl.sessionId);
            printf("Session 0x%08lx START\n", static_cast<unsigned long>(ctrl.sessionId));
        }
    } else if (ctrl.command == CMD_STOP) {
        printf("Session 0x%08lx STOP (rx=%lu tx=%lu shmBP=%lu qDrop=%lu crcErr=%lu)\n",
               static_cast<unsigned long>(ctrl.sessionId),
               static_cast<unsigned long>(s_m4RxCount.load(std::memory_order_relaxed)),
               static_cast<unsigned long>(s_m4TxCount.load(std::memory_order_relaxed)),
               static_cast<unsigned long>(s_shmTransport.GetBackpressureCount()),
               static_cast<unsigned long>(s_m4QueueDrop.load(std::memory_order_relaxed)),
               static_cast<unsigned long>(s_m4CrcErr.load(std::memory_order_relaxed)));
    }

    StressControlAck ack;
    ack.sessionId   = ctrl.sessionId;
    ack.command     = ctrl.command;
    ack.m4RxCount   = s_m4RxCount.load(std::memory_order_relaxed);
    ack.m4TxCount   = s_m4TxCount.load(std::memory_order_relaxed);
    ack.m4ShmFull   = s_shmTransport.GetBackpressureCount();
    ack.m4QueueDrop = s_m4QueueDrop.load(std::memory_order_relaxed);
    ack.m4CrcErr    = s_m4CrcErr.load(std::memory_order_relaxed);
    ack.m4FreeStack = static_cast<uint32_t>(uxTaskGetStackHighWaterMark(nullptr));
    DataBus::Publish<StressControlAck>(TOPIC_CONTROL_ACK, ack);
}

void OnPing(const StressPacket& inPkt)
{
    StressPacket pkt = inPkt;
    const uint32_t rx = s_m4RxCount.load(std::memory_order_relaxed) + 1u;
    s_m4RxCount.store(rx, std::memory_order_relaxed);

    if (!pkt.TransformToPong()) {
        s_m4CrcErr.store(s_m4CrcErr.load(std::memory_order_relaxed) + 1u,
                         std::memory_order_relaxed);
    }

    pkt.m4RxCount = rx;
    pkt.m4ShmFull = s_shmTransport.GetBackpressureCount();
    pkt.m4CrcErr  = s_m4CrcErr.load(std::memory_order_relaxed);

    const bool qBp = (s_m4QueueBpFlag.exchange(0u, std::memory_order_relaxed) != 0u);
    if (s_shmTransport.TakeBackpressureFlag() || qBp)
        pkt.flags |= FLAG_M4_BACKPRESSURE;

    s_m4TxCount.store(s_m4TxCount.load(std::memory_order_relaxed) + 1u,
                      std::memory_order_relaxed);

    // Toggle LD2 (yellow, PE1) every 256 packets to show live M4 activity
    if ((rx & 0xFFu) == 0u)
        HAL_GPIO_TogglePin(GPIOE, GPIO_PIN_1);

    DataBus::Publish<StressPacket>(TOPIC_PONG, pkt);
}

void ShmRxTask(void*)
{
    for (;;)
        s_shmPart->ProcessIncoming();
}

void SysTimerCallback(TimerHandle_t)
{
    dmq::util::Timer::ProcessTimers();
}

void StartupTask(void*)
{
    dmq::Init();
    dmq::log::InitStdioSink();

    // Wait until M7 initializes SRAM4 control block (Side A)
    s_shmSignal.Start();
    while (s_shmTransport.Create(h755::GetShared().block, h755::ShmTransport::Side::B, &s_shmSignal) != 0)
        vTaskDelay(pdMS_TO_TICKS(ATTACH_POLL_MS));

    static Serializer<void(StressControl)>    serCtrl;
    static Serializer<void(StressControlAck)> serCtrlAck;
    static Serializer<void(StressPacket)>     serPacket;

    // M4 worker thread with FullPolicy::TIMEOUT so queue saturation pushes back
    // onto ShmRxTask -> SRAM4 ring -> Cortex-M7 -> Host!
    static Thread m4WorkThread("M4Work", 16, FullPolicy::TIMEOUT, std::chrono::milliseconds(500));
    m4WorkThread.SetThreadPriority(PRIORITY_LINK);
    m4WorkThread.SetDroppedHandler(MakeDelegate(&OnM4QueueDropped));
    m4WorkThread.CreateThread(WATCHDOG_TIMEOUT);

    s_shmPart = dmq::xmake_shared<Participant>(s_shmTransport);
    s_shmPart->SetSeqHistoryExpiry(std::chrono::milliseconds(200));
    s_shmPart->AddRemoteTopic(TOPIC_CONTROL_ACK, RID_CONTROL_ACK);
    s_shmPart->AddRemoteTopic(TOPIC_PONG,        RID_PONG);
    DataBus::AddParticipant(s_shmPart);
    DataBus::RegisterSerializer<StressControlAck>(TOPIC_CONTROL_ACK, serCtrlAck);
    DataBus::RegisterSerializer<StressPacket>(TOPIC_PONG,            serPacket);

    DataBus::AddIncomingTopic<StressControl>(TOPIC_CONTROL, RID_CONTROL, *s_shmPart, serCtrl);
    DataBus::AddIncomingTopic<StressPacket>(TOPIC_PING,     RID_PING,    *s_shmPart, serPacket);

    static ScopedConnection c1 = DataBus::Subscribe<StressControl>(
        TOPIC_CONTROL, MakeDelegate(&OnControl), &m4WorkThread);
    static ScopedConnection c2 = DataBus::Subscribe<StressPacket>(
        TOPIC_PING, MakeDelegate(&OnPing), &m4WorkThread);
    (void)c1; (void)c2;

    BaseType_t ok = xTaskCreate(ShmRxTask, "ShmRx", RX_STACK_WORDS, nullptr, PRIORITY_LINK, nullptr);
    configASSERT(ok == pdPASS);

    printf("Cortex-M4 stress worker attached to SRAM4 SHM (side B)\n");

    for (;;) {
        Thread::WatchdogCheckAll();
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

[[noreturn]] void BlinkFault()
{
    __HAL_RCC_GPIOB_CLK_ENABLE();
    __HAL_RCC_GPIOE_CLK_ENABLE();
    for (;;) {
        HAL_GPIO_TogglePin(GPIOB, GPIO_PIN_14);
        HAL_GPIO_TogglePin(GPIOE, GPIO_PIN_1);
        for (volatile uint32_t i = 0; i < 2000000; i++) {}
    }
}

StaticSemaphore_t s_consoleMutexBuf;
SemaphoreHandle_t s_consoleMutex = nullptr;

bool InBlockingTaskContext()
{
    return __get_IPSR() == 0 && __get_PRIMASK() == 0 && __get_BASEPRI() == 0 &&
           xTaskGetSchedulerState() == taskSCHEDULER_RUNNING;
}

} // namespace

// M4 printf() -> SRAM4 ConsoleRing -> M7 drains to USART3
extern "C" int BoardWrite(const char* buf, int len)
{
    const bool lock = s_consoleMutex && InBlockingTaskContext();
    if (lock)
        xSemaphoreTake(s_consoleMutex, portMAX_DELAY);
    h755::ConsoleRing& r = h755::GetShared().console;
    uint32_t head = r.head.load(std::memory_order_relaxed);
    const uint32_t tail = r.tail.load(std::memory_order_acquire);
    int n = 0;
    for (; n < len && head - tail < h755::ConsoleRing::SIZE; n++, head++)
        r.buf[head & (h755::ConsoleRing::SIZE - 1)] = buf[n];
    r.head.store(head, std::memory_order_release);
    if (n < len)
        r.dropped.store(r.dropped.load(std::memory_order_relaxed) + static_cast<uint32_t>(len - n),
                        std::memory_order_relaxed);
    if (lock)
        xSemaphoreGive(s_consoleMutex);
    return len;
}

extern "C" [[noreturn]] void M4RecordFault(const char* file, unsigned line)
{
    __disable_irq();
    static volatile bool s_faulting = false;
    if (s_faulting)
        for (;;) {}
    s_faulting = true;

    h755::M4Fault& f = h755::GetShared().m4Fault;
    const size_t n = file ? strnlen(file, sizeof(f.file) - 1) : 0;
    if (n > 0)
        memcpy(f.file, file, n);
    f.file[n] = '\0';
    f.line = line;
    __DSB();
    f.magic = h755::M4Fault::FAULT_MAGIC;
    __DSB();
    BlinkFault();
}

namespace dmq::util {
DMQ_NORETURN void FaultHandler(const char* file, unsigned short line) { M4RecordFault(file, line); }
void InstallCrashHandlers() {}
}
extern "C" DMQ_NORETURN void FaultHandler(const char* file, unsigned short line) { M4RecordFault(file, line); }
extern "C" DMQ_NORETURN void WatchdogHandler(const char* threadName) { M4RecordFault(threadName, 0); }
extern "C" void InstallCrashHandlers() {}

// HSEM doorbell interrupt forwarding (CM4 uses HSEM2_IRQHandler)
extern "C" void HAL_HSEM_FreeCallback(uint32_t SemMask) { s_shmSignal.OnFreeFromIsr(SemMask); }
extern "C" void HSEM2_IRQHandler(void) { HAL_HSEM_IRQHandler(); }

extern "C" void StressCm4Main(void)
{
    s_consoleMutex = xSemaphoreCreateMutexStatic(&s_consoleMutexBuf);
    dmq::SetLogHandler(&dmq::log::StdioSink);

    TimerHandle_t sysTimer = xTimerCreate("SysTimer", pdMS_TO_TICKS(10),
                                          pdTRUE, nullptr, SysTimerCallback);
    configASSERT(sysTimer && xTimerStart(sysTimer, 0) == pdPASS);

    BaseType_t ok = xTaskCreate(StartupTask, "Startup", STARTUP_STACK_WORDS, nullptr,
                                configMAX_PRIORITIES - 1, nullptr);
    configASSERT(ok == pdPASS);
    vTaskStartScheduler();
    M4RecordFault("vTaskStartScheduler() returned", 0);
}
