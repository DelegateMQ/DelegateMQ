/**
 * @file controller/platform/h755/cm4/controller.cpp
 * @brief Pumptron controller -- NUCLEO-H755ZI-Q, Cortex-M4 (FreeRTOS).
 *
 * Runs the exact same PumpController as the simulator, STM32F4 and ESP32-S3
 * targets, with two substitutions made here and nowhere else:
 *   - H755Board (die temperature, user button, LEDs) instead of
 *     SimBoard/F4Board/Esp32Board
 *   - LinkNode over shared memory (ShmRingTransport in SRAM4, a hardware
 *     semaphore interrupt as the doorbell) to the Cortex-M7, instead of RS-232
 *     or UDP. The M7 is the gateway: it relays this link to the GUI over
 *     Ethernet (cm7/main.cpp), so to the GUI it is the controller.
 *
 * The control loop has this core to itself; the network and the tools run on
 * the M7. This core's thread statistics (ThreadMonitor) go to the M7 over the
 * link, and on to dmq-thread as node "Controller". This core has no console:
 * printf() output goes into a ring in SRAM4 that the M7 prints, each line
 * marked [M4], and a fault is recorded there too. A fault halts this core;
 * IWDG2 then resets the chip, and the M7 prints the fault record at startup.
 */

#include "delegate-mq/DelegateMQ.h"
#include "delegate-mq/extras/databus/LinkNode.h"
#include "delegate-mq/extras/util/LogSinks.h"
#include "delegate-mq/extras/util/ThreadMonitor.h"
#include "delegate-mq/extras/util/ThreadMonitorSer.h"
#include "pump/PumpController.h"
#include "pump/LinkErrorReporter.h"
#include "util/Topology.h"
#include "H755Board.h"
#include "Shared.h"
#include "Iwdg.h"
#include "delegate-mq/port/transport/shm-ring/Stm32HsemSignal.h"
#include "stm32h7xx_hal.h"
#include "FreeRTOS.h"
#include "task.h"
#include "timers.h"
#include "semphr.h"
#include <cstdio>
#include <cstring>

/// Record a fault for the M7 and stop (defined below)
extern "C" [[noreturn]] void M4RecordFault(const char* file, unsigned line);

using namespace pumptron;
using ControllerLink = dmq::databus::LinkNode<h755::ShmTransport>;

namespace {

constexpr uint32_t STARTUP_STACK_WORDS = 1024;
constexpr uint32_t LINK_RX_STACK_WORDS = 1536;
constexpr uint32_t ATTACH_POLL_MS = 10;

dmq::transport::Stm32HsemSignal s_signal(h755::HSEM_DOORBELL_M4, h755::HSEM_DOORBELL_M7);
ControllerLink* s_link = nullptr;

void LinkRxTask(void*)
{
    // Each Poll() sleeps on the doorbell until the M7 sends (up to the
    // transport's receive timeout)
    for (;;) {
        if (s_link->Poll(1) < 0)
            vTaskDelay(pdMS_TO_TICKS(10));
    }
}

void StartupTask(void*)
{
    // Built here, in a task: dmq::os::Thread and the link need the scheduler
    static board::H755Board board;
    static pump::PumpController pumpController(board);
    static ControllerLink link;
    s_link = &link;

    // DataBus + link errors -> LINK_DEGRADED alarm / status resync
    static pump::LinkErrorReporter errorReporter(link, pumpController);
    errorReporter.WatchSendDropped(link.OnSendDropped);

    // The M7 opens side A once its scheduler runs; until then the shared
    // block isn't initialized and Create() fails
    s_signal.Start();
    while (link.GetTransport().Create(h755::GetShared().block, h755::ShmTransport::Side::B, &s_signal) != 0)
        vTaskDelay(pdMS_TO_TICKS(ATTACH_POLL_MS));

    // The pump before the link: Start() returns once it subscribes, so no
    // command from the gateway arrives with no subscriber
    pumpController.GetThread().SetThreadPriority(PRIORITY_PUMP);
    if (!pumpController.Start(WATCHDOG_TIMEOUT))
        M4RecordFault("pump controller did not start", 0);

    ConfigureControllerLink(link);
    pumpController.Serve(link.Services());   // request/reply: GetStatus
    link.GetSendThread().SetThreadPriority(PRIORITY_LINK);
    // This core's thread statistics, to the M7, which passes them on to
    // dmq-thread (it has the network; this core doesn't)
    static dmq::util::ThreadStatsPacketSerializer threadStatsSer;
    link.Send<dmq::util::ThreadStatsPacket>(h755::M4_THREAD_STATS_TOPIC, h755::RID_M4_THREAD_STATS,
                                            threadStatsSer, dmq::databus::Reliability::UNRELIABLE);
    // The link's own heartbeat, as on every other link: up/down to errorReporter
    // here, and to the gateway's alarm on the M7
    link.SetHeartbeat(HEARTBEAT_PERIOD, HEARTBEAT_TIMEOUT);
    if (!link.Start("Gateway", ControllerLink::RecvMode::EXTERNAL_POLL, WATCHDOG_TIMEOUT))
        M4RecordFault("link to the gateway did not start", 0);
    BaseType_t created = xTaskCreate(LinkRxTask, "LinkRx", LINK_RX_STACK_WORDS, nullptr, PRIORITY_LINK, nullptr);
    configASSERT(created == pdPASS);

    dmq::util::ThreadMonitor::Register(&pumpController.GetThread());
    dmq::util::ThreadMonitor::Register(&link.GetSendThread());
    dmq::util::ThreadMonitor::Enable(h755::M4_THREAD_STATS_TOPIC);

    printf("Pumptron controller (%s) running, linked to the Cortex-M7\n", board.Name());

    // Started last, as on the F4: from here on, if this loop stops (hung,
    // starved, or the core halted on a fault), IWDG2 resets the chip
    h755::IwdgStart(IWDG2);
    for (;;) {
        dmq::os::Thread::WatchdogCheckAll();
        h755::IwdgRefresh(IWDG2);
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

void SysTimerCallback(TimerHandle_t)
{
    dmq::util::Timer::ProcessTimers();
}

/// LD3 (red) and LD2 (yellow) blink together: this core stopped. Their pins
/// the M7 set up before this core ran (cm7/system.c).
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

} // namespace

namespace {
StaticSemaphore_t s_consoleMutexBuf;
SemaphoreHandle_t s_consoleMutex = nullptr;

/// An ordinary task, free to block: not an interrupt, interrupts not masked
bool InBlockingTaskContext()
{
    return __get_IPSR() == 0 && __get_PRIMASK() == 0 && __get_BASEPRI() == 0 &&
           xTaskGetSchedulerState() == taskSCHEDULER_RUNNING;
}
}

/// printf()'s output (common/syscalls.c): into the console ring for the M7.
/// This ring has one producer, so the writers take turns here: not only
/// printf() (Pumptron's Logger), but fflush() too (DMQ_LOG's StdioSink),
/// outside the Logger's lock. A fault writes with interrupts off, unlocked.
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
        r.dropped.store(r.dropped.load(std::memory_order_relaxed) + (len - n), std::memory_order_relaxed);
    if (lock)
        xSemaphoreGive(s_consoleMutex);
    return len;
}

/// Record a fault where the M7 looks for it (h755::Shared::m4Fault), then
/// blink. From any context.
extern "C" [[noreturn]] void M4RecordFault(const char* file, unsigned line)
{
    __disable_irq();
    // A fault while recording one (GetShared() itself asserts): stop
    static volatile bool s_faulting = false;
    if (s_faulting)
        for (;;) {}
    s_faulting = true;

    h755::M4Fault& f = h755::GetShared().m4Fault;
    const size_t n = file ? strnlen(file, sizeof f.file - 1) : 0;
    if (n > 0)
        memcpy(f.file, file, n);
    f.file[n] = '\0';
    f.line = line;
    __DSB();
    f.magic = h755::M4Fault::FAULT_MAGIC;
    __DSB();
    BlinkFault();
}

// HSEM doorbell interrupt forwarding (CM4 uses HSEM2_IRQHandler)
extern "C" void HAL_HSEM_FreeCallback(uint32_t SemMask) { s_signal.OnFreeFromIsr(SemMask); }
extern "C" void HSEM2_IRQHandler(void) { HAL_HSEM_IRQHandler(); }

// DelegateMQ's fault entry points (DMQ_CUSTOM_FAULT_HANDLER)
namespace dmq::util {
DMQ_NORETURN void FaultHandler(const char* file, unsigned short line) { M4RecordFault(file, line); }
void InstallCrashHandlers() {}
}
extern "C" DMQ_NORETURN void FaultHandler(const char* file, unsigned short line) { M4RecordFault(file, line); }
extern "C" DMQ_NORETURN void WatchdogHandler(const char* threadName) { M4RecordFault(threadName, 0); }
extern "C" void InstallCrashHandlers() {}

extern "C" void ControllerMain(void)
{
    s_consoleMutex = xSemaphoreCreateMutexStatic(&s_consoleMutexBuf);
    Logger_Init();
    dmq::SetLogHandler(&dmq::log::StdioSink);

    TimerHandle_t sysTimer = xTimerCreate("SysTimer",
        pdMS_TO_TICKS(std::chrono::duration_cast<std::chrono::milliseconds>(TIMER_TICK_PERIOD).count()),
        pdTRUE, nullptr, SysTimerCallback);
    configASSERT(sysTimer && xTimerStart(sysTimer, 0) == pdPASS);

    BaseType_t created = xTaskCreate(StartupTask, "Startup", STARTUP_STACK_WORDS, nullptr,
                                     configMAX_PRIORITIES - 1, nullptr);
    configASSERT(created == pdPASS);
    vTaskStartScheduler();
    M4RecordFault("vTaskStartScheduler() returned", 0);
}
