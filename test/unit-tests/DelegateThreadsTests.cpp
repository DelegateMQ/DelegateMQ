#include "delegate-mq/DelegateMQ.h"
#include "UnitTestCommon.h"
#include "StartGatePortableTest.h"
#include "StackPortableTest.h"
#include "ClockPortableTest.h"
#include "CountingSemaphorePortableTest.h"
#include "PriorityPortableTest.h"
#include "ExitPortableTest.h"
#include "delegate-mq/port/os/common/CoreAffinity.h"
#include <iostream>
#include <random>
#include <chrono>
#include <cstring>
#include <atomic>
#include <future>
#include <memory>
#include <string>
#include <vector>
#include <thread>
#include <functional>

using namespace dmq;
using namespace dmq::os;
using namespace std;
using namespace UnitTestData;

static Thread workerThread1("DelegateThreads1Tests");
static Thread workerThread2("DelegateThreads2Tests");

static std::mutex m_lock;
static const int LOOPS = 10;
static const int CNT_MAX = 7;
static std::atomic<int> callerCnt[CNT_MAX];

// Increased timeout to prevent flaky/busy tests in Debug/CI environments
static const std::chrono::milliseconds TEST_TIMEOUT(5000);

static void Wait()
{
    while (workerThread1.GetQueueSize() != 0 || workerThread2.GetQueueSize() != 0)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
}

static std::chrono::milliseconds getRandomTime()
{
    // Create a random number generator and a uniform distribution
    std::random_device rd;  // Non-deterministic random number generator
    std::mt19937 gen(rd()); // Mersenne Twister engine initialized with rd
    std::uniform_int_distribution<> dis(0, 10); // Uniform distribution between 0 and 10

    // Generate a random number (between 0 and 10 milliseconds)
    int random_ms = dis(gen);

    // Return the random number as a chrono::milliseconds object
    return std::chrono::milliseconds(random_ms);
}

static void FreeThreadSafe(std::chrono::milliseconds delay, int idx)
{
    const std::lock_guard<std::mutex> lock(m_lock);
    callerCnt[idx]++;
    std::this_thread::sleep_for(delay);
}

static std::function<void(std::chrono::milliseconds, int)> LambdaThreadSafe = [](std::chrono::milliseconds delay, int idx)
    {
        const std::lock_guard<std::mutex> lock(m_lock);
        callerCnt[idx]++;
        std::this_thread::sleep_for(delay);
    };

class TestClass
{
public:
    void MemberThreadSafe(std::chrono::milliseconds delay, int idx)
    {
        const std::lock_guard<std::mutex> lock(m_lock);
        callerCnt[idx]++;
        std::this_thread::sleep_for(delay);
    }
};

static void FreeTests()
{
    for (auto& c : callerCnt) c.store(0, std::memory_order_relaxed);

    auto delegateSync1 = MakeDelegate(&FreeThreadSafe);
    auto delegateSync2 = MakeDelegate(&FreeThreadSafe);
    auto delegateAsync1 = MakeDelegate(&FreeThreadSafe, workerThread1);
    auto delegateAsync2 = MakeDelegate(&FreeThreadSafe, workerThread2);
    auto delegateAsyncWait1 = MakeDelegate(&FreeThreadSafe, workerThread1, TEST_TIMEOUT);
    auto delegateAsyncWait2 = MakeDelegate(&FreeThreadSafe, workerThread2, TEST_TIMEOUT);

    MulticastDelegateSafe<void(std::chrono::milliseconds, int)> container;
    container += delegateSync1;
    container += delegateSync2;
    container += delegateAsync1;
    container += delegateAsync2;
    container += delegateAsyncWait1;
    container += delegateAsyncWait2;

    int cnt = 0;
    int cnt2 = 0;
    while (cnt++ < LOOPS)
    {
        delegateSync1(getRandomTime(), 0);
        delegateSync2(getRandomTime(), 1);

        auto retVal1 = delegateAsyncWait1.AsyncInvoke(getRandomTime(), 4);
        DMQ_ASSERT_TRUE(retVal1.has_value());
        auto retVal2 = delegateAsyncWait2.AsyncInvoke(getRandomTime(), 5);
        DMQ_ASSERT_TRUE(retVal2.has_value());

        while (cnt2++ < 5)
        {
            delegateAsync1(getRandomTime(), 2);
            delegateAsync2(getRandomTime(), 3);
        }
        cnt2 = 0;
        container(getRandomTime(), 6);
    }

    Wait();

    DMQ_ASSERT_TRUE(callerCnt[0] == LOOPS);
    DMQ_ASSERT_TRUE(callerCnt[1] == LOOPS);
    DMQ_ASSERT_TRUE(callerCnt[2] == LOOPS * 5);
    DMQ_ASSERT_TRUE(callerCnt[3] == LOOPS * 5);
    DMQ_ASSERT_TRUE(callerCnt[4] == LOOPS);
    DMQ_ASSERT_TRUE(callerCnt[5] == LOOPS);
    DMQ_ASSERT_TRUE(callerCnt[6] == LOOPS * 6);
    std::cout << "FreeTests() complete!" << std::endl;
}

static void MemberTests()
{
    for (auto& c : callerCnt) c.store(0, std::memory_order_relaxed);
    TestClass testClass;

    auto delegateSync1 = MakeDelegate(&testClass, &TestClass::MemberThreadSafe);
    auto delegateSync2 = MakeDelegate(&testClass, &TestClass::MemberThreadSafe);
    auto delegateAsync1 = MakeDelegate(&testClass, &TestClass::MemberThreadSafe, workerThread1);
    auto delegateAsync2 = MakeDelegate(&testClass, &TestClass::MemberThreadSafe, workerThread2);
    auto delegateAsyncWait1 = MakeDelegate(&testClass, &TestClass::MemberThreadSafe, workerThread1, TEST_TIMEOUT);
    auto delegateAsyncWait2 = MakeDelegate(&testClass, &TestClass::MemberThreadSafe, workerThread2, TEST_TIMEOUT);

    MulticastDelegateSafe<void(std::chrono::milliseconds, int)> container;
    container += delegateSync1;
    container += delegateSync2;
    container += delegateAsync1;
    container += delegateAsync2;
    container += delegateAsyncWait1;
    container += delegateAsyncWait2;

    int cnt = 0;
    int cnt2 = 0;
    while (cnt++ < LOOPS)
    {
        delegateSync1(getRandomTime(), 0);
        delegateSync2(getRandomTime(), 1);

        auto retVal1 = delegateAsyncWait1.AsyncInvoke(getRandomTime(), 4);
        DMQ_ASSERT_TRUE(retVal1.has_value());
        auto retVal2 = delegateAsyncWait2.AsyncInvoke(getRandomTime(), 5);
        DMQ_ASSERT_TRUE(retVal2.has_value());

        while (cnt2++ < 5)
        {
            delegateAsync1(getRandomTime(), 2);
            delegateAsync2(getRandomTime(), 3);
        }
        cnt2 = 0;
        container(getRandomTime(), 6);
    }

    Wait();

    DMQ_ASSERT_TRUE(callerCnt[0] == LOOPS);
    DMQ_ASSERT_TRUE(callerCnt[1] == LOOPS);
    DMQ_ASSERT_TRUE(callerCnt[2] == LOOPS * 5);
    DMQ_ASSERT_TRUE(callerCnt[3] == LOOPS * 5);
    DMQ_ASSERT_TRUE(callerCnt[4] == LOOPS);
    DMQ_ASSERT_TRUE(callerCnt[5] == LOOPS);
    DMQ_ASSERT_TRUE(callerCnt[6] == LOOPS * 6);
    std::cout << "MemberTests() complete!" << std::endl;
}

static void MemberSpTests()
{
    for (auto& c : callerCnt) c.store(0, std::memory_order_relaxed);
    auto testClass = std::make_shared<TestClass>();

    auto delegateSync1 = MakeDelegate(testClass, &TestClass::MemberThreadSafe);
    auto delegateSync2 = MakeDelegate(testClass, &TestClass::MemberThreadSafe);
    auto delegateAsync1 = MakeDelegate(testClass, &TestClass::MemberThreadSafe, workerThread1);
    auto delegateAsync2 = MakeDelegate(testClass, &TestClass::MemberThreadSafe, workerThread2);
    auto delegateAsyncWait1 = MakeDelegate(testClass, &TestClass::MemberThreadSafe, workerThread1, TEST_TIMEOUT);
    auto delegateAsyncWait2 = MakeDelegate(testClass, &TestClass::MemberThreadSafe, workerThread2, TEST_TIMEOUT);

    MulticastDelegateSafe<void(std::chrono::milliseconds, int)> container;
    container += delegateSync1;
    container += delegateSync2;
    container += delegateAsync1;
    container += delegateAsync2;
    container += delegateAsyncWait1;
    container += delegateAsyncWait2;

    int cnt = 0;
    int cnt2 = 0;
    while (cnt++ < LOOPS)
    {
        delegateSync1(getRandomTime(), 0);
        delegateSync2(getRandomTime(), 1);

        auto retVal1 = delegateAsyncWait1.AsyncInvoke(getRandomTime(), 4);
        DMQ_ASSERT_TRUE(retVal1.has_value());
        auto retVal2 = delegateAsyncWait2.AsyncInvoke(getRandomTime(), 5);
        DMQ_ASSERT_TRUE(retVal2.has_value());

        while (cnt2++ < 5)
        {
            delegateAsync1(getRandomTime(), 2);
            delegateAsync2(getRandomTime(), 3);
        }
        cnt2 = 0;
        container(getRandomTime(), 6);
    }

    Wait();

    DMQ_ASSERT_TRUE(callerCnt[0] == LOOPS);
    DMQ_ASSERT_TRUE(callerCnt[1] == LOOPS);
    DMQ_ASSERT_TRUE(callerCnt[2] == LOOPS * 5);
    DMQ_ASSERT_TRUE(callerCnt[3] == LOOPS * 5);
    DMQ_ASSERT_TRUE(callerCnt[4] == LOOPS);
    DMQ_ASSERT_TRUE(callerCnt[5] == LOOPS);
    DMQ_ASSERT_TRUE(callerCnt[6] == LOOPS * 6);
    std::cout << "MemberSpTests() complete!" << std::endl;
}

static void FunctionTests()
{
    for (auto& c : callerCnt) c.store(0, std::memory_order_relaxed);

    auto delegateSync1 = MakeDelegate(LambdaThreadSafe);
    auto delegateSync2 = MakeDelegate(LambdaThreadSafe);
    auto delegateAsync1 = MakeDelegate(LambdaThreadSafe, workerThread1);
    auto delegateAsync2 = MakeDelegate(LambdaThreadSafe, workerThread2);
    auto delegateAsyncWait1 = MakeDelegate(LambdaThreadSafe, workerThread1, TEST_TIMEOUT);
    auto delegateAsyncWait2 = MakeDelegate(LambdaThreadSafe, workerThread2, TEST_TIMEOUT);

    MulticastDelegateSafe<void(std::chrono::milliseconds, int)> container;
    container += delegateSync1;
    container += delegateSync2;
    container += delegateAsync1;
    container += delegateAsync2;
    container += delegateAsyncWait1;
    container += delegateAsyncWait2;

    int cnt = 0;
    int cnt2 = 0;
    while (cnt++ < LOOPS)
    {
        delegateSync1(getRandomTime(), 0);
        delegateSync2(getRandomTime(), 1);

        auto retVal1 = delegateAsyncWait1.AsyncInvoke(getRandomTime(), 4);
        DMQ_ASSERT_TRUE(retVal1.has_value());
        auto retVal2 = delegateAsyncWait2.AsyncInvoke(getRandomTime(), 5);
        DMQ_ASSERT_TRUE(retVal2.has_value());

        while (cnt2++ < 5)
        {
            delegateAsync1(getRandomTime(), 2);
            delegateAsync2(getRandomTime(), 3);
        }
        cnt2 = 0;
        container(getRandomTime(), 6);
    }

    Wait();

    DMQ_ASSERT_TRUE(callerCnt[0] == LOOPS);
    DMQ_ASSERT_TRUE(callerCnt[1] == LOOPS);
    DMQ_ASSERT_TRUE(callerCnt[2] == LOOPS * 5);
    DMQ_ASSERT_TRUE(callerCnt[3] == LOOPS * 5);
    DMQ_ASSERT_TRUE(callerCnt[4] == LOOPS);
    DMQ_ASSERT_TRUE(callerCnt[5] == LOOPS);
    DMQ_ASSERT_TRUE(callerCnt[6] == LOOPS * 6);
    std::cout << "FunctionTests() complete!" << std::endl;
}

// ---------------------------------------------------------------------------
// FullPolicy tests
// ---------------------------------------------------------------------------

// DROP policy: flooding a full queue drops messages; publisher is never stalled.
static void FullPolicy_Drop_DropsWhenFull()
{
    // Queue holds 3 messages. Consumer sleeps 50ms per message so it drains slowly.
    // We fire 10 messages as fast as possible; some must be dropped.
    Thread dropThread("DropThread", 3, FullPolicy::DROP);
    dropThread.CreateThread();

    std::atomic<int> deliveredCount{ 0 };

    auto slowConsumer = [&deliveredCount]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        deliveredCount++;
    };

    auto start = std::chrono::steady_clock::now();

    for (int i = 0; i < 10; i++)
        MakeDelegate(slowConsumer, dropThread)(/* no args */);

    auto elapsed = std::chrono::steady_clock::now() - start;

    // Publisher must NOT have blocked — posting 10 messages should finish well
    // under the time it would take to drain even one slot (50ms).
    DMQ_ASSERT_TRUE(elapsed < std::chrono::milliseconds(30));

    // Let the queue drain fully
    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    // With a queue depth of 3 and 10 rapid-fire posts, at least some were dropped.
    // Exactly 3 might be delivered (the ones that fit) but we allow a little slack
    // for timing; the invariant is: delivered < 10.
    DMQ_ASSERT_TRUE(deliveredCount < 10);
    DMQ_ASSERT_TRUE(deliveredCount > 0);

    dropThread.ExitThread();
    std::cout << "FullPolicy_Drop_DropsWhenFull() complete! (delivered " << deliveredCount << "/10)" << std::endl;
}

// DROP policy: if the queue never fills, every message is delivered.
static void FullPolicy_Drop_DeliversAllWhenBelowLimit()
{
    Thread dropThread("DropBelowLimitThread", 20, FullPolicy::DROP);
    dropThread.CreateThread();

    std::atomic<int> deliveredCount{ 0 };
    const int SEND_COUNT = 10;

    for (int i = 0; i < SEND_COUNT; i++)
        MakeDelegate([&deliveredCount]() { deliveredCount++; }, dropThread)();

    // Wait for all queued messages to be processed
    while (dropThread.GetQueueSize() != 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    DMQ_ASSERT_TRUE(deliveredCount == SEND_COUNT);

    dropThread.ExitThread();
    std::cout << "FullPolicy_Drop_DeliversAllWhenBelowLimit() complete!" << std::endl;
}

// TIMEOUT policy: all messages are delivered even when the queue is flooded (within timeout).
static void FullPolicy_Timeout_DeliversAll()
{
    Thread timeoutThread("TimeoutThread", 3, FullPolicy::TIMEOUT);
    timeoutThread.CreateThread();

    std::atomic<int> deliveredCount{ 0 };
    const int SEND_COUNT = 10;

    // Fire sends on a background thread so waiting doesn't stall this test thread.
    std::thread sender([&]() {
        for (int i = 0; i < SEND_COUNT; i++)
            MakeDelegate([&deliveredCount]() { deliveredCount++; }, timeoutThread)();
    });
    sender.join();

    while (timeoutThread.GetQueueSize() != 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    DMQ_ASSERT_TRUE(deliveredCount == SEND_COUNT);

    timeoutThread.ExitThread();
    std::cout << "FullPolicy_Timeout_DeliversAll() complete!" << std::endl;
}

// Default constructor (no policy arg) behaves as FAULT.
static void FullPolicy_DefaultIsFault()
{
    // maxQueueSize set, no FullPolicy arg — must default to FAULT.
    // We stay within the limit (3 messages) to avoid triggering the fault handler 
    // which would terminate the test process.
    Thread defaultThread("DefaultPolicyThread", 5);
    defaultThread.CreateThread();

    std::atomic<int> deliveredCount{ 0 };
    const int SEND_COUNT = 3;

    for (int i = 0; i < SEND_COUNT; i++)
        MakeDelegate([&deliveredCount]() { deliveredCount++; }, defaultThread)();

    while (defaultThread.GetQueueSize() != 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    DMQ_ASSERT_TRUE(deliveredCount == SEND_COUNT);

    defaultThread.ExitThread();
    std::cout << "FullPolicy_DefaultIsFault() complete!" << std::endl;
}

// FAULT policy: verify it works as expected when not full.
// NOTE: We cannot easily test the "Full" case because it terminates the application.
static void FullPolicy_Fault_WorksWhenNotFull()
{
    Thread faultThread("FaultThread", 10, FullPolicy::FAULT);
    faultThread.CreateThread();

    std::atomic<int> deliveredCount{ 0 };
    for (int i = 0; i < 5; i++)
        MakeDelegate([&deliveredCount]() { deliveredCount++; }, faultThread)();

    while (faultThread.GetQueueSize() != 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    DMQ_ASSERT_TRUE(deliveredCount == 5);

    faultThread.ExitThread();
    std::cout << "FullPolicy_Fault_WorksWhenNotFull() complete!" << std::endl;
}

// DROP policy: SetDroppedHandler() must fire once per dropped message, since
// nothing else notifies the application that DROP silently discarded a message.
static void FullPolicy_Drop_NotifiesDroppedHandler()
{
    Thread dropThread("DropNotifyThread", 3, FullPolicy::DROP);

    std::atomic<int> droppedCount{ 0 };
    std::atomic<size_t> lastDroppedDepth{ 0 };
    dropThread.SetDroppedHandler(MakeDelegate([&](size_t depth) {
        droppedCount++;
        lastDroppedDepth = depth;
        }));

    dropThread.CreateThread();

    auto slowConsumer = []() {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        };

    for (int i = 0; i < 10; i++)
        MakeDelegate(slowConsumer, dropThread)();

    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    // Same invariant as FullPolicy_Drop_DropsWhenFull: at least one, but not all
    // 10, were dropped -- and the handler must have fired exactly that many times.
    DMQ_ASSERT_TRUE(droppedCount > 0);
    DMQ_ASSERT_TRUE(droppedCount < 10);
    DMQ_ASSERT_TRUE(lastDroppedDepth == 3);

    dropThread.ExitThread();
    std::cout << "FullPolicy_Drop_NotifiesDroppedHandler() complete! (dropped " << droppedCount << "/10)" << std::endl;
}

// TIMEOUT policy: SetDroppedHandler() must fire when a message is dropped after
// waiting the full dispatchTimeout with no space freed.
static void FullPolicy_Timeout_NotifiesDroppedHandler()
{
    Thread timeoutThread("TimeoutNotifyThread", 1, FullPolicy::TIMEOUT, std::chrono::milliseconds(50));

    std::atomic<int> droppedCount{ 0 };
    timeoutThread.SetDroppedHandler(MakeDelegate([&](size_t) {
        droppedCount++;
        }));

    timeoutThread.CreateThread();

    // Block the single consumer slot for longer than dispatchTimeout so the
    // second send below must time out and be dropped.
    MakeDelegate([]() { std::this_thread::sleep_for(std::chrono::milliseconds(500)); }, timeoutThread)();
    std::this_thread::sleep_for(std::chrono::milliseconds(20)); // ensure it's running
    MakeDelegate([]() {}, timeoutThread)(); // queue full while consumer is busy
    MakeDelegate([]() {}, timeoutThread)(); // must time out and be dropped

    std::this_thread::sleep_for(std::chrono::milliseconds(600));

    DMQ_ASSERT_TRUE(droppedCount == 1);

    timeoutThread.ExitThread();
    std::cout << "FullPolicy_Timeout_NotifiesDroppedHandler() complete!" << std::endl;
}

// maxQueueSize=0 falls back to dmq::THREAD_DESKTOP_QUEUE_SIZE on this port (a
// high-water-mark safety net, not literal "unlimited" -- see DispatchDelegate()'s
// FullPolicy comment). A burst well under that cap must still all be delivered.
static void FullPolicy_DefaultQueueSize_DeliversAll()
{
    Thread defaultSizeThread("DefaultQueueSizeThread", 0, FullPolicy::DROP);
    defaultSizeThread.CreateThread();

    std::atomic<int> deliveredCount{ 0 };
    const int SEND_COUNT = 50;

    for (int i = 0; i < SEND_COUNT; i++)
        MakeDelegate([&deliveredCount]() { deliveredCount++; }, defaultSizeThread)();

    while (defaultSizeThread.GetQueueSize() != 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    DMQ_ASSERT_TRUE(deliveredCount == SEND_COUNT);

    defaultSizeThread.ExitThread();
    std::cout << "FullPolicy_DefaultQueueSize_DeliversAll() complete!" << std::endl;
}

// maxQueueSize=0's fallback must actually cap the queue, not disable backpressure --
// flooding well past dmq::THREAD_DESKTOP_QUEUE_SIZE must still drop under DROP.
static void FullPolicy_DefaultQueueSize_StillCapsUnderFlood()
{
    Thread floodThread("FloodDefaultQueueSizeThread", 0, FullPolicy::DROP);

    std::atomic<int> droppedCount{ 0 };
    floodThread.SetDroppedHandler(MakeDelegate([&](size_t) {
        droppedCount++;
        }));

    floodThread.CreateThread();

    // Consumer sleeps so the queue can't drain during the flood below. Kept short
    // since ExitThread() drains the full queue before returning, and this test
    // must flood past dmq::THREAD_DESKTOP_QUEUE_SIZE to prove it (not just the
    // old RTOS-style default of 20) is the effective cap.
    auto slowConsumer = []() {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        };

    const int SEND_COUNT = static_cast<int>(dmq::THREAD_DESKTOP_QUEUE_SIZE) + 100;
    for (int i = 0; i < SEND_COUNT; i++)
        MakeDelegate(slowConsumer, floodThread)();

    DMQ_ASSERT_TRUE(droppedCount > 0);

    floodThread.ExitThread();
    std::cout << "FullPolicy_DefaultQueueSize_StillCapsUnderFlood() complete! (dropped "
              << droppedCount << "/" << SEND_COUNT << ")" << std::endl;
}

static void ThreadFullPolicyTests()
{
    FullPolicy_Drop_DropsWhenFull();
    FullPolicy_Drop_NotifiesDroppedHandler();
    FullPolicy_Drop_DeliversAllWhenBelowLimit();
    FullPolicy_Timeout_DeliversAll();
    FullPolicy_Timeout_NotifiesDroppedHandler();
    FullPolicy_DefaultIsFault();
    FullPolicy_Fault_WorksWhenNotFull();
    FullPolicy_DefaultQueueSize_DeliversAll();
    FullPolicy_DefaultQueueSize_StillCapsUnderFlood();
}

#if !defined(DMQ_THREAD_NONE)
// ---------------------------------------------------------------------------
// Start/exit/idle handler tests
// ---------------------------------------------------------------------------

// Start handler runs on the worker thread before any message, and has finished
// when CreateThread() returns. Exit handler runs on the worker thread after the
// last message, and has finished when ExitThread() returns.
static void Hooks_StartAndExitRunOnThreadInOrder()
{
    Thread hookThread("HookThread");

    std::mutex orderLock;
    std::vector<std::string> order;
    auto record = [&](const char* what) {
        std::lock_guard<std::mutex> lock(orderLock);
        order.push_back(what);
    };

    std::atomic<bool> startOnThread{ false };
    std::atomic<bool> exitOnThread{ false };

    hookThread.SetStartHandler(MakeDelegate([&]() {
        startOnThread = hookThread.IsCurrentThread();
        record("start");
        // Dispatching to this thread from the start handler must queue, not fail
        MakeDelegate([&]() { record("fromStart"); }, hookThread)();
    }));
    hookThread.SetExitHandler(MakeDelegate([&]() {
        exitOnThread = hookThread.IsCurrentThread();
        record("exit");
    }));

    hookThread.CreateThread();
    {
        std::lock_guard<std::mutex> lock(orderLock);
        DMQ_ASSERT_TRUE(!order.empty() && order[0] == "start");
    }

    // Blocking call, so "fromStart" and "msg" have both run before ExitThread():
    // some ports (e.g. Win32) queue the exit message ahead of pending messages.
    MakeDelegate(std::function<void()>([&]() { record("msg"); }), hookThread, TEST_TIMEOUT)();
    hookThread.ExitThread();

    DMQ_ASSERT_TRUE(startOnThread);
    DMQ_ASSERT_TRUE(exitOnThread);
    const std::vector<std::string> expected{ "start", "fromStart", "msg", "exit" };
    DMQ_ASSERT_TRUE(order == expected);

    // Handlers run again on restart
    order.clear();
    hookThread.CreateThread();
    MakeDelegate(std::function<void()>([]() {}), hookThread, TEST_TIMEOUT)();
    hookThread.ExitThread();
    const std::vector<std::string> expectedRestart{ "start", "fromStart", "exit" };
    DMQ_ASSERT_TRUE(order == expectedRestart);

    std::cout << "Hooks_StartAndExitRunOnThreadInOrder() complete!" << std::endl;
}

// Exit handler still runs when the thread exits itself from one of its own handlers.
static void Hooks_ExitRunsOnSelfExit()
{
    auto selfThread = std::make_unique<Thread>("HookSelfExitThread");
    std::promise<void> exited;
    auto exitedFuture = exited.get_future();
    selfThread->SetExitHandler(MakeDelegate([&]() { exited.set_value(); }));
    selfThread->CreateThread();

    Thread* raw = selfThread.get();
    MakeDelegate([raw]() { raw->ExitThread(); }, *raw)();

    DMQ_ASSERT_TRUE(exitedFuture.wait_for(TEST_TIMEOUT) == std::future_status::ready);
    selfThread.reset();

    std::cout << "Hooks_ExitRunsOnSelfExit() complete!" << std::endl;
}

// Idle handler fires every interval while the queue is empty. A steady stream of
// messages keeps restarting the countdown, but doesn't starve it: it then runs
// between messages about every 2 intervals (ThreadIdleTimer::RunIfStarved()).
static void Hooks_IdleFiresOnlyWhenQuiet()
{
    Thread idleThread("HookIdleThread");
    const auto INTERVAL = std::chrono::milliseconds(200);

    std::atomic<int> idleCount{ 0 };
    std::atomic<bool> idleOnThread{ true };
    idleThread.SetIdleHandler(MakeDelegate([&]() {
        if (!idleThread.IsCurrentThread())
            idleOnThread = false;
        idleCount++;
    }), INTERVAL);
    idleThread.CreateThread();

    // Quiet: several intervals elapse with no messages
    std::this_thread::sleep_for(INTERVAL * 4);
    int quietCount = idleCount;
    DMQ_ASSERT_TRUE(quietCount >= 2);
    DMQ_ASSERT_TRUE(idleOnThread);

    // Busy: a message well within every interval keeps restarting the countdown,
    // so over 5 intervals the handler runs only as the starvation bound allows
    // (every 2 intervals: 2, at most 3 with timing slack), not every interval.
    // Synchronize on idleThread so any in-flight idle call finishes and the
    // idle countdown restarts before sampling busyStart.
    int busyStart = 0;
    MakeDelegate(std::function<void()>([&]() { busyStart = idleCount; }), idleThread, TEST_TIMEOUT)();
    auto busyEnd = std::chrono::steady_clock::now() + INTERVAL * 5;
    while (std::chrono::steady_clock::now() < busyEnd)
    {
        MakeDelegate([]() {}, idleThread)();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    int busyEndCount = 0;
    MakeDelegate(std::function<void()>([&]() { busyEndCount = idleCount; }), idleThread, TEST_TIMEOUT)();
    const int busyCount = busyEndCount - busyStart;
    DMQ_ASSERT_TRUE(busyCount >= 1 && busyCount <= 3);

    idleThread.ExitThread();
    std::cout << "Hooks_IdleFiresOnlyWhenQuiet() complete! (quiet " << quietCount << " calls, busy "
              << busyCount << ")" << std::endl;
}

// ThisThread::GetCurrent() returns the worker's own thread from its start, message
// and idle handlers; nullptr from other threads and from the exit handler.
static void Hooks_GetCurrent()
{
    DMQ_ASSERT_TRUE(ThisThread::GetCurrent() == nullptr);

    Thread curThread("HookCurrentThread");
    IThread* const expected = &curThread;
    std::atomic<IThread*> fromStart{ nullptr };
    std::atomic<IThread*> fromMsg{ nullptr };
    std::atomic<IThread*> fromIdle{ nullptr };
    std::atomic<IThread*> fromExit{ expected };

    curThread.SetStartHandler(MakeDelegate([&]() { fromStart = ThisThread::GetCurrent(); }));
    curThread.SetIdleHandler(MakeDelegate([&]() { fromIdle = ThisThread::GetCurrent(); }));  // dmq::THREAD_IDLE_INTERVAL
    curThread.SetExitHandler(MakeDelegate([&]() { fromExit = ThisThread::GetCurrent(); }));
    curThread.CreateThread();

    // Blocking call: returns after the target ran on curThread
    auto msgDelegate = MakeDelegate(std::function<void()>([&]() { fromMsg = ThisThread::GetCurrent(); }), curThread, TEST_TIMEOUT);
    msgDelegate();
    std::this_thread::sleep_for(std::chrono::milliseconds(100) + dmq::THREAD_IDLE_INTERVAL * 2);
    curThread.ExitThread();

    DMQ_ASSERT_TRUE(fromStart == expected);
    DMQ_ASSERT_TRUE(fromMsg == expected);
    DMQ_ASSERT_TRUE(fromIdle == expected);
    DMQ_ASSERT_TRUE(fromExit == nullptr);
    DMQ_ASSERT_TRUE(ThisThread::GetCurrent() == nullptr);

    std::cout << "Hooks_GetCurrent() complete!" << std::endl;
}

#if defined(DMQ_THREAD_STDLIB) || defined(DMQ_THREAD_WIN32) || defined(DMQ_THREAD_QT) || defined(DMQ_THREAD_POSIX)
// Issue #61: IsCurrentThread() from another thread while ExitThread() and
// CreateThread() run. It read the thread's handle unlocked as ExitThread()
// reset it (a data race ThreadSanitizer reports, and on StdlibThread a read
// of a destroyed std::thread). Always false off the thread, true on it.
static void IsCurrentThread_WhileExiting()
{
    Thread thread("IsCurrentRace");
    std::atomic<bool> stop{ false };
    std::atomic<int> wronglyTrue{ 0 };
    std::thread reader([&] {
        while (!stop.load())
            if (thread.IsCurrentThread())
                wronglyTrue++;
    });
    for (int i = 0; i < 200; ++i) {
        DMQ_ASSERT_TRUE(thread.CreateThread());
        const bool onThread = MakeDelegate(std::function<bool()>([&] { return thread.IsCurrentThread(); }),
                                           thread, WAIT_INFINITE)();
        DMQ_ASSERT_TRUE(onThread);
        thread.ExitThread();
    }
    stop = true;
    reader.join();
    DMQ_ASSERT_TRUE(wronglyTrue.load() == 0);
    DMQ_ASSERT_TRUE(!thread.IsCurrentThread());
}

// A custom IThread registers itself with CurrentThreadScope; scopes nest and
// restore the previous value. (Uses std::thread, so desktop ports only.)
static void Hooks_CurrentThreadScope()
{
    struct CustomThread : IThread {
        bool DispatchDelegate(std::shared_ptr<DelegateMsg>) override { return false; }
        bool IsCurrentThread() override { return ThisThread::GetCurrent() == this; }
    } outer, inner;

    DMQ_ASSERT_TRUE(ThisThread::GetCurrent() == nullptr);
    {
        CurrentThreadScope outerScope(&outer);
        DMQ_ASSERT_TRUE(ThisThread::GetCurrent() == &outer);
        DMQ_ASSERT_TRUE(outer.IsCurrentThread());
        {
            CurrentThreadScope innerScope(&inner);
            DMQ_ASSERT_TRUE(ThisThread::GetCurrent() == &inner);
        }
        DMQ_ASSERT_TRUE(ThisThread::GetCurrent() == &outer);

        // Per thread: another thread does not see this registration
        std::atomic<IThread*> other{ &outer };
        std::thread([&]() { other = ThisThread::GetCurrent(); }).join();
        DMQ_ASSERT_TRUE(other == nullptr);
    }
    DMQ_ASSERT_TRUE(ThisThread::GetCurrent() == nullptr);

    std::cout << "Hooks_CurrentThreadScope() complete!" << std::endl;
}
#endif // desktop ports
#endif // !DMQ_THREAD_NONE

#if defined(DMQ_THREAD_STDLIB) || defined(DMQ_THREAD_WIN32) || defined(DMQ_THREAD_QT) || defined(DMQ_THREAD_POSIX)
// ---------------------------------------------------------------------------
// ExitPolicy tests (use std::thread/std::async, so desktop ports only)
// ---------------------------------------------------------------------------

// Queue `count` increments behind a message that holds the thread until `release`
// is set, so they are all still queued when ExitThread() is called.
static void QueueBehindBlocker(Thread& thread, std::atomic<bool>& running, std::atomic<bool>& release,
    std::atomic<bool>& blockerDone, std::atomic<int>& counter, int count)
{
    MakeDelegate([&]() {
        running = true;
        while (!release) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        blockerDone = true;
    }, thread)();
    while (!running) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    for (int i = 0; i < count; i++)
        MakeDelegate([&]() { counter++; }, thread)();
}

// DRAIN (default): every message queued before ExitThread() runs.
static void ExitPolicy_Drain_RunsQueuedMessages()
{
    Thread thread("ExitDrainThread");
    thread.CreateThread();
    std::atomic<bool> running{ false }, release{ false }, blockerDone{ false };
    std::atomic<int> counter{ 0 };
    QueueBehindBlocker(thread, running, release, blockerDone, counter, 5);

    // ExitThread() joins, so release the blocker from another thread
    std::thread releaser([&]() { std::this_thread::sleep_for(std::chrono::milliseconds(20)); release = true; });
    thread.ExitThread();  // ExitPolicy::DRAIN
    releaser.join();

    DMQ_ASSERT_TRUE(blockerDone);
    DMQ_ASSERT_TRUE(counter == 5);
    std::cout << "ExitPolicy_Drain_RunsQueuedMessages() complete!" << std::endl;
}

// DISCARD: the running message finishes; queued messages never run.
static void ExitPolicy_Discard_SkipsQueuedMessages()
{
    Thread thread("ExitDiscardThread");
    thread.CreateThread();
    std::atomic<bool> running{ false }, release{ false }, blockerDone{ false };
    std::atomic<int> counter{ 0 };
    QueueBehindBlocker(thread, running, release, blockerDone, counter, 5);

    std::thread releaser([&]() { std::this_thread::sleep_for(std::chrono::milliseconds(20)); release = true; });
    thread.ExitThread(ExitPolicy::DISCARD);
    releaser.join();

    DMQ_ASSERT_TRUE(blockerDone);
    DMQ_ASSERT_TRUE(counter == 0);
    std::cout << "ExitPolicy_Discard_SkipsQueuedMessages() complete!" << std::endl;
}

// DISCARD: a sender blocked on a discarded message (WAIT_INFINITE) is released
// promptly and sees the call fail, instead of waiting forever.
static void ExitPolicy_Discard_ReleasesBlockedSender()
{
    Thread thread("ExitDiscardWaitThread");
    thread.CreateThread();
    std::atomic<bool> running{ false }, release{ false }, blockerDone{ false };
    std::atomic<int> counter{ 0 };
    QueueBehindBlocker(thread, running, release, blockerDone, counter, 0);

    // A blocking call queued behind the blocker
    std::atomic<bool> invoked{ false };
    auto blockingCall = MakeDelegate(std::function<int()>([&]() { invoked = true; return 42; }), thread, WAIT_INFINITE);
    auto sender = std::async(std::launch::async, [&]() { return blockingCall.AsyncInvoke(); });
    while (thread.GetQueueSize() == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));

    std::thread releaser([&]() { std::this_thread::sleep_for(std::chrono::milliseconds(20)); release = true; });
    thread.ExitThread(ExitPolicy::DISCARD);
    releaser.join();

    DMQ_ASSERT_TRUE(sender.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    auto result = sender.get();
    DMQ_ASSERT_TRUE(!result.has_value());
    DMQ_ASSERT_TRUE(!invoked);
    std::cout << "ExitPolicy_Discard_ReleasesBlockedSender() complete!" << std::endl;
}

#endif // desktop ports

// StartGate tests that use std::thread/std::async, so desktop ports only.
// StartGatePortableTest.h has the ones every port runs.
#if defined(DMQ_THREAD_STDLIB) || defined(DMQ_THREAD_WIN32) || defined(DMQ_THREAD_QT) || defined(DMQ_THREAD_POSIX)
// ---------------------------------------------------------------------------
// StartGate tests (use std::thread/std::async, so desktop ports only)
// ---------------------------------------------------------------------------

// Gated threads are ready when CreateThread() returns (start handler done, can
// be dispatched to), process nothing at any priority until Open(), then all run.
static void StartGate_HoldsUntilOpen()
{
    StartGate gate;
    Thread a("GateThreadA");
    Thread b("GateThreadB");
    std::atomic<int> started{ 0 };
    std::atomic<int> ran{ 0 };
    a.SetStartGate(&gate);
    b.SetStartGate(&gate);
    a.SetStartHandler(MakeDelegate([&]() { started++; }));
    b.SetStartHandler(MakeDelegate([&]() { started++; }));
    a.CreateThread();
    b.CreateThread();
    DMQ_ASSERT_TRUE(started == 2);

    auto inc = [&]() { ran++; };
    for (Thread* t : { &a, &b })
    {
        MakeDelegate(inc, *t)();
        auto high = MakeDelegate(inc, *t);
        high.SetPriority(Priority::URGENT);   // must wait at the gate too
        high();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    DMQ_ASSERT_TRUE(ran == 0);
    DMQ_ASSERT_TRUE(a.GetQueueSize() == 2 && b.GetQueueSize() == 2);

    gate.Open();
    // Blocking calls queue behind the held messages: all four ran once these return
    MakeDelegate(std::function<void()>([]() {}), a, TEST_TIMEOUT)();
    MakeDelegate(std::function<void()>([]() {}), b, TEST_TIMEOUT)();
    DMQ_ASSERT_TRUE(ran == 4);

    a.ExitThread();
    b.ExitThread();
    std::cout << "StartGate_HoldsUntilOpen() complete!" << std::endl;
}

// ExitThread() on a held thread returns promptly without running anything; a
// sender blocked on a queued message is released; the exit handler still runs.
static void StartGate_ExitWhileHeld()
{
    StartGate gate;
    Thread thread("GateExitThread");
    std::atomic<int> ran{ 0 };
    std::atomic<bool> exitRan{ false };
    thread.SetStartGate(&gate);
    thread.SetExitHandler(MakeDelegate([&]() { exitRan = true; }));
    thread.CreateThread();

    for (int i = 0; i < 3; i++)
        MakeDelegate([&]() { ran++; }, thread)();
    auto blockingCall = MakeDelegate(std::function<int()>([&]() { ran++; return 1; }), thread, WAIT_INFINITE);
    auto sender = std::async(std::launch::async, [&]() { return blockingCall.AsyncInvoke(); });
    while (thread.GetQueueSize() < 4) std::this_thread::sleep_for(std::chrono::milliseconds(1));

    auto t0 = std::chrono::steady_clock::now();
    thread.ExitThread();   // default ExitPolicy::DRAIN: still runs nothing while held
    DMQ_ASSERT_TRUE(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2));

    DMQ_ASSERT_TRUE(sender.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    DMQ_ASSERT_TRUE(!sender.get().has_value());
    DMQ_ASSERT_TRUE(ran == 0);
    DMQ_ASSERT_TRUE(exitRan);

    // Re-created while the gate is still closed: held again, then released by Open()
    thread.CreateThread();
    MakeDelegate([&]() { ran++; }, thread)();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    DMQ_ASSERT_TRUE(ran == 0);
    gate.Open();
    MakeDelegate(std::function<void()>([]() {}), thread, TEST_TIMEOUT)();
    DMQ_ASSERT_TRUE(ran == 1);
    thread.ExitThread();
    std::cout << "StartGate_ExitWhileHeld() complete!" << std::endl;
}

// Open() is permanent: threads created later pass straight through. Close()
// holds threads created from then on. No gate (nullptr) starts at once.
static void StartGate_OpenCloseAndNoGate()
{
    StartGate gate;
    gate.Open();
    DMQ_ASSERT_TRUE(gate.IsOpen());

    std::atomic<int> ran{ 0 };
    Thread late("GateLateThread");
    late.SetStartGate(&gate);
    late.CreateThread();
    MakeDelegate(std::function<void()>([&]() { ran++; }), late, TEST_TIMEOUT)();
    DMQ_ASSERT_TRUE(ran == 1);
    late.ExitThread();

    gate.Close();
    DMQ_ASSERT_TRUE(!gate.IsOpen());
    late.CreateThread();
    MakeDelegate([&]() { ran++; }, late)();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    DMQ_ASSERT_TRUE(ran == 1);
    gate.Open();
    MakeDelegate(std::function<void()>([]() {}), late, TEST_TIMEOUT)();
    DMQ_ASSERT_TRUE(ran == 2);
    late.ExitThread();

    // Gate removed: starts at once
    late.SetStartGate(nullptr);
    gate.Close();
    late.CreateThread();
    MakeDelegate(std::function<void()>([&]() { ran++; }), late, TEST_TIMEOUT)();
    DMQ_ASSERT_TRUE(ran == 3);
    late.ExitThread();
    std::cout << "StartGate_OpenCloseAndNoGate() complete!" << std::endl;
}

// A thread held longer than its watchdog timeout is not reported (a report
// would end the process in WatchdogHandler()); its watchdog runs once released.
static void StartGate_WatchdogIgnoresHeldThread()
{
    StartGate gate;
    Thread thread("GateWatchdogThread");
    thread.SetStartGate(&gate);
    thread.CreateThread(std::chrono::milliseconds(100));

    auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(400);
    while (std::chrono::steady_clock::now() < end)
    {
        Thread::WatchdogCheckAll();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    gate.Open();
    MakeDelegate(std::function<void()>([]() {}), thread, TEST_TIMEOUT)();
    // Released and idle: the thread refreshes its own watchdog
    end = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
    while (std::chrono::steady_clock::now() < end)
    {
        Thread::WatchdogCheckAll();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    thread.ExitThread();
    std::cout << "StartGate_WatchdogIgnoresHeldThread() complete!" << std::endl;
}

// Checks every registered thread for `ms`. A false watchdog report ends the
// process in WatchdogHandler(), so a test passes by getting through this.
static void WatchdogCheckFor(int ms)
{
    auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < end)
    {
        Thread::WatchdogCheckAll();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

// A watched thread that never receives a message still refreshes its own
// heartbeat (the timeout is set before the thread starts, so its first queue
// wait is finite).
static void Watchdog_IdleThreadNotReported()
{
    Thread thread("WatchdogIdleThread");
    thread.CreateThread(std::chrono::milliseconds(100));
    WatchdogCheckFor(400);
    thread.ExitThread();
    std::cout << "Watchdog_IdleThreadNotReported() complete!" << std::endl;
}

// After ExitThread(), a Thread object that still exists is no longer checked.
static void Watchdog_ExitedThreadNotReported()
{
    Thread thread("WatchdogExitedThread");
    thread.CreateThread(std::chrono::milliseconds(100));
    thread.ExitThread();
    WatchdogCheckFor(400);
    std::cout << "Watchdog_ExitedThreadNotReported() complete!" << std::endl;
}

// Re-created without a timeout, a thread drops the watchdog it had before.
static void Watchdog_RecreatedWithoutTimeoutNotReported()
{
    Thread thread("WatchdogRecreatedThread");
    thread.CreateThread(std::chrono::milliseconds(100));
    thread.ExitThread();
    thread.CreateThread();
    WatchdogCheckFor(400);
    thread.ExitThread();
    std::cout << "Watchdog_RecreatedWithoutTimeoutNotReported() complete!" << std::endl;
}

// The watchdog hook (dmq::os::SetWatchdogHook()). A real expiry ends the process
// in WatchdogHandler(), so these check the hook isn't called for live threads,
// and what WatchdogCheckAll()'s report passes it. os/freertos-bare-metal's
// Test 15 checks a real expiry: two hung threads, both reported, then the fault.
static std::atomic<int> s_watchdogHookCalls{0};
static const Thread* s_watchdogHookThread = nullptr;
static std::string s_watchdogHookName;
static dmq::Duration s_watchdogHookStalled{};

static void RecordWatchdogHook(const WatchdogInfo& info)
{
    s_watchdogHookThread = &info.thread;
    s_watchdogHookName = info.threadName;
    s_watchdogHookStalled = info.stalledFor;
    s_watchdogHookCalls++;
}

// An idle thread refreshes its heartbeat every timeout / DMQ_WATCHDOG_HEARTBEAT_DIVISOR
// (125 ms here), so only a stall of the whole process for over 375 ms could trip
// it (#77: a 100 ms timeout tripped on a loaded machine). Checked for 4 timeouts.
static void Watchdog_HookNotCalledForLiveThreads()
{
    Thread thread("WatchdogHookLiveThread");
    thread.CreateThread(std::chrono::milliseconds(500));
    s_watchdogHookCalls = 0;
    SetWatchdogHook(&RecordWatchdogHook);
    WatchdogCheckFor(2000);
    SetWatchdogHook(nullptr);
    thread.ExitThread();
    DMQ_ASSERT_TRUE(s_watchdogHookCalls == 0);
    std::cout << "Watchdog_HookNotCalledForLiveThreads() complete!" << std::endl;
}

static void Watchdog_ReportPassesThreadAndStall()
{
    Thread thread("WatchdogHookReportThread");
    s_watchdogHookCalls = 0;
    SetWatchdogHook(&RecordWatchdogHook);
    {
        // What WatchdogCheckAll() does for each expired thread; Finish() would fault
        dmq::os::detail::WatchdogReport report;
        report.Expired(thread, "WatchdogHookReportThread", std::chrono::milliseconds(250));
    }
    SetWatchdogHook(nullptr);
    {
        dmq::os::detail::WatchdogReport report;     // no hook: nothing called
        report.Expired(thread, "WatchdogHookReportThread", std::chrono::milliseconds(250));
    }
    DMQ_ASSERT_TRUE(s_watchdogHookCalls == 1);
    DMQ_ASSERT_TRUE(s_watchdogHookThread == &thread);
    DMQ_ASSERT_TRUE(s_watchdogHookName == "WatchdogHookReportThread");
    DMQ_ASSERT_TRUE(s_watchdogHookStalled == dmq::Duration(std::chrono::milliseconds(250)));
    std::cout << "Watchdog_ReportPassesThreadAndStall() complete!" << std::endl;
}

// detail::WatchdogTimeoutMs(): CreateThread()'s timeout check and conversion.
// The faults (negative, too long, under DIVISOR + 2 ticks) end the process, so
// only the accepted values are checked here.
static void Watchdog_TimeoutConversion()
{
    using dmq::os::detail::WatchdogTimeoutMs;
    const std::chrono::microseconds tick1ms(1000);
    DMQ_ASSERT_TRUE(WatchdogTimeoutMs(std::nullopt, tick1ms) == 0);
    DMQ_ASSERT_TRUE(WatchdogTimeoutMs(dmq::Duration::zero(), tick1ms) == 0);
    DMQ_ASSERT_TRUE(WatchdogTimeoutMs(std::chrono::milliseconds(100), tick1ms) == 100);
    // Rounded up, never to a shorter timeout
    DMQ_ASSERT_TRUE(WatchdogTimeoutMs(std::chrono::microseconds(100001), tick1ms) == 101);
    // The shortest one allowed: DIVISOR + 2 ticks
    const auto shortest = tick1ms * (dmq::WATCHDOG_HEARTBEAT_DIVISOR + 2);
    DMQ_ASSERT_TRUE(WatchdogTimeoutMs(std::chrono::duration_cast<dmq::Duration>(shortest), tick1ms)
        == static_cast<uint32_t>(dmq::WATCHDOG_HEARTBEAT_DIVISOR + 2));
    // A 100 Hz kernel tick: 60 ms is the shortest with the default divisor of 4
    const std::chrono::microseconds tick10ms(10000);
    const auto shortest10 = tick10ms * (dmq::WATCHDOG_HEARTBEAT_DIVISOR + 2);
    DMQ_ASSERT_TRUE(WatchdogTimeoutMs(std::chrono::duration_cast<dmq::Duration>(shortest10), tick10ms)
        == static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(shortest10).count()));
    // The longest one (about 12.4 days)
    DMQ_ASSERT_TRUE(WatchdogTimeoutMs(std::chrono::milliseconds(dmq::os::WATCHDOG_MAX_TIMEOUT_MS), tick1ms)
        == dmq::os::WATCHDOG_MAX_TIMEOUT_MS);
    std::cout << "Watchdog_TimeoutConversion() complete!" << std::endl;
}

// detail::ThreadWatchdog on its own: armed, watched from LoopStarted(), expired
// once the heartbeat is older than the timeout, alive again after Beat().
static void Watchdog_StateMachine()
{
    dmq::os::detail::ThreadWatchdog wd;
    dmq::Duration stalled{};
    DMQ_ASSERT_TRUE(!wd.IsArmed());
    DMQ_ASSERT_TRUE(wd.HeartbeatWait() < std::chrono::microseconds::zero());
    wd.LoopStarted();                       // no timeout: never watched
    DMQ_ASSERT_TRUE(!wd.Expired(stalled));

    wd.Arm(20);
    DMQ_ASSERT_TRUE(wd.IsArmed());
    // timeout / divisor, rounded up
    const int64_t d = static_cast<int64_t>(dmq::WATCHDOG_HEARTBEAT_DIVISOR);
    DMQ_ASSERT_TRUE(wd.HeartbeatWait() == std::chrono::microseconds((20000 + d - 1) / d));

    // Armed but the loop hasn't started (start handler, start gate): not watched
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    DMQ_ASSERT_TRUE(!wd.Expired(stalled));

    wd.LoopStarted();
    DMQ_ASSERT_TRUE(!wd.Expired(stalled));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    DMQ_ASSERT_TRUE(wd.Expired(stalled));
    DMQ_ASSERT_TRUE(stalled > dmq::Duration(std::chrono::milliseconds(20)));

    wd.Beat();
    DMQ_ASSERT_TRUE(!wd.Expired(stalled));

    // Re-armed (a thread created again): not watched until its loop starts,
    // whatever the old heartbeat was
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    wd.Arm(20);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    DMQ_ASSERT_TRUE(!wd.Expired(stalled));

    wd.LoopStarted();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    wd.Disarm();
    DMQ_ASSERT_TRUE(!wd.Expired(stalled));
    DMQ_ASSERT_TRUE(!wd.IsArmed());
    wd.Beat();                              // disarmed: no effect
    DMQ_ASSERT_TRUE(!wd.Expired(stalled));
    std::cout << "Watchdog_StateMachine() complete!" << std::endl;
}

// A start handler longer than the watchdog timeout isn't reported: watching
// starts with the loop. CreateThread() waits for the start handler, so the
// checks run on another thread meanwhile.
static void Watchdog_SlowStartHandlerNotReported()
{
    Thread thread("WatchdogSlowStartThread");
    thread.SetStartHandler(dmq::MakeDelegate(std::function<void()>([]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
    })));
    auto checks = std::async(std::launch::async, []() { WatchdogCheckFor(500); });
    thread.CreateThread(std::chrono::milliseconds(100));
    checks.get();
    thread.ExitThread();
    std::cout << "Watchdog_SlowStartHandlerNotReported() complete!" << std::endl;
}

// A handler that runs for most of the timeout, right after an idle wait, isn't
// reported: the loop refreshes the heartbeat when it wakes, so the handler gets
// the full timeout, not what was left of the last idle wait.
//
// Timeout 1000 ms, so the idle wait is 250 ms (DMQ_WATCHDOG_HEARTBEAT_DIVISOR 4)
// and each handler runs 840 ms: 160 ms to spare (#77: 40 ms, with a 250 ms
// timeout, tripped on a loaded machine).
static void Watchdog_HandlerAfterIdleGetsFullTimeout()
{
    static_assert(dmq::WATCHDOG_HEARTBEAT_DIVISOR == 4, "the margins below assume a 250 ms idle wait");
    Thread thread("WatchdogAfterIdleThread");
    thread.CreateThread(std::chrono::milliseconds(1000));
    std::atomic<bool> done{false};
    auto checks = std::async(std::launch::async, [&done]() {
        while (!done.load())
        {
            Thread::WatchdogCheckAll();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    });
    for (int i = 0; i < 4; ++i)
    {
        // Idle for part of a heartbeat wait (120 to 240 ms), then 840 ms of work.
        // Without the beat when the loop wakes, the handler would have only
        // 1000 ms minus the idle time, under 840 ms for the last two rounds, so
        // this fails if that beat is missing.
        std::this_thread::sleep_for(std::chrono::milliseconds(120 + 40 * i));
        MakeDelegate(std::function<void()>([]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(840));
        }), thread, TEST_TIMEOUT)();
    }
    done.store(true);
    checks.get();
    thread.ExitThread();
    std::cout << "Watchdog_HandlerAfterIdleGetsFullTimeout() complete!" << std::endl;
}

// dmq::ThisThread::ThreadCheck(): refreshes the calling thread's watchdog from
// code that doesn't know its Thread, so a handler longer than the timeout that
// calls it isn't reported. Off an IThread worker it does nothing.
struct ThreadCheckCounter : public dmq::IThread
{
    int checks = 0;
    bool DispatchDelegate(std::shared_ptr<dmq::DelegateMsg>) override { return false; }
    bool IsCurrentThread() override { return true; }
    void ThreadCheck() override { checks++; }
};

static void Watchdog_ThisThreadThreadCheck()
{
    dmq::ThisThread::ThreadCheck();         // main(): no IThread, nothing happens
    ThreadCheckCounter counter;
    {
        CurrentThreadScope scope(&counter);
        dmq::ThisThread::ThreadCheck();
        dmq::ThisThread::ThreadCheck();
    }
    dmq::ThisThread::ThreadCheck();
    DMQ_ASSERT_TRUE(counter.checks == 2);

    Thread thread("WatchdogThisThreadCheck");
    thread.CreateThread(std::chrono::milliseconds(100));
    auto checks = std::async(std::launch::async, []() { WatchdogCheckFor(500); });
    MakeDelegate(std::function<void()>([]() {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(400);
        while (std::chrono::steady_clock::now() < end)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            dmq::ThisThread::ThreadCheck();
        }
    }), thread, TEST_TIMEOUT)();
    checks.get();
    thread.ExitThread();
    std::cout << "Watchdog_ThisThreadThreadCheck() complete!" << std::endl;
}
#endif // StartGate ports

// The fault hook (dmq::util::SetFaultHook()). FaultHandler() itself ends the
// process, so this calls RunFaultHook(), which the default FaultHandler() calls.
static int s_faultHookCalls = 0;
static std::string s_faultHookFile;
static unsigned short s_faultHookLine = 0;

static void RecordFaultHook(const char* file, unsigned short line)
{
    s_faultHookCalls++;
    s_faultHookFile = file;
    s_faultHookLine = line;
    dmq::util::RunFaultHook("inner.cpp", 2);    // a fault inside the hook: not called again
}

static void FaultHook_CalledOnceWithFileAndLine()
{
    s_faultHookCalls = 0;                       // the test app runs each suite 3 times
    dmq::util::RunFaultHook("none.cpp", 1);     // no hook set: nothing happens
    dmq::util::SetFaultHook(&RecordFaultHook);
    dmq::util::RunFaultHook("fault.cpp", 42);
    DMQ_ASSERT_TRUE(s_faultHookCalls == 1);
    DMQ_ASSERT_TRUE(s_faultHookFile == "fault.cpp" && s_faultHookLine == 42);
    dmq::util::RunFaultHook("again.cpp", 7);    // runs again once the first call returned
    DMQ_ASSERT_TRUE(s_faultHookCalls == 2 && s_faultHookLine == 7);
    dmq::util::SetFaultHook(nullptr);
    dmq::util::RunFaultHook("none.cpp", 1);
    DMQ_ASSERT_TRUE(s_faultHookCalls == 2);
    std::cout << "FaultHook_CalledOnceWithFileAndLine() complete!" << std::endl;
}

#if (defined(DMQ_THREAD_STDLIB) || defined(DMQ_THREAD_WIN32) || defined(DMQ_THREAD_POSIX)) && (defined(_WIN32) || defined(__linux__))
// SetCoreAffinity(): a pinned thread runs only on its core
static int CurrentCoreOnThread() { return dmq::os::detail::GetCurrentCore(); }

// The cores this process may use (bit n = core n, cores 0-31)
static uint32_t AllowedCores()
{
#if defined(_WIN32)
    DWORD_PTR process = 0, system = 0;
    if (!GetProcessAffinityMask(GetCurrentProcess(), &process, &system))
        return 1;
    return static_cast<uint32_t>(process & 0xFFFFFFFFu);
#else
    cpu_set_t set;
    CPU_ZERO(&set);
    if (sched_getaffinity(0, sizeof(set), &set) != 0)
        return 1;
    uint32_t mask = 0;
    for (int core = 0; core < 32; core++)
        if (CPU_ISSET(core, &set))
            mask |= 1u << core;
    return mask;
#endif
}

static void CoreAffinity_PinnedThreadRunsOnItsCore()
{
    const uint32_t allowed = AllowedCores();
    DMQ_ASSERT_TRUE(allowed != 0);
    int first = 0, last = 31;
    while (!(allowed & (1u << first))) first++;
    while (!(allowed & (1u << last))) last--;

    for (int core : { first, last }) {
        Thread t("CoreAffinityThread");
        t.SetCoreAffinity(1u << core);
        DMQ_ASSERT_TRUE(t.GetCoreAffinity() == (1u << core));
        t.CreateThread();
        // Ask several times: an unpinned thread would be moved between cores
        for (int i = 0; i < 20; i++) {
            DMQ_ASSERT_TRUE(MakeDelegate(&CurrentCoreOnThread, t, WAIT_INFINITE)() == core);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        t.ExitThread();
    }

    // 0, the default: any core, no change
    Thread any("AnyCoreThread");
    DMQ_ASSERT_TRUE(any.GetCoreAffinity() == 0);
    any.CreateThread();
    DMQ_ASSERT_TRUE(MakeDelegate(&CurrentCoreOnThread, any, WAIT_INFINITE)() >= 0);
    any.ExitThread();
}
#endif

static void Immortal_ConcurrentFirstUseRunsConstructorOnce()
{
    static std::atomic<int> s_ctorCalls{0};
    s_ctorCalls.store(0);

    struct SlowInit {
        int magic = 0;
        SlowInit() {
            s_ctorCalls.fetch_add(1);
            dmq::ThisThread::sleep_for(std::chrono::milliseconds(15));
            magic = 0x5A5A1234;
        }
    };

    dmq::detail::Immortal<SlowInit> holder;
    constexpr int N = 8;
    std::atomic<bool> go{false};
    std::array<SlowInit*, N> ptrs{};
    std::array<int, N> magics{};
    std::vector<std::thread> threads;
    threads.reserve(N);

    for (int i = 0; i < N; ++i) {
        threads.emplace_back([&, i]() {
            while (!go.load(std::memory_order_acquire))
                std::this_thread::yield();
            SlowInit& obj = holder.Get();
            ptrs[i] = &obj;
            magics[i] = obj.magic;
        });
    }
    go.store(true, std::memory_order_release);
    for (auto& t : threads)
        t.join();

    DMQ_ASSERT_TRUE(s_ctorCalls.load() == 1);
    for (int i = 0; i < N; ++i) {
        DMQ_ASSERT_TRUE(ptrs[i] == ptrs[0]);
        DMQ_ASSERT_TRUE(magics[i] == 0x5A5A1234);
    }
}

#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
static void Immortal_ThrowingConstructorResetsState()
{
    static int s_attempts = 0;
    s_attempts = 0;

    struct ThrowOnce {
        int value = 0;
        ThrowOnce() {
            if (++s_attempts == 1)
                throw std::runtime_error("transient ctor failure");
            value = 0x12345678;
        }
    };

    dmq::detail::Immortal<ThrowOnce> holder;
    bool threw = false;
    try {
        (void)holder.Get();
    } catch (const std::runtime_error&) {
        threw = true;
    }
    DMQ_ASSERT_TRUE(threw);
    DMQ_ASSERT_TRUE(s_attempts == 1);

    // Second call must not hang: state was reset to NOT_STARTED on unwind
    ThrowOnce& obj = holder.Get();
    DMQ_ASSERT_TRUE(s_attempts == 2);
    DMQ_ASSERT_TRUE(obj.value == 0x12345678);
    DMQ_ASSERT_TRUE(&holder.Get() == &obj);
    DMQ_ASSERT_TRUE(s_attempts == 2);

    // Also verify dmq::Init() is idempotent
    dmq::Init();
    dmq::Init();
}
#endif

void DelegateThreadsTests()
{
    workerThread1.CreateThread();
    workerThread2.CreateThread();

    FreeTests();
    MemberTests();
    MemberSpTests();
    FunctionTests();

    workerThread1.ExitThread();
    workerThread2.ExitThread();

    ThreadFullPolicyTests();

#if !defined(DMQ_THREAD_NONE)
    Hooks_StartAndExitRunOnThreadInOrder();
    Hooks_ExitRunsOnSelfExit();
    Hooks_IdleFiresOnlyWhenQuiet();
    Hooks_GetCurrent();
#if defined(DMQ_THREAD_STDLIB) || defined(DMQ_THREAD_WIN32) || defined(DMQ_THREAD_QT) || defined(DMQ_THREAD_POSIX)
    Hooks_CurrentThreadScope();
    IsCurrentThread_WhileExiting();
#endif
#endif

#if defined(DMQ_THREAD_STDLIB) || defined(DMQ_THREAD_WIN32) || defined(DMQ_THREAD_QT) || defined(DMQ_THREAD_POSIX)
    ExitPolicy_Drain_RunsQueuedMessages();
    ExitPolicy_Discard_SkipsQueuedMessages();
    ExitPolicy_Discard_ReleasesBlockedSender();
    ExitPortableTest::Run();
#endif

#if defined(DMQ_THREAD_STDLIB) || defined(DMQ_THREAD_WIN32) || defined(DMQ_THREAD_QT) || defined(DMQ_THREAD_POSIX)
    StartGate_HoldsUntilOpen();
    StartGate_ExitWhileHeld();
    StartGate_OpenCloseAndNoGate();
    StartGate_WatchdogIgnoresHeldThread();
    Watchdog_IdleThreadNotReported();
    Watchdog_ExitedThreadNotReported();
    Watchdog_RecreatedWithoutTimeoutNotReported();
    Watchdog_HookNotCalledForLiveThreads();
    Watchdog_ReportPassesThreadAndStall();
    Watchdog_TimeoutConversion();
    Watchdog_StateMachine();
    Watchdog_SlowStartHandlerNotReported();
    Watchdog_HandlerAfterIdleGetsFullTimeout();
    Watchdog_ThisThreadThreadCheck();
#endif
    FaultHook_CalledOnceWithFileAndLine();
#if (defined(DMQ_THREAD_STDLIB) || defined(DMQ_THREAD_WIN32) || defined(DMQ_THREAD_POSIX)) && (defined(_WIN32) || defined(__linux__))
    CoreAffinity_PinnedThreadRunsOnItsCore();
#endif
#if defined(DMQ_HAS_START_GATE)
    StartGatePortableTest::Run();
#endif
    StackPortableTest::Run(/*realStacks=*/false);   // desktop: both values unknown
    ClockPortableTest::Run();
    PriorityPortableTest::Run(/*priorityOrder=*/false);   // desktop: several cores
    CountingSemaphorePortableTest::Run();
    Immortal_ConcurrentFirstUseRunsConstructorOnce();
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
    Immortal_ThrowingConstructorResetsState();
#endif
}