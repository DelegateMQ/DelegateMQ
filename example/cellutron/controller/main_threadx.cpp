/**
 * @file controller/main_threadx.cpp
 * @brief Controller CPU — Process Sequencing & Hardware Control (ThreadX build)
 *
 * ThreadX equivalent of main.cpp. Everything below this file -- Process.h,
 * System.h, Actuators, Sensors, the state machines -- is untouched and
 * identical to the FreeRTOS build; only the kernel init/task-creation glue
 * here differs. See main.cpp for the FreeRTOS version of this same glue.
 */

#include "delegate-mq/DelegateMQ.h"
#include "system/System.h"
#include "delegate-mq/extras/util/NetworkConnect.h"
#include "tx_api.h"
#include <cstdio>

using namespace dmq;
using namespace dmq::os;
using namespace dmq::util;
using namespace cellutron;

// ThreadX's default tick rate is TX_TIMER_TICKS_PER_SECOND (100 Hz == 10ms/tick).
#define TX_MS_TO_TICKS(ms) ((ms) / (1000UL / TX_TIMER_TICKS_PER_SECOND))

#define CONTROLLER_STACK_SIZE 65536
#define TIMER_STACK_SIZE      16384
#define WATCHDOG_STACK_SIZE   16384

static TX_TIMER g_sysTimer;
static TX_SEMAPHORE g_timerTick;
static TX_THREAD g_timerThread;
static UCHAR g_timerStack[TIMER_STACK_SIZE];
static TX_THREAD g_controllerThread;
static TX_THREAD g_watchdogThread;
static UCHAR g_controllerStack[CONTROLLER_STACK_SIZE];
static UCHAR g_watchdogStack[WATCHDOG_STACK_SIZE];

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

static void ControllerThreadEntry(ULONG) {
    dmq::SetErrorHandler(&OnDmqError);
    cellutron::System::GetInstance().Initialize();

    // Catch unhandled topics (sent but no subscribers)
    static auto unhandledConn = dmq::databus::DataBus::SubscribeUnhandled(dmq::MakeDelegate(&OnUnhandledTopic));

    // The system runs on its own threads from here; this task only idles.
    for (;;) {
        Thread::Sleep(std::chrono::seconds(1));
    }
}

static void WatchdogThreadEntry(ULONG) {
    for (;;) {
        Thread::WatchdogCheckAll();
        tx_thread_sleep(TX_MS_TO_TICKS(100));
    }
}

// ThreadX timer callbacks don't run in thread context, and Timer::ProcessTimers()
// takes OS mutexes (tx_mutex_get() returns TX_CALLER_ERROR there) and posts to
// thread queues. The callback only signals; TimerThreadEntry() does the work.
static void SysTimerCallback(ULONG) {
    tx_semaphore_ceiling_put(&g_timerTick, 1);
}

static void TimerThreadEntry(ULONG) {
    for (;;) {
        tx_semaphore_get(&g_timerTick, TX_WAIT_FOREVER);
        dmq::util::Timer::ProcessTimers();
    }
}

// A kernel object that fails to create leaves the node without a thread or
// its timers: stop here rather than run half-built.
static void CheckCreated(UINT status, const char* what) {
    if (status != TX_SUCCESS) {
        printf("ThreadX: failed to create %s (status %u)\n", what, static_cast<unsigned>(status));
        DMQ_ASSERT();
    }
}

// ---------------------------------------------------------------------------
// ThreadX kernel entry — tx_kernel_enter() calls this once, before scheduling
// starts, to create all initial ThreadX objects.
// ---------------------------------------------------------------------------
extern "C" void tx_application_define(void* /*first_unused_memory*/) {
    ::InstallCrashHandlers();
    static dmq::util::NetworkContext networkContext;
    printf("Cellutron Controller Processor starting (ThreadX Simulator)...\n");

    // Priority 0 = highest urgency on ThreadX; matches the FreeRTOS build's
    // top-priority Controller/Watchdog tasks. See Constants.h for the app
    // subsystem threads' (System/Hardware/Network) priority mapping.
    CheckCreated(tx_thread_create(&g_controllerThread, const_cast<CHAR*>("Controller"), ControllerThreadEntry, 0,
                      g_controllerStack, CONTROLLER_STACK_SIZE, 0, 0, TX_NO_TIME_SLICE, TX_AUTO_START), "Controller");

    CheckCreated(tx_thread_create(&g_watchdogThread, const_cast<CHAR*>("Watchdog"), WatchdogThreadEntry, 0,
                      g_watchdogStack, WATCHDOG_STACK_SIZE, 0, 0, TX_NO_TIME_SLICE, TX_AUTO_START), "Watchdog");

    // Periodic software timer wakes TimerThreadEntry(), which runs DelegateMQ's
    // Timer::ProcessTimers(). Priority 1: above the application's dmq threads
    // (0 is ThreadX's own timer thread). 1 tick == 10ms at the default
    // TX_TIMER_TICKS_PER_SECOND (100Hz).
    CheckCreated(tx_semaphore_create(&g_timerTick, const_cast<CHAR*>("TimerTick"), 0), "TimerTick");
    CheckCreated(tx_thread_create(&g_timerThread, const_cast<CHAR*>("Timer"), TimerThreadEntry, 0,
                      g_timerStack, TIMER_STACK_SIZE, 1, 1, TX_NO_TIME_SLICE, TX_AUTO_START), "Timer");
    CheckCreated(tx_timer_create(&g_sysTimer, const_cast<CHAR*>("SysTimer"), SysTimerCallback, 0, 1, 1, TX_AUTO_ACTIVATE), "SysTimer");
}

int main(void) {
    printf("--- Starting ThreadX Kernel (Linux simulation) ---\n");

    /* Never returns. */
    tx_kernel_enter();

    return 0;
}
