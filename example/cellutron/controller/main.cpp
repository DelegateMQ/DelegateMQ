/**
 * @file controller/main.cpp
 * @brief Controller CPU — Process Sequencing & Hardware Control
 * 
 * The Controller is the "brain" of the instrument. It runs on FreeRTOS 
 * (Win32 Sim) and is responsible for:
 * 1. Orchestrating the high-level cell processing sequence (CellProcess SM).
 * 2. Executing atomic hardware actions (PumpProcess SM).
 * 3. Providing real-time setpoints to the centrifuge and actuators.
 * 4. Publishing system status and hardware feedback to the DataBus.
 */

#include "delegate-mq/DelegateMQ.h"
#include "util/Logger.h"
#include "system/System.h"
#include "delegate-mq/extras/util/NetworkConnect.h"
#include <cstdio>
#ifndef _WIN32
#include <unistd.h>
#endif

#include "FreeRTOS.h"
#include "task.h"
#include "timers.h"
#include <new>

// ---------------------------------------------------------------------------
// Heap: redirect C++ dynamic allocation through the FreeRTOS heap.
// pvPortMalloc/vPortFree use taskENTER_CRITICAL, which prevents FreeRTOS from
// preempting a task mid-allocation. This eliminates the Win32 CRT heap
// CRITICAL_SECTION contention that causes deadlocks between FreeRTOS tasks.
// ---------------------------------------------------------------------------
void* operator new  (size_t n)                         { void* p = pvPortMalloc(n); configASSERT(p); return p; }
void* operator new[](size_t n)                         { void* p = pvPortMalloc(n); configASSERT(p); return p; }
void* operator new  (size_t n, const std::nothrow_t&) noexcept { return pvPortMalloc(n); }
void* operator new[](size_t n, const std::nothrow_t&) noexcept { return pvPortMalloc(n); }
void  operator delete  (void* p)               noexcept { vPortFree(p); }
void  operator delete[](void* p)               noexcept { vPortFree(p); }
void  operator delete  (void* p, size_t)       noexcept { vPortFree(p); }
void  operator delete[](void* p, size_t)       noexcept { vPortFree(p); }

using namespace dmq;
using namespace dmq::os;
using namespace dmq::util;
using namespace cellutron;

// ---------------------------------------------------------------------------
// Heap initialisation
// ---------------------------------------------------------------------------
#define mainREGION_1_SIZE   (256 * 1024)
#define mainREGION_2_SIZE   (128 * 1024)
#define mainREGION_3_SIZE   (128 * 1024)

alignas(16) static uint8_t ucHeap1[mainREGION_1_SIZE];
alignas(16) static uint8_t ucHeap2[mainREGION_2_SIZE];
alignas(16) static uint8_t ucHeap3[mainREGION_3_SIZE];

static void prvInitialiseHeap(void) {
    const HeapRegion_t xHeapRegions[] = {
        { ucHeap1, sizeof(ucHeap1) },
        { ucHeap2, sizeof(ucHeap2) },
        { ucHeap3, sizeof(ucHeap3) },
        { NULL,    0               }
    };
    vPortDefineHeapRegions(xHeapRegions);
}

// ---------------------------------------------------------------------------
// FreeRTOS hooks
// ---------------------------------------------------------------------------
extern "C" void vApplicationIdleHook(void) { 
#if defined(_WIN32) || defined(_WIN64)
    Sleep(1); 
#elif defined(__unix__) || defined(__linux__) || defined(__APPLE__)
    usleep(1000);
#endif
}
extern "C" void vApplicationTickHook(void) {}
extern "C" void vApplicationMallocFailedHook(void) { printf("FreeRTOS: Malloc Failed!\n"); DMQ_ASSERT(); }
extern "C" void vApplicationStackOverflowHook(TaskHandle_t xTask, char* pcTaskName) {
    printf("FreeRTOS: STACK OVERFLOW in task '%s'!\n", pcTaskName);
    DMQ_ASSERT();
}
extern "C" void vApplicationDaemonTaskStartupHook(void) {}
extern "C" void vAssertCalled(unsigned long ulLine, const char* const pcFileName) {
    printf("FreeRTOS: DMQ_ASSERT FAIL at %s:%lu\n", pcFileName, ulLine);
    DMQ_ASSERT();
}
extern "C" void vApplicationGetIdleTaskMemory(StaticTask_t** p, StackType_t** s, configSTACK_DEPTH_TYPE* sz) {
    static StaticTask_t x; static StackType_t st[configMINIMAL_STACK_SIZE];
    *p = &x; *s = st; *sz = configMINIMAL_STACK_SIZE;
}
extern "C" void vApplicationGetTimerTaskMemory(StaticTask_t** p, StackType_t** s, configSTACK_DEPTH_TYPE* sz) {
    static StaticTask_t x; static StackType_t st[configTIMER_TASK_STACK_DEPTH];
    *p = &x; *s = st; *sz = configTIMER_TASK_STACK_DEPTH;
}

// ---------------------------------------------------------------------------
// Tasks
// ---------------------------------------------------------------------------

static void OnUnhandledTopic(const dmq::xstring& topic) {
    // The raw sensor readings (hw/sensor/...) have no subscriber by design:
    // they are published for dmq-spy and PlotJuggler, which see them through
    // this node's SpyReporter
    if (topic.rfind("hw/sensor/", 0) == 0)
        return;
    DMQ_LOG_WRN("Controller", "unhandled topic: %s", topic.c_str());
}

static void OnDmqError(const dmq::ErrorEvent& e) {
    if (e.source == dmq::ErrorSource::TIMER &&
        e.code == static_cast<int>(dmq::TimerError::FELL_BEHIND) &&
        e.aux != 1 && (e.aux % 100) != 0)
        return;

    DMQ_LOG_ERR("DmqErr", "[Controller] %s code=%d aux=%d id=%u seq=%u name=%s",
                dmq::ErrorSourceName(e.source), e.code, e.aux,
                static_cast<unsigned>(e.id), static_cast<unsigned>(e.seq),
                e.name ? e.name : "");
}

static void vControllerTask(void* /*pvParams*/) {
    dmq::SetErrorHandler(&OnDmqError);
    cellutron::System::GetInstance().Initialize();

    // Catch unhandled topics (sent but no subscribers)
    static auto unhandledConn = dmq::databus::DataBus::SubscribeUnhandled(dmq::MakeDelegate(&OnUnhandledTopic));

    // The system runs on its own threads from here; this task only idles.
    for (;;) {
        Thread::Sleep(std::chrono::seconds(1));
    }
}

static void vWatchdogTask(void* /*pvParams*/) {
    for (;;) {
        Thread::WatchdogCheckAll();

        static int count = 0;
        if (++count >= 50) { // Every 5 seconds
            printf("FreeRTOS Controller Heap: %u bytes free\n", (unsigned int)xPortGetFreeHeapSize());
            count = 0;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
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

int main(void) {
#if defined(_WIN32)
    KeepFullSpeedInBackground();
#endif
    ::InstallCrashHandlers();
    Logger_Init();
    prvInitialiseHeap();
    static dmq::util::NetworkContext networkContext;
    printf("Cellutron Controller Processor starting (FreeRTOS Simulator)...\n");

    TimerHandle_t sysTimer = xTimerCreate("SysTimer", pdMS_TO_TICKS(10), pdTRUE, NULL, [](TimerHandle_t) { dmq::util::Timer::ProcessTimers(); });
    if (sysTimer == NULL || xTimerStart(sysTimer, 0) != pdPASS) {
        printf("FreeRTOS: failed to start SysTimer\n");
        DMQ_ASSERT();
    }

    if (xTaskCreate(vControllerTask, "Controller", 4096, NULL, 6, NULL) != pdPASS ||
        xTaskCreate(vWatchdogTask, "Watchdog", 4096, NULL, configMAX_PRIORITIES - 1, NULL) != pdPASS) {
        printf("FreeRTOS: failed to create the Controller or Watchdog task\n");
        DMQ_ASSERT();
    }

    vTaskStartScheduler();
    for (;;);
}
