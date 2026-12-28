/// @file main_delegate.cpp
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief DelegateMQ feature demo running on Zephyr (native_sim simulation port).
///
/// Identical test suite to os/freertos/os/threadx -- same delegate,
/// Signal, ScopedConnection, Thread, and Timer usage -- to show that the
/// application code is identical across RTOS ports; only DMQ_THREAD changes.
/// Unlike those two, Zephyr needs no separate main.c/tx_application_define()
/// entry shim: Zephyr calls this file's main() directly on its own
/// automatically-created main thread once the kernel is up.

#include "delegate-mq/DelegateMQ.h"
#include <zephyr/kernel.h>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <atomic>

using namespace dmq;
using namespace dmq::os;
using namespace dmq::util;

// The portable tests every OS port sample runs (test/portable/PortableTests.h)
#include "PortableTests.h"

// Test consumer threads run below this sample's main thread
// (CONFIG_MAIN_THREAD_PRIORITY 0; Zephyr: lower number = higher priority),
// so posting never preempts it.
static PortableTests::Options TestOptions()
{
    PortableTests::Options options;
    // native_sim runs threads on host stacks; a CPU target (mps2/an385 on
    // QEMU) runs them on the stacks Zephyr reports
    options.realStacks = !IS_ENABLED(CONFIG_ARCH_POSIX);
    // native_sim's time advances only while the CPU idles
    options.highResClock = !IS_ENABLED(CONFIG_ARCH_POSIX);
    // One core and a priority scheduler: the more urgent band runs first
    options.priorityOrder = true;
    return options;
}

// --------------------------------------------------------------------------
// ZEPHYR CONFIGURATION & HELPERS
// --------------------------------------------------------------------------
// k_timer expiry runs in ISR context, and Timer::ProcessTimers() takes OS
// mutexes, so the handler only signals; TimerThreadEntry() does the processing.
K_SEM_DEFINE(g_timerTick, 0, 1);

static void SystemTimerHandler(struct k_timer* /*timer*/) {
    k_sem_give(&g_timerTick);
}
K_TIMER_DEFINE(g_systemTimer, SystemTimerHandler, nullptr);

// Highest-priority application thread: processes all delegate-based timers.
static void TimerThreadEntry(void*, void*, void*) {
    while (true) {
        k_sem_take(&g_timerTick, K_FOREVER);
        Timer::ProcessTimers();
    }
}
K_THREAD_DEFINE(g_timerThread, 8192, TimerThreadEntry, nullptr, nullptr, nullptr,
                K_HIGHEST_APPLICATION_THREAD_PRIO, 0, 0);

static const char* CurrentThreadName() {
    const char* name = k_thread_name_get(k_current_get());
    return (name && name[0]) ? name : "unnamed";
}

// --------------------------------------------------------------------------
// CALLBACK FUNCTIONS
// --------------------------------------------------------------------------
void FreeFunction(int val) {
    printf("  [Callback] FreeFunction: %d (Thread: %s)\n", val, CurrentThreadName());
}

class TestHandler {
public:
    void MemberFunc(int val) {
        printf("  [Callback] MemberFunc: %d (Thread: %s, Instance: %p)\n", val, CurrentThreadName(), (void*)this);
    }

    void OnTimerExpired() {
        printf("  [Callback] Timer Expired! (Thread: %s)\n", CurrentThreadName());
    }
};

// --------------------------------------------------------------------------
// TEST LOGIC
// --------------------------------------------------------------------------
// --------------------------------------------------------------------------
// APPLICATION STACK AND QUEUE MEMORY (Test 11)
// --------------------------------------------------------------------------
// A Zephyr stack needs K_THREAD_STACK_DEFINE() (alignment, guard)
static constexpr size_t STATIC_QUEUE = 16;
K_THREAD_STACK_DEFINE(s_staticStack, 4096);
alignas(void*) static uint8_t s_staticQueue[Thread::QueueMemSize(STATIC_QUEUE)];
static std::atomic<uint32_t> s_staticCalls{0};
static Thread* s_staticSelfExit = nullptr;
static void StaticTarget(int) { s_staticCalls++; }
static void StaticExitSelf() { s_staticSelfExit->ExitThread(); }

static void StaticSleep() { k_msleep(5); }

static bool WaitStaticCalls(uint32_t expect)
{
    for (int t = 0; t < 400 && s_staticCalls.load() < expect; t++)
        StaticSleep();
    return s_staticCalls.load() >= expect;
}

void ExecuteAllTests() {
    setvbuf(stdout, NULL, _IONBF, 0);
    k_sleep(K_MSEC(100));

    printf("\n=========================================\n");
    printf("   ZEPHYR DELEGATE SYSTEM ONLINE         \n");
    printf("=========================================\n");

    // --- TEST 1: Unicast Delegate ---
    printf("\n[Test 1] Unicast Delegate (Free Function):\n");
    UnicastDelegate<void(int)> unicast;
    unicast = MakeDelegate(FreeFunction);
    unicast(100);

    // --- TEST 2: Lambda Support ---
    printf("\n[Test 2] Unicast Delegate (Lambda):\n");
    int capture_value = 42;
    unicast = MakeDelegate(std::function<void(int)>([capture_value](int val) {
        printf("  [Callback] Lambda called! Capture: %d, Arg: %d\n", capture_value, val);
        }));
    unicast(200);

    // --- TEST 3: Multicast Delegate ---
    printf("\n[Test 3] Multicast Delegate (Broadcast):\n");
    MulticastDelegate<void(int)> multicast;
    TestHandler handler;

    multicast += MakeDelegate(FreeFunction);
    multicast += MakeDelegate(&handler, &TestHandler::MemberFunc);

    multicast += MakeDelegate(std::function<void(int)>([](int val) {
        printf("  [Callback] Multicast Lambda called! Val: %d\n", val);
        }));

    printf("Firing all 3 targets...\n");
    multicast(300);

    // --- TEST 4: Removal ---
    printf("\n[Test 4] Removing a Delegate:\n");
    multicast -= MakeDelegate(FreeFunction);
    printf("Firing remaining targets (Expected: 2)...\n");
    multicast(400);

    // --- TEST 5: Signals & Connections (RAII) ---
    printf("\n[Test 5] Signals & Scoped Connections:\n");
    Signal<void(int)> signal;

    {
        printf("  -> Creating ScopedConnection inside block...\n");
        ScopedConnection conn = signal.Connect(MakeDelegate(FreeFunction));

        printf("  -> Firing Signal (Expect Callback):\n");
        signal(500);

        printf("  -> Exiting block (ScopedConnection will destruct)...\n");
    }
    printf("  -> Firing Signal outside block (Expect NO Callback):\n");
    signal(600);

    // --- TEST 6: Thread-Safe Delegates ---
    printf("\n[Test 6] Thread-Safe Multicast (Mutex Protected):\n");
    MulticastDelegateSafe<void(int)> safeMulticast;
    safeMulticast += MakeDelegate(FreeFunction);

    printf("Firing Thread-Safe Delegate...\n");
    safeMulticast(700);

    // --- TEST 7: Async Delegates (Cross-Thread) ---
    printf("\n[Test 7] Async Delegate (Cross-Thread Dispatch):\n");

    // Create a worker thread (Active Object)
    // ExitThread() ends it when the test is done: don't rely on ~Thread()
    // (docs/APP-GUIDE.md).
    Thread workerThread("WorkerThread");
    if (workerThread.CreateThread()) {

        auto asyncDelegate = MakeDelegate(FreeFunction, workerThread);

        printf("  -> Dispatching to Worker Thread (Non-Blocking)...\n");
        asyncDelegate(800);

        k_sleep(K_MSEC(100));

        // Runs anything still queued (ExitPolicy::DRAIN), then joins the thread
        workerThread.ExitThread();
    }
    else {
        printf("  [Error] Failed to create WorkerThread!\n");
    }

    // --- TEST 8: Timers ---
    printf("\n[Test 8] Timer Delegate (One-Shot):\n");

    // NOTE: C++ Destructor ~Timer() MUST run to unregister from the global list!
    Timer myTimer;

    ScopedConnection timerConn = myTimer.OnExpired.Connect(MakeDelegate(&handler, &TestHandler::OnTimerExpired));

    printf("  -> Starting Timer (200ms delay)...\n");
    myTimer.Start(std::chrono::milliseconds(200), true); // true = one-shot, not periodic

    // Wait for timer
    k_sleep(K_MSEC(300));
    myTimer.Stop();

    // --- TEST 9: Cross-Thread Dispatch & FullPolicy Stress Tests ---
    printf("\n[Test 9] Cross-Thread Dispatch & FullPolicy Tests:\n");
    PortableTests::DelegateThreadsTests(TestOptions());

    // --- TEST 10: PacedDispatch & TimerDelegate Tests ---
    printf("\n[Test 10] PacedDispatch & TimerDelegate Tests:\n");
    PortableTests::TimerDelegateTests(TestOptions());

    // --- TEST 11: Application stack and queue memory (SetStackMem(), SetQueueMem()) ---
    // A thread on the application's memory: calls run, ExitThread()/
    // CreateThread() reuse it, a thread that exited itself is finished before
    // its memory is reused, and a destroyed thread's memory serves the next one.
    printf("\n[Test 11] Application stack and queue memory (SetStackMem(), SetQueueMem()):\n");
    {
        s_staticCalls = 0;
        {
            Thread worker("StaticWorker", STATIC_QUEUE);
            worker.SetStackMem(s_staticStack, K_THREAD_STACK_SIZEOF(s_staticStack));
            worker.SetQueueMem(s_staticQueue, sizeof(s_staticQueue));
            DMQ_ASSERT_TRUE(worker.GetStackSize() == K_THREAD_STACK_SIZEOF(s_staticStack));
            auto async = MakeDelegate(&StaticTarget, worker);
            auto asyncWait = MakeDelegate(+[](int v) { return v * 2; }, worker, WAIT_INFINITE);

            for (uint32_t cycle = 1; cycle <= 4; cycle++) {
                DMQ_ASSERT_TRUE(worker.CreateThread());
                for (int i = 0; i < 10; i++)
                    async(i);
                auto ret = asyncWait.AsyncInvoke(21);
                DMQ_ASSERT_TRUE(ret.has_value() && ret.value() == 42);
                DMQ_ASSERT_TRUE(WaitStaticCalls(cycle * 10));
                worker.ExitThread();
            }
            printf("  -> 4 create/exit cycles on one stack and queue: %u calls\n",
                   static_cast<unsigned>(s_staticCalls.load()));

            // Exits itself from its own callback: the next CreateThread()
            // finishes that exit before reusing the memory
            s_staticSelfExit = &worker;
            for (int cycle = 0; cycle < 3; cycle++) {
                DMQ_ASSERT_TRUE(worker.CreateThread());
                const uint32_t before = s_staticCalls.load();
                async(1);
                DMQ_ASSERT_TRUE(WaitStaticCalls(before + 1));
                MakeDelegate(&StaticExitSelf, worker)();
                for (int t = 0; t < 100 && worker.IsThreadCreated(); t++)
                    StaticSleep();
                DMQ_ASSERT_TRUE(!worker.IsThreadCreated());
            }
            printf("  -> 3 self-exits, each finished before the memory was reused\n");

            // SetStackMem() finishes the last self-exit too; nullptr goes back
            // to a heap stack
            worker.SetStackMem(nullptr, 0);
            DMQ_ASSERT_TRUE(worker.GetStackSize() == dmq::ZEPHYR_STACK_BYTES);
            worker.SetStackMem(s_staticStack, K_THREAD_STACK_SIZEOF(s_staticStack));
            worker.SetQueueMem(s_staticQueue, sizeof(s_staticQueue));
            DMQ_ASSERT_TRUE(worker.CreateThread());
            // Destroyed while running: the destructor exits it
        }

        // A destroyed thread's memory, reused by a new Thread
        for (int n = 0; n < 2; n++) {
            Thread worker("StaticReuse", STATIC_QUEUE);
            worker.SetStackMem(s_staticStack, K_THREAD_STACK_SIZEOF(s_staticStack));
            worker.SetQueueMem(s_staticQueue, sizeof(s_staticQueue));
            DMQ_ASSERT_TRUE(worker.CreateThread());
            const uint32_t before = s_staticCalls.load();
            MakeDelegate(&StaticTarget, worker)(1);
            DMQ_ASSERT_TRUE(WaitStaticCalls(before + 1));
        }
        printf("  -> 2 threads destroyed and their memory reused\n");
    }

    printf("\n=========================================\n");
    printf("           ALL TESTS PASSED              \n");
    printf("=========================================\n");

    // FUNCTION RETURN:
    // This closing brace '}' forces ~Timer(), ~Thread(), etc. to execute.
}

// --------------------------------------------------------------------------
// MAIN ENTRY POINT
// --------------------------------------------------------------------------
#if !defined(CONFIG_ARCH_POSIX)
extern "C" DMQ_NORETURN void QemuExit(int status);   // ../cmsis-rtos2/cortex_m_qemu.cpp
#endif

int main() {
    dmq::Init();

    // Periodic software timer wakes g_timerThread, which runs DelegateMQ's
    // Timer::ProcessTimers().
    k_timer_start(&g_systemTimer, K_MSEC(10), K_MSEC(10));

    ExecuteAllTests();

    // Zephyr has no kernel-level "stop scheduler" call, and native_sim runs
    // as an ordinary Linux process -- exit() tears down every thread in the
    // process (WorkerThread, everything) in one step, the same approach
    // os/freertos/os/threadx use. Returning from main() normally hits
    // a native_sim/posix-arch thread-table teardown edge case instead.
#if defined(CONFIG_ARCH_POSIX)
    exit(0);
#else
    // Cortex-M under QEMU: end QEMU with status 0 (a failed check faults
    // before here, and cortex_m_qemu.cpp ends it with a non-zero status)
    QemuExit(0);
#endif
}
