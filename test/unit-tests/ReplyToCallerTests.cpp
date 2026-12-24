/// @file ReplyToCallerTests.cpp
/// @brief Unit tests for dmq::util::ReplyToCaller, ReplyScope, and AsyncRequest.

#include "delegate-mq/DelegateMQ.h"
#include <atomic>
#include <chrono>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

#if defined(DMQ_HAS_THREADING)

using namespace dmq;
using namespace dmq::os;
using namespace dmq::util;

namespace {

template <typename Pred>
bool WaitFor(Pred pred, std::chrono::milliseconds timeout = std::chrono::milliseconds(2000))
{
    auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred())
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return pred();
}

struct CalcMsg {
    int id = 0;
    std::string label;
};

int AddFree(int a, int b)
{
    return a + b;
}

class MathWorker {
public:
    int Multiply(int a, int b) { return a * b; }
    int ScaleConst(int v) const { return v * m_factor; }
    void Touch(int delta) { m_touched.fetch_add(delta); }
    CalcMsg MakeMsg(int id, const std::string& tag) const
    {
        return CalcMsg{ id, tag + "_ok" };
    }

    int GetTouched() const { return m_touched.load(); }

private:
    int m_factor = 7;
    std::atomic<int> m_touched{ 0 };
};

class PrimeWorker {
public:
    explicit PrimeWorker(Thread& thread) : m_thread(thread) {}

    void IsPrimeAsync(int n, ReplyToCaller<void(int, bool)> reply)
    {
        MakeDelegate(this, &PrimeWorker::ComputePrime, m_thread).AsyncInvoke(n, std::move(reply));
    }

private:
    void ComputePrime(int n, ReplyToCaller<void(int, bool)> reply)
    {
        bool prime = n >= 2;
        for (int i = 2; prime && i * i <= n; ++i) {
            if (n % i == 0)
                prime = false;
        }
        (void)reply(n, prime);
    }

    Thread& m_thread;
};

struct UiClient {
    ReplyScope replies;
    std::atomic<int> count{ 0 };
    std::atomic<int> lastVal{ 0 };
    std::atomic<bool> lastPrime{ false };
    std::atomic<IThread*> lastThread{ nullptr };

    void OnPrime(int n, bool isPrime)
    {
        lastVal.store(n);
        lastPrime.store(isPrime);
        lastThread.store(ThisThread::GetCurrent());
        count.fetch_add(1);
    }

    void OnInt(int v)
    {
        lastVal.store(v);
        lastThread.store(ThisThread::GetCurrent());
        count.fetch_add(1);
    }

    void OnIntConst(int v) const
    {
        (void)v;
        const_cast<UiClient*>(this)->count.fetch_add(1);
    }

    void OnVoid()
    {
        lastThread.store(ThisThread::GetCurrent());
        count.fetch_add(1);
    }

    void OnMsg(const CalcMsg& msg)
    {
        lastVal.store(msg.id);
        lastLabel = msg.label;
        lastThread.store(ThisThread::GetCurrent());
        count.fetch_add(1);
    }

    std::string lastLabel;
};

std::atomic<int> g_freeReplyVal{ 0 };
std::atomic<IThread*> g_freeReplyThread{ nullptr };

void OnFreeReply(int v)
{
    g_freeReplyVal.store(v);
    g_freeReplyThread.store(ThisThread::GetCurrent());
}

} // namespace

void ReplyToCallerTests()
{
    std::cout << "Starting ReplyToCallerTests..." << std::endl;

    Thread workerThread("RtcWorker");
    Thread uiThread("RtcUi");
    Thread netThread("RtcNet");
    DMQ_ASSERT_TRUE(workerThread.CreateThread());
    DMQ_ASSERT_TRUE(uiThread.CreateThread());
    DMQ_ASSERT_TRUE(netThread.CreateThread());

    // ------------------------------------------------------------------
    // 1. Service-side ReplyToCaller routes back to the exact requesting
    //    IThread (uiThread, netThread), or runs inline on worker when called
    //    from main() (non-IThread).
    // ------------------------------------------------------------------
    {
        PrimeWorker svc(workerThread);
        UiClient uiClient;
        UiClient netClient;

        MakeDelegate([&]() {
            auto r = uiClient.replies.MakeReply(&uiClient, &UiClient::OnPrime);
            DMQ_ASSERT_TRUE(r.GetCallerThread() == &uiThread);
            svc.IsPrimeAsync(97, std::move(r));
        }, uiThread).AsyncInvoke();

        MakeDelegate([&]() {
            auto r = netClient.replies.MakeReply(&netClient, &UiClient::OnPrime);
            DMQ_ASSERT_TRUE(r.GetCallerThread() == &netThread);
            svc.IsPrimeAsync(100, std::move(r));
        }, netThread).AsyncInvoke();

        std::atomic<bool> mainDone{ false };
        std::atomic<IThread*> mainReplyThread{ nullptr };
        std::atomic<bool> mainPrime{ true };
        auto mainReply = MakeReplyToCaller([&](int n, bool p) {
            DMQ_ASSERT_TRUE(n == 121);
            mainPrime.store(p);
            mainReplyThread.store(ThisThread::GetCurrent());
            mainDone.store(true);
        });
        DMQ_ASSERT_TRUE(mainReply.GetCallerThread() == nullptr);
        svc.IsPrimeAsync(121, std::move(mainReply));

        DMQ_ASSERT_TRUE(WaitFor([&] {
            return uiClient.count.load() == 1 &&
                   netClient.count.load() == 1 &&
                   mainDone.load();
        }));

        DMQ_ASSERT_TRUE(uiClient.lastVal.load() == 97);
        DMQ_ASSERT_TRUE(uiClient.lastPrime.load() == true);
        DMQ_ASSERT_TRUE(uiClient.lastThread.load() == &uiThread);

        DMQ_ASSERT_TRUE(netClient.lastVal.load() == 100);
        DMQ_ASSERT_TRUE(netClient.lastPrime.load() == false);
        DMQ_ASSERT_TRUE(netClient.lastThread.load() == &netThread);

        DMQ_ASSERT_TRUE(mainPrime.load() == false);
        DMQ_ASSERT_TRUE(mainReplyThread.load() == &workerThread);
    }

    // ------------------------------------------------------------------
    // 2. Explicit reply thread from main() + free function + Priority::URGENT
    // ------------------------------------------------------------------
    {
        g_freeReplyVal.store(0);
        g_freeReplyThread.store(nullptr);

        auto reply = MakeReplyToCaller(&OnFreeReply, uiThread);
        reply.SetPriority(Priority::URGENT);
        DMQ_ASSERT_TRUE(reply.GetCallerThread() == &uiThread);
        DMQ_ASSERT_TRUE(reply.GetPriority() == Priority::URGENT);

        AsyncRequest(&AddFree, workerThread, std::move(reply), 19, 23);

        DMQ_ASSERT_TRUE(WaitFor([&] { return g_freeReplyVal.load() == 42; }));
        DMQ_ASSERT_TRUE(g_freeReplyThread.load() == &uiThread);
    }

    // ------------------------------------------------------------------
    // 3. AsyncRequest across raw member, const member, void work, const T&
    //    reply, lambda work, and shared_ptr (alive + expired target).
    // ------------------------------------------------------------------
    {
        MathWorker math;
        UiClient ui;

        // Raw member function
        MakeDelegate([&]() {
            AsyncRequest(&math, &MathWorker::Multiply, workerThread,
                         ui.replies.MakeReply(&ui, &UiClient::OnInt), 6, 7);
        }, uiThread).AsyncInvoke();
        DMQ_ASSERT_TRUE(WaitFor([&] { return ui.count.load() == 1; }));
        DMQ_ASSERT_TRUE(ui.lastVal.load() == 42);
        DMQ_ASSERT_TRUE(ui.lastThread.load() == &uiThread);

        // Const member function
        const MathWorker* cmath = &math;
        MakeDelegate([&]() {
            AsyncRequest(cmath, &MathWorker::ScaleConst, workerThread,
                         ui.replies.MakeReply(&ui, &UiClient::OnInt), 5);
        }, uiThread).AsyncInvoke();
        DMQ_ASSERT_TRUE(WaitFor([&] { return ui.count.load() == 2; }));
        DMQ_ASSERT_TRUE(ui.lastVal.load() == 35);

        // Void-returning work + ReplyToCaller<void()>
        MakeDelegate([&]() {
            AsyncRequest(&math, &MathWorker::Touch, workerThread,
                         ui.replies.MakeReply(&ui, &UiClient::OnVoid), 11);
        }, uiThread).AsyncInvoke();
        DMQ_ASSERT_TRUE(WaitFor([&] { return ui.count.load() == 3; }));
        DMQ_ASSERT_TRUE(math.GetTouched() == 11);
        DMQ_ASSERT_TRUE(ui.lastThread.load() == &uiThread);

        // const T& reply parameter with non-trivial struct
        MakeDelegate([&]() {
            AsyncRequest(cmath, &MathWorker::MakeMsg, workerThread,
                         ui.replies.MakeReply(&ui, &UiClient::OnMsg),
                         88, std::string("req"));
        }, uiThread).AsyncInvoke();
        DMQ_ASSERT_TRUE(WaitFor([&] { return ui.count.load() == 4; }));
        DMQ_ASSERT_TRUE(ui.lastVal.load() == 88);
        DMQ_ASSERT_TRUE(ui.lastLabel == "req_ok");
        DMQ_ASSERT_TRUE(ui.lastThread.load() == &uiThread);

        // Lambda work
        MakeDelegate([&]() {
            AsyncRequest([](int x) { return x + 100; }, workerThread,
                         ui.replies.MakeReply(&ui, &UiClient::OnInt), 23);
        }, uiThread).AsyncInvoke();
        DMQ_ASSERT_TRUE(WaitFor([&] { return ui.count.load() == 5; }));
        DMQ_ASSERT_TRUE(ui.lastVal.load() == 123);

        // shared_ptr work: alive target delivers result
        auto spMath = std::make_shared<MathWorker>();
        MakeDelegate([&]() {
            AsyncRequest(spMath, &MathWorker::Multiply, workerThread,
                         ui.replies.MakeReply(&ui, &UiClient::OnInt), 9, 9);
        }, uiThread).AsyncInvoke();
        DMQ_ASSERT_TRUE(WaitFor([&] { return ui.count.load() == 6; }));
        DMQ_ASSERT_TRUE(ui.lastVal.load() == 81);

        // shared_ptr work: expired target does NOT deliver a bogus default Ret{},
        // and increments ReplyScope::GetAbandonedCount().
        DMQ_ASSERT_TRUE(ui.replies.GetAbandonedCount() == 0);
        std::atomic<bool> gateOpen{ false };
        MakeDelegate([&]() {
            while (!gateOpen.load())
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }, workerThread).AsyncInvoke();

        auto doomed = std::make_shared<MathWorker>();
        AsyncRequest(doomed, &MathWorker::Multiply, workerThread,
                     ui.replies.MakeReply(&ui, &UiClient::OnInt, uiThread), 3, 4);
        doomed.reset();
        gateOpen.store(true);
        // Drain workerThread then uiThread
        (void)MakeDelegate(+[] {}, workerThread, WAIT_INFINITE).AsyncInvoke();
        (void)MakeDelegate(+[] {}, uiThread, WAIT_INFINITE).AsyncInvoke();
        DMQ_ASSERT_TRUE(ui.count.load() == 6); // unchanged!
        DMQ_ASSERT_TRUE(ui.replies.GetAbandonedCount() == 1);
        ui.replies.ResetAbandonedCount();
        DMQ_ASSERT_TRUE(ui.replies.GetAbandonedCount() == 0);
    }

    // ------------------------------------------------------------------
    // 4. ReplyScope::CancelAll() skips queued work and suppresses late
    //    replies, counts cancellations, and stays reusable afterward.
    // ------------------------------------------------------------------
    {
        ReplyScope scope;
        std::atomic<int> workRan{ 0 };
        std::atomic<int> repliesRan{ 0 };
        std::atomic<bool> gateOpen{ false };

        // Block workerThread so our queued AsyncRequest sits in its queue
        MakeDelegate([&]() {
            while (!gateOpen.load())
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }, workerThread).AsyncInvoke();

        auto r1 = scope.MakeReply([&](int) { repliesRan.fetch_add(1); }, uiThread);
        DMQ_ASSERT_TRUE(!r1.IsCancelled());
        AsyncRequest([&](int x) {
            workRan.fetch_add(1);
            return x * 2;
        }, workerThread, r1, 10);

        // Cancel before worker gets to it
        scope.CancelAll();
        DMQ_ASSERT_TRUE(r1.IsCancelled());

        gateOpen.store(true);
        (void)MakeDelegate(+[] {}, workerThread, WAIT_INFINITE).AsyncInvoke();
        (void)MakeDelegate(+[] {}, uiThread, WAIT_INFINITE).AsyncInvoke();

        DMQ_ASSERT_TRUE(workRan.load() == 0);    // cancelled before work ran!
        DMQ_ASSERT_TRUE(repliesRan.load() == 0);
        DMQ_ASSERT_TRUE(scope.GetCancelledCount() == 1);

        // Invoking the stale reply directly also returns false and increments count
        DMQ_ASSERT_TRUE(!r1(99));
        DMQ_ASSERT_TRUE(scope.GetCancelledCount() == 2);

        // Scope is reusable after CancelAll()
        scope.ResetCancelledCount();
        DMQ_ASSERT_TRUE(scope.GetCancelledCount() == 0);

        std::atomic<int> freshVal{ 0 };
        AsyncRequest(&AddFree, workerThread,
                     scope.MakeReply([&](int v) { freshVal.store(v); }, uiThread),
                     10, 20);
        DMQ_ASSERT_TRUE(WaitFor([&] { return freshVal.load() == 30; }));
    }

    // ------------------------------------------------------------------
    // 5. ~ReplyScope() invalidates outstanding replies when owner dies,
    //    and cross-thread CancelAll() waits for an active callback to finish.
    // ------------------------------------------------------------------
    {
        std::atomic<int> invokedAfterDestroy{ 0 };
        ReplyToCaller<void(int)> danglingReply;
        {
            ReplyScope shortLived;
            danglingReply = shortLived.MakeReply([&](int) {
                invokedAfterDestroy.fetch_add(1);
            }, uiThread);
            DMQ_ASSERT_TRUE(!danglingReply.IsCancelled());
        } // shortLived destroyed here

        DMQ_ASSERT_TRUE(danglingReply.IsCancelled());
        DMQ_ASSERT_TRUE(!danglingReply(7));
        (void)MakeDelegate(+[] {}, uiThread, WAIT_INFINITE).AsyncInvoke();
        DMQ_ASSERT_TRUE(invokedAfterDestroy.load() == 0);

        // Cross-thread CancelAll() waits for an active callback on uiThread
        ReplyScope scope;
        std::atomic<bool> inCallback{ false };
        std::atomic<bool> callbackDone{ false };

        auto slowReply = scope.MakeReply([&](int) {
            inCallback.store(true);
            std::this_thread::sleep_for(std::chrono::milliseconds(80));
            callbackDone.store(true);
        }, uiThread);

        DMQ_ASSERT_TRUE(slowReply(1));
        DMQ_ASSERT_TRUE(WaitFor([&] { return inCallback.load(); }));
        scope.CancelAll(); // must block until slowReply finishes on uiThread!
        DMQ_ASSERT_TRUE(callbackDone.load());
    }

    // ------------------------------------------------------------------
    // 6. Self-cancellation: calling ReplyScope::CancelAll() from inside a
    //    reply callback must not deadlock.
    // ------------------------------------------------------------------
    {
        ReplyScope scope;
        std::atomic<bool> selfCancelDone{ false };
        auto r = scope.MakeReply([&](int) {
            scope.CancelAll();
            selfCancelDone.store(true);
        }, uiThread);

        DMQ_ASSERT_TRUE(r(5));
        DMQ_ASSERT_TRUE(WaitFor([&] { return selfCancelDone.load(); }));
    }

    // ------------------------------------------------------------------
    // 7. Unscoped MakeReplyToCaller(shared_ptr, &Method) skips expired target,
    //    and empty / cleared ReplyToCaller returns false.
    // ------------------------------------------------------------------
    {
        ReplyToCaller<void(int)> empty;
        DMQ_ASSERT_TRUE(empty.Empty());
        DMQ_ASSERT_TRUE(!empty);
        DMQ_ASSERT_TRUE(!empty(1));

        auto spClient = std::make_shared<UiClient>();
        auto spReply = MakeReplyToCaller(spClient, &UiClient::OnInt, uiThread);
        DMQ_ASSERT_TRUE(spReply(55));
        DMQ_ASSERT_TRUE(WaitFor([&] { return spClient->count.load() == 1; }));
        DMQ_ASSERT_TRUE(spClient->lastVal.load() == 55);

        spClient.reset(); // target destroyed before second reply
        DMQ_ASSERT_TRUE(spReply(66));
        (void)MakeDelegate(+[] {}, uiThread, WAIT_INFINITE).AsyncInvoke();

        spReply.Clear();
        DMQ_ASSERT_TRUE(spReply.Empty());
        DMQ_ASSERT_TRUE(!spReply(77));
    }

    // ------------------------------------------------------------------
    // 8. Two callbacks from the SAME ReplyScope active concurrently on
    //    different threads (uiThread + netThread); uiThread calls
    //    CancelAll() while netThread is still inside its callback. Must wait
    //    for netThread and then return without deadlocking on itself.
    // ------------------------------------------------------------------
    {
        ReplyScope scope;
        std::atomic<bool> uiEntered{ false };
        std::atomic<bool> netEntered{ false };
        std::atomic<bool> netDone{ false };
        std::atomic<bool> uiCancelReturned{ false };
        std::atomic<bool> releaseNet{ false };

        auto rUi = scope.MakeReply([&](int) {
            uiEntered.store(true);
            while (!netEntered.load())
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            // Trigger release of netThread shortly after entering CancelAll()
            scope.CancelAll();
            DMQ_ASSERT_TRUE(netDone.load());
            uiCancelReturned.store(true);
        }, uiThread);

        auto rNet = scope.MakeReply([&](int) {
            netEntered.store(true);
            while (!releaseNet.load())
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            netDone.store(true);
        }, netThread);

        DMQ_ASSERT_TRUE(rUi(1));
        DMQ_ASSERT_TRUE(rNet(2));
        DMQ_ASSERT_TRUE(WaitFor([&] { return uiEntered.load() && netEntered.load(); }));
        // Let uiThread enter WaitIdle() while netThread is still active
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        DMQ_ASSERT_TRUE(!uiCancelReturned.load());
        releaseNet.store(true);
        DMQ_ASSERT_TRUE(WaitFor([&] { return uiCancelReturned.load(); }));
        DMQ_ASSERT_TRUE(netDone.load());
    }

    // ------------------------------------------------------------------
    // 9. Re-entrant nested inline callback on the SAME thread: inner
    //    callback calls CancelAll() while outer callback is also in-flight.
    // ------------------------------------------------------------------
    {
        ReplyScope scope;
        std::atomic<bool> innerDone{ false };
        std::atomic<bool> outerDone{ false };

        ReplyToCaller<void(int)> innerReply = scope.MakeReply([&](int) {
            scope.CancelAll();
            innerDone.store(true);
        }, uiThread);

        auto outerReply = scope.MakeReply([&](int) {
            // Same thread (uiThread) -> runs inline while outer is in-flight!
            DMQ_ASSERT_TRUE(innerReply(2));
            outerDone.store(true);
        }, uiThread);

        DMQ_ASSERT_TRUE(outerReply(1));
        DMQ_ASSERT_TRUE(WaitFor([&] { return innerDone.load() && outerDone.load(); }));
    }

    // ------------------------------------------------------------------
    // 10. CancelAll() / ~ReplyScope() racing cross-thread reply dispatches
    //     followed immediately by callerThread.ExitThread().
    // ------------------------------------------------------------------
    {
        for (int round = 0; round < 5; ++round) {
            Thread tempCaller("RtcTempCaller", 64, FullPolicy::DROP);
            DMQ_ASSERT_TRUE(tempCaller.CreateThread());

            std::atomic<bool> stopHammer{ false };
            std::atomic<bool> hammerDone{ false };
            {
                ReplyScope tempScope;
                auto r = tempScope.MakeReply([](int) {}, tempCaller);

                MakeDelegate([r, &stopHammer, &hammerDone]() {
                    int n = 0;
                    while (!stopHammer.load()) {
                        if (!r(n++))
                            break;
                    }
                    hammerDone.store(true);
                }, workerThread).AsyncInvoke();

                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                // ~ReplyScope() runs here: waits out any in-flight AsyncInvoke()
                // on workerThread so tempCaller.ExitThread() right after is safe.
            }
            tempCaller.ExitThread();
            stopHammer.store(true);
            DMQ_ASSERT_TRUE(WaitFor([&] { return hammerDone.load(); }));
            // Drain workerThread so the lambda's captured state is destroyed
            // before stopHammer/hammerDone leave scope.
            (void)MakeDelegate(+[] {}, workerThread, WAIT_INFINITE).AsyncInvoke();
        }
    }

    // ------------------------------------------------------------------
    // 11. Two foreign (non-IThread) threads on one ReplyScope: a plain
    //     std::thread is inside an inline callback while main() calls
    //     CancelAll() / ~ReplyScope(). Because tracking keys by
    //     ThisThread::CurrentKey(), main() must wait for the std::thread.
    // ------------------------------------------------------------------
    {
        std::atomic<bool> foreignEntered{ false };
        std::atomic<bool> foreignDone{ false };
        std::thread foreignThread;
        {
            ReplyScope foreignScope;
            // Constructed on main() (GetCallerThread() == nullptr) -> runs inline
            // on whichever thread invokes it.
            auto inlineReply = foreignScope.MakeReply([&](int) {
                foreignEntered.store(true);
                std::this_thread::sleep_for(std::chrono::milliseconds(60));
                foreignDone.store(true);
            });
            DMQ_ASSERT_TRUE(inlineReply.GetCallerThread() == nullptr);

            foreignThread = std::thread([inlineReply]() {
                DMQ_ASSERT_TRUE(inlineReply(1));
            });

            DMQ_ASSERT_TRUE(WaitFor([&] { return foreignEntered.load(); }));
            // ~ReplyScope() on main() must NOT mistake foreignThread for main()!
        }
        DMQ_ASSERT_TRUE(foreignDone.load());
        foreignThread.join();
    }

    // ------------------------------------------------------------------
    // 12. Concurrent MakeReply() calls on a freshly constructed ReplyScope
    //     from multiple threads simultaneously must not lose any reply.
    // ------------------------------------------------------------------
    {
        PrimeWorker svc(workerThread);
        std::atomic<int> received{ 0 };
        ReplyScope sharedScope;

        MakeDelegate([&]() {
            svc.IsPrimeAsync(17, sharedScope.MakeReply([&](int, bool) { received.fetch_add(1); }));
            svc.IsPrimeAsync(19, sharedScope.MakeReply([&](int, bool) { received.fetch_add(1); }));
        }, uiThread).AsyncInvoke();

        MakeDelegate([&]() {
            svc.IsPrimeAsync(23, sharedScope.MakeReply([&](int, bool) { received.fetch_add(1); }));
        }, netThread).AsyncInvoke();

        svc.IsPrimeAsync(29, sharedScope.MakeReply([&](int, bool) { received.fetch_add(1); }));

        DMQ_ASSERT_TRUE(WaitFor([&] { return received.load() == 4; }));
    }

    // ------------------------------------------------------------------
    // Issue #35 (G4): a late reply after ~ReplyScope() and the caller
    // thread's destruction (the documented shutdown order) is dropped
    // without touching the destroyed thread.
    // ------------------------------------------------------------------
    {
        std::atomic<int> ran{ 0 };
        auto callerThread = std::make_unique<Thread>("RtcGone");
        DMQ_ASSERT_TRUE(callerThread->CreateThread());
        auto scope = std::make_unique<ReplyScope>();
        auto reply = scope->MakeReply([&](int) { ran.fetch_add(1); }, *callerThread);
        scope.reset();                       // ~ReplyScope() first...
        callerThread->ExitThread();
        callerThread.reset();                // ...then the thread is destroyed
        bool delivered = true;
        MakeDelegate([&]() { delivered = reply(1); }, workerThread, std::chrono::seconds(5))();
        DMQ_ASSERT_TRUE(!delivered);
        DMQ_ASSERT_TRUE(ran.load() == 0);
    }

    // Issue #35 (G5): AsyncRequest with a UnicastDelegate holding an empty
    // delegate is abandoned and counted, not run with a default result
    {
        ReplyScope scope;
        std::atomic<int> replies{ 0 };
        int (*nullWork)(int) = nullptr;
        dmq::UnicastDelegate<int(int)> work = dmq::MakeDelegate(nullWork);
        AsyncRequest(work, workerThread,
                     scope.MakeReply([&](int) { replies.fetch_add(1); }, uiThread), 1);
        DMQ_ASSERT_TRUE(WaitFor([&] { return scope.GetAbandonedCount() == 1; }));
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        DMQ_ASSERT_TRUE(replies.load() == 0);
    }

    netThread.ExitThread();
    uiThread.ExitThread();
    workerThread.ExitThread();

    std::cout << "ReplyToCallerTests PASSED!" << std::endl;
}

#else

void ReplyToCallerTests() {}

#endif // DMQ_HAS_THREADING
