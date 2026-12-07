/// @file main_static.cpp
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// DelegateMQ with no FreeRTOS heap: built with configSUPPORT_DYNAMIC_ALLOCATION
/// = 0 and no heap_x.c (-DFREERTOS_STATIC_ONLY=ON, see CMakeLists.txt), so a
/// call to any FreeRTOS allocating API doesn't compile, and one hidden in the
/// kernel doesn't link. Every task, queue, semaphore and mutex, DelegateMQ's
/// included, lives in memory the application or the object provides. With
/// DMQ_ALLOCATOR in static pools (targets/arm-m3/target.cmake), DelegateMQ's
/// own blocks don't come from the heap either.
///
/// The checks, on a real Cortex-M3 under QEMU:
/// 1. A worker thread on a static stack and queue (SetStackMem(), SetQueueMem())
///    runs async calls, async-wait calls, signal emits and timer ticks.
/// 2. ExitThread() and CreateThread() again on the same memory, several times,
///    and after the thread exited itself from its own callback.
/// 3. A static thread destroyed and its stack and queue reused by another.
/// 4. None of that calls malloc (counted through -Wl,--wrap=malloc).

#include "delegate-mq/DelegateMQ.h"
#include <atomic>
#include <cstdio>

#include "FreeRTOS.h"
#include "task.h"
#include "bsp.h"

#if (configSUPPORT_DYNAMIC_ALLOCATION != 0)
    #error "main_static.cpp checks a build without the FreeRTOS heap: configSUPPORT_DYNAMIC_ALLOCATION must be 0"
#endif

using namespace dmq;
using namespace dmq::os;
using namespace dmq::util;

// --------------------------------------------------------------------------
// Static memory: the worker's stack and queue, and the sample's own tasks
// --------------------------------------------------------------------------
static constexpr size_t WORKER_QUEUE = 32;
static constexpr uint32_t WORKER_STACK_WORDS = 1024;
static StackType_t s_workerStack[WORKER_STACK_WORDS];
static uint8_t s_workerQueue[Thread::QueueMemSize(WORKER_QUEUE)];

static StaticTask_t s_mainTcb;
static StackType_t s_mainStack[2048];
static StaticTask_t s_timerTcb;
static StackType_t s_timerStack[1024];

static std::atomic<uint32_t> s_calls{0};
static std::atomic<uint32_t> s_sum{0};
static std::atomic<uint32_t> s_ticks{0};
static std::atomic<bool> s_timerRun{true};

static void Target(int v) { s_calls++; s_sum += static_cast<uint32_t>(v); }
static int Square(int v) { return v * v; }
static void Tick() { s_ticks++; }

// dmq::util::Timer's driver: a static task, 10 ms period
static void TimerTask(void*)
{
    while (s_timerRun.load()) {
        Timer::ProcessTimers();
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    for (;;)
        vTaskDelay(portMAX_DELAY);
}

// Wait up to timeoutMs for count to reach expect
static bool WaitFor(const std::atomic<uint32_t>& count, uint32_t expect, uint32_t timeoutMs = 2000)
{
    for (uint32_t t = 0; t < timeoutMs && count.load() < expect; t += 5)
        vTaskDelay(pdMS_TO_TICKS(5));
    return count.load() >= expect;
}

// Test 2: the worker exits itself from its own callback
static Thread* s_selfExit = nullptr;
static void ExitSelf() { s_selfExit->ExitThread(); }

static void Fail(const char* what)
{
    printf("  [Error] %s\n", what);
    BspExit(3);
}

static void CheckNoHeap(uint32_t before, const char* phase)
{
    const uint32_t calls = BspHeapCallCount() - before;
    printf("  -> heap calls during %s: %lu\n", phase, static_cast<unsigned long>(calls));
    if (calls != 0) {
        size_t size = 0;
        void* caller = BspHeapLastCaller(&size);
        printf("  -> last one: %lu bytes, called from %p (arm-none-eabi-addr2line -f -e delegate_app)\n",
               static_cast<unsigned long>(size), caller);
        Fail("the heap was used");
    }
}

static void RunTests()
{
    printf("\n[Static 1] A thread on a static stack and queue: async, async-wait, signal, timer\n");
    // Startup: printf's first use may allocate its buffer; not counted
    {
        const uint32_t heapBefore = BspHeapCallCount();
        Thread worker("StaticWorker", WORKER_QUEUE);
        worker.SetStackMem(s_workerStack, WORKER_STACK_WORDS);
        worker.SetQueueMem(s_workerQueue, sizeof(s_workerQueue));

        if (!worker.CreateThread())
            Fail("CreateThread() failed");

        auto async = MakeDelegate(&Target, worker);
        auto asyncWait = MakeDelegate(&Square, worker, WAIT_INFINITE);
        Signal<void(int)> signal;
        ScopedConnection conn = signal.Connect(MakeDelegate(&Target, worker));
        Timer timer;
        ScopedConnection timerConn = timer.OnExpired.Connect(MakeDelegate(&Tick, worker));

        s_calls = 0;
        s_sum = 0;
        s_ticks = 0;
        timer.Start(std::chrono::milliseconds(10));
        uint32_t expectSum = 0;
        int waitOk = 0;
        for (int i = 1; i <= 300; i++) {
            async(i);
            signal(i);
            expectSum += 2u * static_cast<uint32_t>(i);
            if (i % 10 == 0) {
                auto ret = asyncWait.AsyncInvoke(i);
                if (ret.has_value() && ret.value() == i * i)
                    waitOk++;
            }
            if (i % 25 == 0)
                vTaskDelay(pdMS_TO_TICKS(10));      // room in the 32-message queue
        }
        if (!WaitFor(s_calls, 600))
            Fail("not every async call or signal emit ran");
        vTaskDelay(pdMS_TO_TICKS(100));
        timer.Stop();
        vTaskDelay(pdMS_TO_TICKS(30));
        worker.ExitThread();
        CheckNoHeap(heapBefore, "construct, create, 600 calls, 30 async-wait calls, timer, exit");

        printf("  -> %lu calls, %d async-wait results, %lu timer ticks on the worker\n",
               static_cast<unsigned long>(s_calls.load()), waitOk, static_cast<unsigned long>(s_ticks.load()));
        if (s_sum.load() != expectSum)
            Fail("a call ran twice or not at all");
        if (waitOk != 30)
            Fail("an async-wait call failed");
        if (s_ticks.load() < 10)
            Fail("the timer didn't tick on the worker");
        printf("  -> stack %lu bytes, least free %lu bytes\n",
               static_cast<unsigned long>(worker.GetStackSize()), static_cast<unsigned long>(worker.GetStackFreeMin()));
        if (worker.GetStackSize() != WORKER_STACK_WORDS * sizeof(StackType_t))
            Fail("the task isn't on the static stack");
    }

    printf("\n[Static 2] ExitThread() and CreateThread() again on the same memory\n");
    {
        const uint32_t heapBefore = BspHeapCallCount();
        Thread worker("StaticCycle", WORKER_QUEUE);
        worker.SetStackMem(s_workerStack, WORKER_STACK_WORDS);
        worker.SetQueueMem(s_workerQueue, sizeof(s_workerQueue));
        auto async = MakeDelegate(&Target, worker);

        s_calls = 0;
        for (uint32_t cycle = 1; cycle <= 5; cycle++) {
            if (!worker.CreateThread())
                Fail("CreateThread() failed");
            for (int i = 0; i < 10; i++)
                async(1);
            if (!WaitFor(s_calls, cycle * 10))
                Fail("calls after a re-create didn't run");
            worker.ExitThread();
        }

        // The thread exits itself, from its own callback: its task parks, and
        // the next CreateThread() deletes it before reusing the memory
        s_selfExit = &worker;
        for (uint32_t cycle = 1; cycle <= 3; cycle++) {
            if (!worker.CreateThread())
                Fail("CreateThread() after a self-exit failed");
            const uint32_t before = s_calls.load();
            async(1);
            if (!WaitFor(s_calls, before + 1))
                Fail("a call after a self-exit didn't run");
            MakeDelegate(&ExitSelf, worker)();
            for (int t = 0; t < 100 && worker.IsThreadCreated(); t++)
                vTaskDelay(pdMS_TO_TICKS(5));
            if (worker.IsThreadCreated())
                Fail("the thread didn't exit itself");
        }
        CheckNoHeap(heapBefore, "5 exit/create cycles and 3 self-exits");
        printf("  -> %lu calls across 8 thread lifetimes on one stack and queue\n",
               static_cast<unsigned long>(s_calls.load()));
        // Destroyed here after a self-exit: the destructor deletes the parked task
    }

    printf("\n[Static 3] A destroyed thread's stack and queue, reused by another\n");
    {
        const uint32_t heapBefore = BspHeapCallCount();
        s_calls = 0;
        for (int n = 0; n < 3; n++) {
            Thread worker("StaticReuse", WORKER_QUEUE);
            worker.SetStackMem(s_workerStack, WORKER_STACK_WORDS);
            worker.SetQueueMem(s_workerQueue, sizeof(s_workerQueue));
            if (!worker.CreateThread())
                Fail("CreateThread() failed");
            MakeDelegate(&Target, worker)(1);
            if (!WaitFor(s_calls, static_cast<uint32_t>(n + 1)))
                Fail("a call on a reused stack didn't run");
            // Destroyed with its task still running: ~Thread() exits and deletes it
        }
        CheckNoHeap(heapBefore, "3 threads created and destroyed on one stack and queue");
    }

    s_timerRun = false;
    printf("\nThe fixed-block pools' peak use (xalloc_print_pool_config()):\n");
    xalloc_print_pool_config();
    printf("\n=========================================\n");
    printf("  ALL TESTS PASSED (no FreeRTOS heap)    \n");
    printf("=========================================\n");
}

static void MainTask(void*)
{
    dmq::Init();
    RunTests();
    BspExit(0);
}

// Called by targets/arm-m3/main.c
extern "C" void main_delegate(void)
{
    printf("No FreeRTOS heap: configSUPPORT_DYNAMIC_ALLOCATION = 0, no heap_x.c\n");
    xTaskCreateStatic(&MainTask, "Main", sizeof(s_mainStack) / sizeof(StackType_t), nullptr, 2, s_mainStack, &s_mainTcb);
    xTaskCreateStatic(&TimerTask, "DmqTimer", sizeof(s_timerStack) / sizeof(StackType_t), nullptr, 3, s_timerStack, &s_timerTcb);
    vTaskStartScheduler();
    for (;;) {}
}
