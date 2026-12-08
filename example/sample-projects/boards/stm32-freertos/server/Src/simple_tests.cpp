/**
  * @file simple_tests.cpp
  * @brief Basic checks of DelegateMQ on the board: each kind of call, and that
  * every callback ran the expected number of times, on the expected task.
  *
  * Prints ALL TESTS PASSED, or TESTS FAILED with the failed checks. In this
  * mode printf also goes out on USART6 (main.cpp's __io_putchar), so
  * ../run.py reads the result on the PC's serial port.
  */
#include "delegate-mq/DelegateMQ.h"
#include "main.h"
#include "FreeRTOS.h"
#include "task.h"
#include <atomic>
#include <cstring>
#include <stdio.h>

using namespace dmq;
using namespace dmq::os;
using namespace dmq::util;

// --- Call counts, checked after each step ---
static std::atomic<int> s_freeCalls{0};
static std::atomic<int> s_lastFree{0};
static std::atomic<int> s_memberCalls{0};
static std::atomic<int> s_timerCalls{0};
static std::atomic<int> s_lambdaCalls{0};
static std::atomic<int> s_workerCalls{0};      // calls that ran on the worker task
static int s_failures = 0;

static void Check(bool ok, const char* what)
{
    if (!ok) {
        s_failures++;
        printf("  [FAIL] %s\n", what);
    }
}

static void CountTask()
{
    if (std::strcmp(pcTaskGetName(NULL), "Worker_Thread") == 0)
        s_workerCalls.store(s_workerCalls.load() + 1);
}

// --- Test Handlers ---
static void FreeFunction(int val) {
    printf("  [Simple] FreeFunction: %d (Task: %s)\n", val, pcTaskGetName(NULL));
    s_lastFree.store(val);
    s_freeCalls.store(s_freeCalls.load() + 1);
    CountTask();
}

class SimpleHandler {
public:
    void MemberFunc(int val) {
        printf("  [Simple] MemberFunc: %d (Task: %s)\n", val, pcTaskGetName(NULL));
        s_memberCalls.store(s_memberCalls.load() + 1);
        CountTask();
    }

    void OnTimerExpired() {
        printf("  [Simple] Timer Expired! (Task: %s)\n", pcTaskGetName(NULL));
        s_timerCalls.store(s_timerCalls.load() + 1);
        BSP_LED_Toggle(LED3);
    }
};

// --- Test Entry Point ---
void StartSimpleTests() {
    printf("\n=== STARTING SIMPLE TESTS ===\n");
    printf("Current Task: %s\n", pcTaskGetName(NULL));

    SimpleHandler handler;

    // --------------------------------------------------------
    // 1. Unicast (Synchronous)
    // --------------------------------------------------------
    printf("\n[1] Unicast (Sync)\n");
    // MakeDelegate automatically picks up the function pointer type
    UnicastDelegate<void(int)> unicast = MakeDelegate(FreeFunction);
    unicast(100);
    Check(s_freeCalls == 1 && s_lastFree == 100, "unicast: FreeFunction(100) called once");

    // --------------------------------------------------------
    // 2. Multicast (Synchronous)
    // --------------------------------------------------------
    printf("\n[2] Multicast (Sync)\n");
    MulticastDelegate<void(int)> multicast;
    multicast += MakeDelegate(&handler, &SimpleHandler::MemberFunc);
    multicast += MakeDelegate(FreeFunction);
    multicast(200);
    Check(s_memberCalls == 1 && s_freeCalls == 2, "multicast: both targets called");

    // --------------------------------------------------------
    // 3. Thread-Safe (Synchronous)
    // --------------------------------------------------------
    printf("\n[3] Thread-Safe (Sync)\n");
    MulticastDelegateSafe<void(int)> safeMulticast;
    safeMulticast += MakeDelegate(FreeFunction);
    safeMulticast(300);
    Check(s_freeCalls == 3 && s_lastFree == 300, "thread-safe multicast: called");

    // --------------------------------------------------------
    // 4. Timer (Synchronous via Timer Task)
    // --------------------------------------------------------
    printf("\n[4] Timer (Wait 200ms)\n");
    Timer myTimer;
    dmq::ScopedConnection timerConn = myTimer.OnExpired.Connect(MakeDelegate(&handler, &SimpleHandler::OnTimerExpired));
    myTimer.Start(std::chrono::milliseconds(200), /*once=*/true);
    vTaskDelay(pdMS_TO_TICKS(400));
    Check(s_timerCalls == 1, "one-shot timer: expired once");

    // --------------------------------------------------------
    // 5. Signals & Slots
    // --------------------------------------------------------
    printf("\n[5] Signals & Slots\n");
    Signal<void(int)> signal;
    {
        ScopedConnection conn = signal.Connect(MakeDelegate(FreeFunction));
        signal(555);
    }
    signal(666); // Should NOT fire
    Check(s_freeCalls == 4 && s_lastFree == 555, "signal: called while connected, not after");

    // --------------------------------------------------------
    // 6. ASYNC DELEGATES (Cross-Thread Dispatch)
    // --------------------------------------------------------
    printf("\n[6] Async Delegates (Worker Thread)\n");

    // Worker Thread (Platform specific wrapper)
    Thread worker("Worker_Thread", 10);

    if (worker.CreateThread()) {
        printf("  >> Worker Thread Created.\n");

        // Test A: Async Free Function
        // MakeDelegate detects (void(*)(int), IThread&) -> Returns DelegateAsync
        printf("  >> Dispatching FreeFunction (Arg=777)...\n");
        auto d1 = MakeDelegate(FreeFunction, worker);
        d1.AsyncInvoke(777);

        // Test B: Async Member Function
        // MakeDelegate detects (Obj*, Func*, IThread&) -> Returns DelegateMemberAsync
        printf("  >> Dispatching MemberFunc (Arg=888)...\n");
        auto d2 = MakeDelegate(&handler, &SimpleHandler::MemberFunc, worker);
        d2.AsyncInvoke(888);

        // Test C: Async Lambda (Function Pointer Optimization)
        //
        // Adding '+' forces the lambda to decay to a C-style Function Pointer.
        // This avoids std::function entirely and is extremely lightweight.
        printf("  >> Dispatching Lambda (Arg=999)...\n");
        auto d3 = MakeDelegate(
            +[](int x) {
                printf("  [Simple] Lambda: %d (Task: %s)\n", x, pcTaskGetName(NULL));
                s_lambdaCalls.store(s_lambdaCalls.load() + 1);
            },
            worker);
        d3.AsyncInvoke(999);

        // ExitThread() runs what is queued (ExitPolicy::DRAIN), then returns
        printf("  >> Stopping Worker...\n");
        worker.ExitThread();
        Check(s_freeCalls == 5 && s_lastFree == 777, "async: FreeFunction(777) ran");
        Check(s_memberCalls == 2, "async: MemberFunc(888) ran");
        Check(s_lambdaCalls == 1, "async: lambda(999) ran");
        Check(s_workerCalls == 2, "async: free and member calls ran on the worker task");
    } else {
        Check(false, "could not create the worker thread");
    }

    printf("\n=== SIMPLE TESTS COMPLETE ===\n");
    if (s_failures == 0) {
        printf("ALL TESTS PASSED\n");
        BSP_LED_On(LED4);
    } else {
        printf("TESTS FAILED: %d\n", s_failures);
        BSP_LED_On(LED5);
    }
}
