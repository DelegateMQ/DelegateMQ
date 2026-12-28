/// @file main_delegate.cpp
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief DelegateMQ feature demo running on ThreadX (Linux/GNU simulation port).
///
/// Mirrors the os/freertos-bare-metal sample's test suite -- same delegate,
/// Signal, ScopedConnection, Thread, and Timer usage -- to show that the
/// application code is identical across RTOS ports; only DMQ_THREAD changes.

#include "delegate-mq/DelegateMQ.h"
#include "tx_api.h"
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <atomic>

using namespace dmq;
using namespace dmq::os;
using namespace dmq::util;

// The portable tests every OS port sample runs (test/portable/PortableTests.h)
#include "PortableTests.h"

// Test consumer threads run below this sample's main thread (priority 16;
// ThreadX: lower number = higher priority), so posting never preempts it.
//
// concurrentThreads = false: ThreadX's Linux/GNU simulation port deadlocks as
// soon as two DelegateMQ worker threads are alive at once, which the dispatch
// tests (FreeTests/MemberTests/MemberSpTests/FunctionTests, sharing two worker
// threads) and TimerDelegate_Equal_DifferentThread need, so they're skipped
// here. The FullPolicy tests create one thread at a time and pass.
//
// Believed to be a bug in the vendored ThreadX kernel, not in DelegateMQ.
// Root-caused with gdb on a hung run: the second worker thread's startup
// (_tx_thread_shell_entry -> _tx_thread_interrupt_disable ->
// _tx_thread_interrupt_control) blocks forever on ThreadX's internal
// _tx_linux_mutex (PTHREAD_MUTEX_RECURSIVE, so not simple self-nesting);
// something else in the kernel holds it and never releases it once two
// application threads are active in this timing pattern.
//
// Ruled out, each verified (the hang persisted after each):
//   - dmq::util::Timer / dmq::CriticalSection: the periodic system timer
//     stopped (tx_timer_deactivate) before the test, so ProcessTimers() never
//     ran during it.
//   - TX_LINUX_DEBUG_ENABLE (ThreadX's ports/linux/gnu/CMakeLists.txt turns it
//     on; it routes every TX_DISABLE through the same mutex): stripped via
//     -UTX_LINUX_DEBUG_ENABLE in src/delegate-mq/External.cmake (checked with
//     nm). Kept stripped anyway: a real latent bug in that tracer.
//   - Stack overflow: MAIN_THREAD_STACK_SIZE raised 8x (see below).
//   - Five progressively closer minimal repros in this file (two plain
//     threads; plus AsyncInvoke; plus a shared mutex in the callback; plus the
//     synchronous calls and a MulticastDelegateSafe container exactly as in
//     FreeTests(); delay 0) all succeeded. Only the real test sequence hangs.
//
// Next step for whoever picks this up: trace which kernel call site in
// ThreadX's common/src double-acquires or leaks _tx_linux_mutex under two
// concurrent threads, e.g. with breakpoints in tx_thread_interrupt_control.c.
static PortableTests::Options TestOptions()
{
    PortableTests::Options options;
    options.concurrentThreads = false;
    return options;
}

// --------------------------------------------------------------------------
// THREADX CONFIGURATION & HELPERS
// --------------------------------------------------------------------------

// ThreadX's default tick rate is TX_TIMER_TICKS_PER_SECOND (100 Hz == 10ms/tick).
#define TX_MS_TO_TICKS(ms) ((ms) / (1000UL / TX_TIMER_TICKS_PER_SECOND))

// 8192 bytes was enough for the original 8-test demo. Left at 65536 bytes
// (deep call chains, e.g. DelegateThreadsTests(), plus std::mt19937's ~2.5KB
// of internal state per instance in a getRandomTime()-style helper, can
// exceed the original size -- confirmed as the actual cause of a segfault on
// the os/freertos sibling sample). Ruled out as the cause of the ThreadX
// hang below -- kept anyway since it's cheap insurance and still correct.
#define MAIN_THREAD_STACK_SIZE 65536

#define TIMER_THREAD_STACK_SIZE 8192

static TX_TIMER g_systemTimer;
static TX_SEMAPHORE g_timerTick;
static TX_THREAD g_timerThread;
static UCHAR g_timerThreadStack[TIMER_THREAD_STACK_SIZE];
static TX_THREAD g_mainThread;
static UCHAR g_mainThreadStack[MAIN_THREAD_STACK_SIZE];

static const char* CurrentThreadName()
{
    TX_THREAD* thread = tx_thread_identify();
    return thread ? thread->tx_thread_name : "ISR/Init";
}

// ThreadX timer callbacks don't run in thread context, and Timer::ProcessTimers()
// takes OS mutexes (tx_mutex_create/tx_mutex_get return TX_CALLER_ERROR there).
// The callback only signals; TimerThreadEntry() does the processing.
static void SystemTimerCallback(ULONG)
{
    tx_semaphore_ceiling_put(&g_timerTick, 1);
}

// Highest-priority application thread: processes all delegate-based timers.
static void TimerThreadEntry(ULONG)
{
    while (true) {
        tx_semaphore_get(&g_timerTick, TX_WAIT_FOREVER);
        Timer::ProcessTimers();
    }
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
static constexpr size_t STATIC_QUEUE = 16;
static ULONG s_staticStack[4096 / sizeof(ULONG)];
static ULONG s_staticQueue[Thread::QueueMemSize(STATIC_QUEUE) / sizeof(ULONG)];
static std::atomic<uint32_t> s_staticCalls{0};
static Thread* s_staticSelfExit = nullptr;
static void StaticTarget(int) { s_staticCalls++; }
static void StaticExitSelf() { s_staticSelfExit->ExitThread(); }

static void StaticSleep() { tx_thread_sleep(1); }

static bool WaitStaticCalls(uint32_t expect)
{
    for (int t = 0; t < 400 && s_staticCalls.load() < expect; t++)
        StaticSleep();
    return s_staticCalls.load() >= expect;
}

void ExecuteAllTests() {
    setvbuf(stdout, NULL, _IONBF, 0);
    tx_thread_sleep(TX_MS_TO_TICKS(100));

    printf("\n=========================================\n");
    printf("   THREADX DELEGATE SYSTEM ONLINE        \n");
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

        tx_thread_sleep(TX_MS_TO_TICKS(100));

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
    tx_thread_sleep(TX_MS_TO_TICKS(300));
    myTimer.Stop();

    // --- TEST 9: FullPolicy Stress Tests ---
    // Without the dispatch tests here -- see TestOptions() above for why
    // (a ThreadX Linux/GNU port kernel deadlock, not a DelegateMQ bug).
    printf("\n[Test 9] FullPolicy Tests:\n");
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
            worker.SetStackMem(s_staticStack, sizeof(s_staticStack));
            worker.SetQueueMem(s_staticQueue, sizeof(s_staticQueue));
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
            DMQ_ASSERT_TRUE(worker.GetStackSize() == dmq::THREADX_STACK_BYTES);
            worker.SetStackMem(s_staticStack, sizeof(s_staticStack));
            worker.SetQueueMem(s_staticQueue, sizeof(s_staticQueue));
            DMQ_ASSERT_TRUE(worker.CreateThread());
            // Destroyed while running: the destructor exits it
        }

        // A destroyed thread's memory, reused by a new Thread
        for (int n = 0; n < 2; n++) {
            Thread worker("StaticReuse", STATIC_QUEUE);
            worker.SetStackMem(s_staticStack, sizeof(s_staticStack));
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
    // This closing brace '}' forces ~Timer(), ~Thread(), etc. to execute
    // before the ThreadX main thread falls off its entry function.
}

// --------------------------------------------------------------------------
// MAIN THREAD ENTRY
// --------------------------------------------------------------------------
static void MainThreadEntry(ULONG)
{
    ExecuteAllTests();

    // ThreadX has no kernel-level "stop scheduler" call, and this is a
    // simulation running as an ordinary Linux process -- exit() tears down
    // every thread in the process (WorkerThread, the ThreadX timer thread,
    // ...) in one step, which is simpler and more predictable here than
    // trying to individually terminate each ThreadX thread first.
    std::exit(0);
}

// --------------------------------------------------------------------------
// APPLICATION DEFINE (called once by tx_kernel_enter() before scheduling starts)
// --------------------------------------------------------------------------
extern "C" void main_delegate(void* /*first_unused_memory*/)
{
    dmq::Init();

    // Periodic software timer wakes TimerThreadEntry(), which runs DelegateMQ's
    // Timer::ProcessTimers(). Priority 1: above every other application thread
    // (0 is left to ThreadX's own timer thread).
    tx_semaphore_create(&g_timerTick, const_cast<CHAR*>("TimerTick"), 0);
    tx_thread_create(&g_timerThread, const_cast<CHAR*>("TimerThread"), TimerThreadEntry, 0,
                      g_timerThreadStack, TIMER_THREAD_STACK_SIZE,
                      1, 1, TX_NO_TIME_SLICE, TX_AUTO_START);

    // 1 tick == 10ms at the default TX_TIMER_TICKS_PER_SECOND (100Hz).
    tx_timer_create(&g_systemTimer, const_cast<CHAR*>("SysTimer"), SystemTimerCallback,
                     0, 1, 1, TX_AUTO_ACTIVATE);

    tx_thread_create(&g_mainThread, const_cast<CHAR*>("MainThread"), MainThreadEntry, 0,
                      g_mainThreadStack, MAIN_THREAD_STACK_SIZE,
                      16, 16, TX_NO_TIME_SLICE, TX_AUTO_START);
}
