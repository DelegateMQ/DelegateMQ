/**
 * @file controller/platform/sim/main.cpp
 * @brief Pumptron controller -- FreeRTOS simulator target (Windows/Linux).
 *
 * Runs the exact same PumpController as the STM32F4 target, on the FreeRTOS
 * Win32/POSIX simulator port, with two substitutions made here and nowhere
 * else:
 *   - SimBoard instead of F4Board (no real sensors/LEDs)
 *   - NetworkNode<UDP> instead of LinkNode<Stm32UartTransport>
 *
 * Start the GUI with `--udp` to talk to this process.
 */

#include "delegate-mq/DelegateMQ.h"
#include "delegate-mq/extras/util/LogSinks.h"
#include "delegate-mq/extras/util/NetworkConnect.h"
#include "delegate-mq/extras/databus/NetworkNode.h"
#include "pump/PumpController.h"
#include "pump/LinkErrorReporter.h"
#include "util/Topology.h"
#include "SimBoard.h"
#include <cstdio>
#include <new>
#ifndef _WIN32
#include <unistd.h>
#endif

#include "FreeRTOS.h"
#include "task.h"
#include "timers.h"

#if defined(_WIN32)
    #include "delegate-mq/port/transport/win32-udp/Win32UdpTransport.h"
    using UdpLink = dmq::databus::NetworkNode<dmq::transport::Win32UdpTransport>;
#else
    #include "delegate-mq/port/transport/linux-udp/LinuxUdpTransport.h"
    using UdpLink = dmq::databus::NetworkNode<dmq::transport::LinuxUdpTransport>;
#endif

// ---------------------------------------------------------------------------
// Heap: route C++ allocation through the FreeRTOS heap so tasks are never
// preempted while holding the host CRT heap lock (see Cellutron's controller).
// ---------------------------------------------------------------------------
void* operator new  (size_t n)                                 { void* p = pvPortMalloc(n); configASSERT(p); return p; }
void* operator new[](size_t n)                                 { void* p = pvPortMalloc(n); configASSERT(p); return p; }
void* operator new  (size_t n, const std::nothrow_t&) noexcept { return pvPortMalloc(n); }
void* operator new[](size_t n, const std::nothrow_t&) noexcept { return pvPortMalloc(n); }
void  operator delete  (void* p)                       noexcept { vPortFree(p); }
void  operator delete[](void* p)                       noexcept { vPortFree(p); }
void  operator delete  (void* p, size_t)               noexcept { vPortFree(p); }
void  operator delete[](void* p, size_t)               noexcept { vPortFree(p); }

using namespace pumptron;

alignas(16) static uint8_t ucHeap[512 * 1024];

static void InitialiseHeap()
{
    const HeapRegion_t regions[] = {
        { ucHeap, sizeof(ucHeap) },
        { nullptr, 0 }
    };
    vPortDefineHeapRegions(regions);
}

// ---------------------------------------------------------------------------
// FreeRTOS hooks
// ---------------------------------------------------------------------------
extern "C" void vApplicationIdleHook(void) {
#if defined(_WIN32)
    Sleep(1);
#else
    usleep(1000);
#endif
}
extern "C" void vApplicationTickHook(void) {}
extern "C" void vApplicationDaemonTaskStartupHook(void) {}
extern "C" void vApplicationMallocFailedHook(void) { printf("FreeRTOS: malloc failed!\n"); DMQ_ASSERT(); }
extern "C" void vApplicationStackOverflowHook(TaskHandle_t, char* pcTaskName) {
    printf("FreeRTOS: stack overflow in task '%s'\n", pcTaskName);
    DMQ_ASSERT();
}
extern "C" void vAssertCalled(unsigned long ulLine, const char* const pcFileName) {
    printf("FreeRTOS: assert at %s:%lu\n", pcFileName, ulLine);
    DMQ_ASSERT();
}
extern "C" void vApplicationGetIdleTaskMemory(StaticTask_t** tcb, StackType_t** stack, configSTACK_DEPTH_TYPE* size) {
    static StaticTask_t t; static StackType_t s[configMINIMAL_STACK_SIZE];
    *tcb = &t; *stack = s; *size = configMINIMAL_STACK_SIZE;
}
extern "C" void vApplicationGetTimerTaskMemory(StaticTask_t** tcb, StackType_t** stack, configSTACK_DEPTH_TYPE* size) {
    static StaticTask_t t; static StackType_t s[configTIMER_TASK_STACK_DEPTH];
    *tcb = &t; *stack = s; *size = configTIMER_TASK_STACK_DEPTH;
}

// ---------------------------------------------------------------------------
// Application
// ---------------------------------------------------------------------------
static board::SimBoard s_board;
static pump::PumpController* s_pump = nullptr;
static UdpLink* s_link = nullptr;

static void MainTask(void*)
{
    // Objects that own dmq::os::Thread must be constructed after the scheduler starts.
    static pump::PumpController pumpController(s_board);
    static UdpLink link;
    s_pump = &pumpController;
    s_link = &link;

    // DataBus + link errors -> LINK_DEGRADED alarm / status resync.
    static pump::LinkErrorReporter errorReporter(link, pumpController);

    // The pump before the link: Start() returns once it subscribes, so no
    // command from an already-running GUI arrives with no subscriber
    pumpController.GetThread().SetThreadPriority(PRIORITY_PUMP);
    if (!pumpController.Start(WATCHDOG_TIMEOUT)) {
        DMQ_LOG_ERR("Controller", "could not start the pump controller");
        DMQ_ASSERT();
    }

    ConfigureControllerLink(link);
    pumpController.Serve(link.Services());   // request/reply: GetStatus
    link.SetHeartbeat(HEARTBEAT_PERIOD, HEARTBEAT_TIMEOUT);   // GUI up/down -> errorReporter
    if (!link.Start("Controller", CONTROLLER_UDP_PORT)) {
        DMQ_LOG_ERR("Controller", "could not open UDP port %u", CONTROLLER_UDP_PORT);
        DMQ_ASSERT();
    }
    if (!link.AddPeer("GUI", "127.0.0.1", GUI_UDP_PORT)) {
        DMQ_LOG_ERR("Controller", "could not add GUI peer on UDP %u", GUI_UDP_PORT);
        DMQ_ASSERT();
    }

    printf("Pumptron controller (FreeRTOS simulator) listening on UDP %u, GUI at %u\n",
           CONTROLLER_UDP_PORT, GUI_UDP_PORT);

    for (;;) {
        dmq::os::Thread::WatchdogCheckAll();
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

#if defined(_WIN32)
// Windows 11 ignores timeBeginPeriod() for a process whose windows are hidden
// behind others or minimized. The FreeRTOS Win32 port's tick thread then
// sleeps ~15.6 ms per 1 ms tick, so the simulated clock runs ~15x slow until
// the console comes back to the front. Opt out of that, and of EcoQoS.
static void KeepFullSpeedInBackground()
{
#if defined(PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION)
    PROCESS_POWER_THROTTLING_STATE state = {};
    state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED |
                        PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
    state.StateMask = 0;    // 0 = never throttle
    // Looked up at run time: not declared below _WIN32_WINNT 0x0602, absent on Windows 7.
    using SetProcInfoFn = BOOL (WINAPI*)(HANDLE, PROCESS_INFORMATION_CLASS, LPVOID, DWORD);
    auto setProcInfo = reinterpret_cast<SetProcInfoFn>(
        GetProcAddress(GetModuleHandleA("kernel32.dll"), "SetProcessInformation"));
    if (setProcInfo)
        setProcInfo(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state));
#endif
}
#endif

int main()
{
#if defined(_WIN32)
    KeepFullSpeedInBackground();
#endif
    ::InstallCrashHandlers();
    InitialiseHeap();
    Logger_Init();
    // DMQ_LOG_* lines (the pump, the link, the library) to the console
    dmq::SetLogHandler(&dmq::log::StdioSink);
    static dmq::util::NetworkContext networkContext;
    printf("Pumptron controller starting (FreeRTOS simulator)...\n");

    TimerHandle_t sysTimer = xTimerCreate("SysTimer",
        pdMS_TO_TICKS(std::chrono::duration_cast<std::chrono::milliseconds>(TIMER_TICK_PERIOD).count()),
        pdTRUE, nullptr, [](TimerHandle_t) { dmq::util::Timer::ProcessTimers(); });
    if (!sysTimer || xTimerStart(sysTimer, 0) != pdPASS) {
        printf("FreeRTOS: could not start the system timer\n");
        DMQ_ASSERT();
    }

    if (xTaskCreate(MainTask, "Main", 4096, nullptr, configMAX_PRIORITIES - 1, nullptr) != pdPASS) {
        printf("FreeRTOS: could not create the main task\n");
        DMQ_ASSERT();
    }

    vTaskStartScheduler();
    for (;;);
}

