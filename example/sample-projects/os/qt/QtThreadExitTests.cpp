/// @file QtThreadExitTests.cpp
/// @brief Qt port: ExitThread() while a producer is blocked on a full
/// FullPolicy::TIMEOUT queue, then re-creating the thread.
///
/// Regression tests for QtThread::ExitThread():
/// - A producer blocked waiting for queue space returns when the thread exits,
///   instead of waiting out the dispatch timeout or queuing its message behind
///   the quit, where it would never run.
/// - An async-wait (WAIT_INFINITE) producer blocked the same way returns with
///   no value instead of hanging.
/// - A re-created thread starts with a queue count of 0 and works normally.
/// - Run under AddressSanitizer, the exits also cover the Worker being deleted
///   by its own thread before ExitThread() returns.
/// - A handler that exits its own thread, with messages and an async-wait
///   sender queued behind it, and keeps running a while: the queued messages
///   are canceled and reported (THREAD/DISCARDED), the sender returns at once,
///   the thread can be created again while the old one is still running, and
///   the old QThread is deleted only once it has finished, as the main thread
///   runs Qt's deferred deletes (deleting it while running is a qFatal). The
///   old worker no longer touches the new thread's queue count.

#include "delegate-mq/DelegateMQ.h"
#include <QCoreApplication>
#include <QPointer>
#include <QThread>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <thread>

using namespace dmq;
using namespace dmq::os;
using namespace std::chrono;

namespace {

// Long enough that a producer still blocked when the test checks would show
// up as a timing failure, not a pass.
constexpr auto DISPATCH_TIMEOUT = seconds(10);
constexpr auto RETURN_LIMIT = milliseconds(2000);
constexpr int ITERATIONS = 10;

std::atomic<int> g_producerRan{ 0 };

void ProducerMsg() { g_producerRan++; }
int Add(int a, int b) { g_producerRan++; return a + b; }

// Occupy the worker with a slow message, then fill the single queue slot.
void FillQueue(Thread& t)
{
    MakeDelegate(+[]() { std::this_thread::sleep_for(milliseconds(200)); }, t)();
    std::this_thread::sleep_for(milliseconds(20));
    MakeDelegate(+[]() {}, t)();
}

// Producer blocked on a full queue when ExitThread() runs. invoke() is the
// blocked dispatch; it runs on its own thread.
template <typename Invoke>
void ExitWithBlockedProducer(Thread& t, int iteration, Invoke invoke)
{
    DMQ_ASSERT_TRUE(t.CreateThread());
    DMQ_ASSERT_TRUE(t.GetQueueSize() == 0);

    FillQueue(t);

    std::atomic<bool> returned{ false };
    std::thread producer([&]() {
        invoke();
        returned = true;
    });

    // Vary the timing so ExitThread() lands at different points of the wait
    std::this_thread::sleep_for(milliseconds(30 + (iteration % 7) * 10));
    DMQ_ASSERT_TRUE(!returned.load());  // queue full: still blocked

    auto start = steady_clock::now();
    t.ExitThread();
    producer.join();
    auto elapsed = steady_clock::now() - start;

    // Returned with the exit, not after DISPATCH_TIMEOUT
    DMQ_ASSERT_TRUE(elapsed < RETURN_LIMIT);

    // Dropped, not queued behind the quit: it never ran and isn't counted
    DMQ_ASSERT_TRUE(g_producerRan.exchange(0) == 0);
    DMQ_ASSERT_TRUE(t.GetQueueSize() == 0);

    // The re-created thread works normally
    DMQ_ASSERT_TRUE(t.CreateThread());
    DMQ_ASSERT_TRUE(t.GetQueueSize() == 0);
    auto add = MakeDelegate(&Add, t, WAIT_INFINITE);
    auto sum = add.AsyncInvoke(2, 3);
    DMQ_ASSERT_TRUE(sum.has_value() && sum.value() == 5);
    g_producerRan = 0;
    t.ExitThread();
}

void ExitThread_ReleasesBlockedProducer()
{
    Thread t("ExitBlockedProducer", 1, FullPolicy::TIMEOUT, DISPATCH_TIMEOUT);
    for (int i = 0; i < ITERATIONS; i++)
        ExitWithBlockedProducer(t, i, [&t]() { MakeDelegate(&ProducerMsg, t)(); });
    std::cout << "ExitThread_ReleasesBlockedProducer() complete!" << std::endl;
}

void ExitThread_ReleasesBlockedAsyncWaitProducer()
{
    Thread t("ExitBlockedWaitProducer", 1, FullPolicy::TIMEOUT, DISPATCH_TIMEOUT);
    for (int i = 0; i < ITERATIONS; i++)
    {
        ExitWithBlockedProducer(t, i, [&t]() {
            auto add = MakeDelegate(&Add, t, WAIT_INFINITE);
            auto sum = add.AsyncInvoke(1, 1);
            DMQ_ASSERT_TRUE(!sum.has_value());  // dropped: no return value
        });
    }
    std::cout << "ExitThread_ReleasesBlockedAsyncWaitProducer() complete!" << std::endl;
}

// --- Self-exit with messages queued behind it ---

Thread* g_selfThread = nullptr;
std::atomic<bool> g_selfGo{ false };
std::atomic<bool> g_selfRunning{ false };
std::atomic<bool> g_selfExited{ false };
std::atomic<int> g_selfDiscarded{ 0 };

void OnSelfExitError(const dmq::ErrorEvent& e)
{
    if (e.source == dmq::ErrorSource::THREAD &&
        e.code == static_cast<int>(dmq::ThreadError::DISCARDED) &&
        e.name != nullptr && std::strcmp(e.name, "QtSelfExit") == 0)
        g_selfDiscarded += e.aux;
}

// Exits its own thread once the test has queued messages behind it, then
// keeps the old QThread running while the test re-creates the Thread
void SelfExitThenLinger()
{
    g_selfRunning = true;
    while (!g_selfGo.load())
        std::this_thread::sleep_for(milliseconds(1));
    g_selfThread->ExitThread();
    g_selfExited = true;
    std::this_thread::sleep_for(milliseconds(200));
}

// Deliver the main thread's posted events, deferred deletes included: main()
// never runs exec()
void PumpMainEvents(milliseconds duration)
{
    const auto end = steady_clock::now() + duration;
    while (steady_clock::now() < end)
    {
        QCoreApplication::processEvents();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        std::this_thread::sleep_for(milliseconds(10));
    }
}

void SelfExit_CancelsQueued_DeletesQThreadWhenFinished()
{
    Thread t("QtSelfExit");
    g_selfThread = &t;
    const dmq::ErrorHandler previous = dmq::GetErrorHandler();
    dmq::SetErrorHandler(&OnSelfExitError);

    DMQ_ASSERT_TRUE(t.CreateThread());
    for (int i = 0; i < ITERATIONS; i++)
    {
        g_selfGo = false;
        g_selfRunning = false;
        g_selfExited = false;
        g_selfDiscarded = 0;
        g_producerRan = 0;
        QPointer<QThread> oldThread(t.GetThreadId());
        DMQ_ASSERT_TRUE(!oldThread.isNull());

        MakeDelegate(&SelfExitThenLinger, t)();
        for (int m = 0; m < 3; m++)
            MakeDelegate(&ProducerMsg, t)();

        // Queued behind the self-exit: canceled by it, so it returns at once
        // with no value, not after its timeout
        std::atomic<bool> waitReturned{ false };
        std::thread waiter([&]() {
            auto add = MakeDelegate(&Add, t, DISPATCH_TIMEOUT);
            auto sum = add.AsyncInvoke(1, 1);
            DMQ_ASSERT_TRUE(!sum.has_value());
            waitReturned = true;
        });
        // The self-exit handler is running and all 4 messages are queued behind it
        for (int w = 0; w < 1000 && !(g_selfRunning.load() && t.GetQueueSize() == 4); w++)
            std::this_thread::sleep_for(milliseconds(5));
        DMQ_ASSERT_TRUE(g_selfRunning.load() && t.GetQueueSize() == 4);

        const auto start = steady_clock::now();
        g_selfGo = true;
        while (!g_selfExited.load())
            std::this_thread::sleep_for(milliseconds(1));
        DMQ_ASSERT_TRUE(!t.IsThreadCreated());
        DMQ_ASSERT_TRUE(t.GetQueueSize() == 0);

        // Again at once, while the old QThread still runs its last handler
        DMQ_ASSERT_TRUE(t.CreateThread());
        waiter.join();
        DMQ_ASSERT_TRUE(waitReturned.load());
        DMQ_ASSERT_TRUE(steady_clock::now() - start < RETURN_LIMIT);

        // Deferred deletes run while the old QThread lingers, then after
        PumpMainEvents(milliseconds(400));
        DMQ_ASSERT_TRUE(oldThread.isNull());   // deleted once it finished

        DMQ_ASSERT_TRUE(g_producerRan.load() == 0);   // canceled, never run
        DMQ_ASSERT_TRUE(g_selfDiscarded.load() == 4);  // reported

        // The new thread's queue count is its own
        DMQ_ASSERT_TRUE(t.GetQueueSize() == 0);
        auto add = MakeDelegate(&Add, t, WAIT_INFINITE);
        auto sum = add.AsyncInvoke(2, 3);
        DMQ_ASSERT_TRUE(sum.has_value() && sum.value() == 5);
        DMQ_ASSERT_TRUE(t.GetQueueSize() == 0);
    }
    t.ExitThread();
    dmq::SetErrorHandler(previous);
    g_selfThread = nullptr;
    g_producerRan = 0;
    std::cout << "SelfExit_CancelsQueued_DeletesQThreadWhenFinished() complete!" << std::endl;
}

} // namespace

void QtThreadExitTests()
{
    ExitThread_ReleasesBlockedProducer();
    ExitThread_ReleasesBlockedAsyncWaitProducer();
    SelfExit_CancelsQueued_DeletesQThreadWhenFinished();
    std::cout << "QtThreadExitTests() complete!" << std::endl;
}
