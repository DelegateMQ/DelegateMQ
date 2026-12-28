/// @file main.cpp
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief DelegateMQ feature demo running on NuttX's `sim` board (a native
/// host process, no cross-compiler or target hardware -- built the same way
/// `os/zephyr`/`os/cmsis-rtos2` verify their respective RTOS ports).
///
/// Identical test suite to os/zephyr/os/cmsis-rtos2 -- same delegate,
/// Signal, ScopedConnection, Thread, and Timer usage -- to show that the
/// application code is identical across RTOS ports; only DMQ_THREAD changes.
///
/// Zephyr/CMSIS-RTOS2 run Timer::ProcessTimers() on a high-priority thread
/// that a kernel timer wakes (the timer callback runs in ISR context, so it
/// only gives a semaphore). This sample needs no kernel timer: a dedicated
/// high-priority pthread calls ProcessTimers() every 10 ms, which avoids
/// pulling in NuttX's signal-based POSIX timer API.

#include "delegate-mq/DelegateMQ.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <functional>
#include <pthread.h>
#include <unistd.h>

using namespace dmq;
using namespace dmq::os;
using namespace dmq::util;

// The portable tests every OS port sample runs (test/portable/PortableTests.h)
#include "PortableTests.h"

// Test consumer threads run below the thread running the tests (SCHED_FIFO:
// higher number = higher priority), so posting never preempts it.
static PortableTests::Options TestOptions()
{
    PortableTests::Options options;
    // NuttX sim: CLOCK_MONOTONIC has tick resolution, and time stands still
    // while a thread spins
    options.highResClock = false;
    // One core and a priority scheduler: the more urgent band runs first
    options.priorityOrder = true;
    return options;
}

// --------------------------------------------------------------------------
// SYSTEM TIMER THREAD
// --------------------------------------------------------------------------
static std::atomic<bool> g_timerThreadExit{false};

static void* SystemTimerThread(void*)
{
    while (!g_timerThreadExit.load())
    {
        Timer::ProcessTimers();
        usleep(10000); // 10ms
    }
    return nullptr;
}

// Returns false if the thread could not be created (nothing to join then)
static bool StartSystemTimerThread(pthread_t* tid)
{
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setschedpolicy(&attr, SCHED_FIFO);
    struct sched_param sp;
    sp.sched_priority = 200; // higher than the default 100 so it preempts reliably
    pthread_attr_setschedparam(&attr, &sp);

    const int err = pthread_create(tid, &attr, SystemTimerThread, nullptr);
    pthread_attr_destroy(&attr);
    if (err != 0) {
        printf("[Error] SystemTimerThread pthread_create failed: %d\n", err);
        return false;
    }
    return true;
}

static const char* CurrentThreadName() {
    // NuttX threads created via dmq::os::Thread are named (pthread_setname_np
    // internally), but there's no portable pthread_getname_np result buffer
    // convention worth depending on here -- print the pthread_t handle
    // itself, which is enough to show cross-thread dispatch is really
    // happening (the callback runs somewhere other than the entry task).
    static thread_local char buf[32];
    snprintf(buf, sizeof(buf), "0x%lx", (unsigned long)pthread_self());
    return buf;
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
// The stack only: the queue is a POSIX message queue, from the kernel's pool
static constexpr size_t STATIC_QUEUE = 16;
alignas(16) static uint8_t s_staticStack[8192];
static std::atomic<uint32_t> s_staticCalls{0};
static Thread* s_staticSelfExit = nullptr;
static void StaticTarget(int) { s_staticCalls++; }
static void StaticExitSelf() { s_staticSelfExit->ExitThread(); }

static void StaticSleep() { usleep(5000); }

static bool WaitStaticCalls(uint32_t expect)
{
    for (int t = 0; t < 400 && s_staticCalls.load() < expect; t++)
        StaticSleep();
    return s_staticCalls.load() >= expect;
}

void ExecuteAllTests() {
    setvbuf(stdout, NULL, _IONBF, 0);
    usleep(100000);

    printf("\n=========================================\n");
    printf("   NUTTX DELEGATE SYSTEM ONLINE           \n");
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

    // --- TEST 6: Thread-Safe Multicast (Mutex Protected) ---
    printf("\n[Test 6] Thread-Safe Multicast (Mutex Protected):\n");
    MulticastDelegateSafe<void(int)> safeMulticast;
    safeMulticast += MakeDelegate(FreeFunction);

    printf("Firing Thread-Safe Delegate...\n");
    safeMulticast(700);

    // --- TEST 7: Async Delegate (Cross-Thread Dispatch) ---
    printf("\n[Test 7] Async Delegate (Cross-Thread Dispatch):\n");

    // ExitThread() ends it when the test is done: don't rely on ~Thread()
    // (docs/APP-GUIDE.md).
    Thread workerThread("WorkerThread");
    if (workerThread.CreateThread()) {

        auto asyncDelegate = MakeDelegate(FreeFunction, workerThread);

        printf("  -> Dispatching to Worker Thread (Non-Blocking)...\n");
        asyncDelegate(800);

        usleep(100000);

        // Runs anything still queued (ExitPolicy::DRAIN), then joins the thread
        workerThread.ExitThread();
    }
    else {
        printf("  [Error] Failed to create WorkerThread!\n");
    }

    // --- TEST 8: Timer Delegate (One-Shot) ---
    printf("\n[Test 8] Timer Delegate (One-Shot):\n");

    // NOTE: C++ Destructor ~Timer() MUST run to unregister from the global list!
    Timer myTimer;

    ScopedConnection timerConn = myTimer.OnExpired.Connect(MakeDelegate(&handler, &TestHandler::OnTimerExpired));

    printf("  -> Starting Timer (200ms delay)...\n");
    myTimer.Start(std::chrono::milliseconds(200), true); // true = one-shot, not periodic

    // Wait for timer
    usleep(300000);
    myTimer.Stop();

    // --- TEST 9: Cross-Thread Dispatch & FullPolicy Stress Tests ---
    printf("\n[Test 9] Cross-Thread Dispatch & FullPolicy Tests:\n");
    PortableTests::DelegateThreadsTests(TestOptions());

    // --- TEST 10: PacedDispatch & TimerDelegate Tests ---
    printf("\n[Test 10] PacedDispatch & TimerDelegate Tests:\n");
    PortableTests::TimerDelegateTests(TestOptions());

    // --- TEST 11: Application stack memory (SetStackMem()) ---
    // A thread on the application's memory: calls run, ExitThread()/
    // CreateThread() reuse it, a thread that exited itself is finished before
    // its memory is reused, and a destroyed thread's memory serves the next one.
    printf("\n[Test 11] Application stack memory (SetStackMem()):\n");
    {
        s_staticCalls = 0;
        {
            Thread worker("StaticWorker", STATIC_QUEUE);
            worker.SetStackMem(s_staticStack, sizeof(s_staticStack));
            DMQ_ASSERT_TRUE(worker.GetStackSize() == sizeof(s_staticStack));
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
            printf("  -> 4 create/exit cycles on one stack: %u calls\n",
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
            DMQ_ASSERT_TRUE(worker.GetStackSize() == dmq::NUTTX_STACK_BYTES);
            worker.SetStackMem(s_staticStack, sizeof(s_staticStack));
            DMQ_ASSERT_TRUE(worker.CreateThread());
            // Destroyed while running: the destructor exits it
        }

        // A destroyed thread's memory, reused by a new Thread
        for (int n = 0; n < 2; n++) {
            Thread worker("StaticReuse", STATIC_QUEUE);
            worker.SetStackMem(s_staticStack, sizeof(s_staticStack));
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
extern "C" int dmq_test_main(int argc, char *argv[])
{
    (void)argc;
    (void)argv;

    // Without the timer thread no Timer fires and the tests would hang: fail now
    pthread_t timerThread;
    if (!StartSystemTimerThread(&timerThread))
        exit(1);

    ExecuteAllTests();

    g_timerThreadExit.store(true);
    pthread_join(timerThread, nullptr);

    // exit() ends this task group (the init task and any thread still in it)
    // in one step. Unlike os/zephyr/os/cmsis-rtos2, it doesn't end the host
    // process: the NuttX sim keeps running, as a real target would.
    exit(0);
}
