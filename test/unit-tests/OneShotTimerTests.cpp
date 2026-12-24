// dmq::util::OneShotTimer (extras/util/OneShotTimer.h). The test runner's own
// thread calls Timer::ProcessTimers() every 5 ms, so timers fire by themselves.

#include "delegate-mq/DelegateMQ.h"
#include "UnitTestCommon.h"
#include <atomic>
#include <chrono>
#include <iostream>
#include <memory>
#include <thread>

using namespace dmq;
using namespace dmq::os;
using namespace dmq::util;
using namespace std::chrono_literals;

namespace {

Thread& TestThread() { static Thread t("OneShotTimerTests"); return t; }

std::atomic<int> s_fired{0};
std::atomic<bool> s_onTestThread{false};
void OnFired()
{
    s_onTestThread = TestThread().IsCurrentThread();
    s_fired++;
}

bool WaitFired(int n, std::chrono::milliseconds timeout = 2000ms)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (s_fired.load() < n && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(5ms);
    return s_fired.load() >= n;
}

// Holds the test thread busy, so a timer's expiry waits in its queue
std::atomic<bool> s_hold{false};
std::atomic<bool> s_holding{false};
void Hold()
{
    s_holding = true;
    while (s_hold.load())
        std::this_thread::sleep_for(1ms);
    s_holding = false;
}
void BlockThread()
{
    s_hold = true;
    dmq::MakeDelegate(&Hold, TestThread())();
    while (!s_holding.load())
        std::this_thread::sleep_for(1ms);
}
void ReleaseThread()
{
    s_hold = false;
    while (s_holding.load() || TestThread().GetQueueSize() != 0)
        std::this_thread::sleep_for(1ms);
    std::this_thread::sleep_for(20ms);
}

std::atomic<int> s_other{0};
void OnOther() { s_other++; }

// A callback that replaces itself with another from inside the callback
struct Replacer {
    OneShotTimer timer{ &TestThread() };
    void Run() { timer.Start(10ms, dmq::MakeDelegate(&OnOther)); }
};

// A callback that destroys its own timer
struct SelfDestruct {
    std::unique_ptr<OneShotTimer> timer = std::make_unique<OneShotTimer>(&TestThread());
    std::atomic<bool> ran{false};
    void Run() { timer.reset(); ran = true; }
};

// A callback that restarts its own timer a few times
struct Repeater {
    OneShotTimer timer{ &TestThread() };
    std::atomic<int> runs{0};
    void Run()
    {
        if (++runs < 3)
            timer.Start(10ms);      // from inside the callback, same callback
    }
};

// A callback that restarts its own timer, does slow work while the new expiry
// comes due, then destroys the timer (issue #35, C1: the expiry used to wait
// for the callback inside ProcessTimers(), and the destroy then deadlocked)
// Counts ticks of a plain periodic Timer, to see ProcessTimers() isn't blocked
std::atomic<int> s_probeTicks{0};
void OnProbe() { s_probeTicks++; }

struct SlowRestartDestroy {
    std::unique_ptr<OneShotTimer> timer = std::make_unique<OneShotTimer>(&TestThread());
    std::atomic<bool> ran{false};
    std::atomic<int> probeTicks{0};     // probe ticks during the slow work
    void Run()
    {
        timer->Start(5ms);
        const int before = s_probeTicks.load();
        std::this_thread::sleep_for(60ms);
        probeTicks = s_probeTicks.load() - before;
        timer.reset();
        ran = true;
    }
};

} // namespace

// Test 15: a plain Timer whose callback restarts a OneShotTimer
static OneShotTimer* s_restartTarget = nullptr;
static std::atomic<bool> s_restarted{false};
static void RestartOneShot()
{
    s_restartTarget->Start(10s);
    s_restarted = true;
}

void OneShotTimerTests()
{
    if (!TestThread().CreateThread())
        DMQ_ASSERT_TRUE(false);

    // 1. Fires once, on the thread given, then is no longer running
    {
        s_fired = 0;
        OneShotTimer t(&TestThread());
        DMQ_ASSERT_TRUE(!t.IsRunning());
        t.Start(30ms, dmq::MakeDelegate(&OnFired));
        DMQ_ASSERT_TRUE(t.IsRunning());
        DMQ_ASSERT_TRUE(WaitFired(1));
        DMQ_ASSERT_TRUE(s_onTestThread.load());
        std::this_thread::sleep_for(100ms);
        DMQ_ASSERT_TRUE(s_fired.load() == 1);       // once, not periodic
        DMQ_ASSERT_TRUE(!t.IsRunning());
    }

    // 2. Start() again before it fires restarts the countdown (debounce)
    {
        s_fired = 0;
        OneShotTimer t(&TestThread());
        t.Start(300ms, dmq::MakeDelegate(&OnFired));
        std::this_thread::sleep_for(100ms);
        t.Start(300ms);                             // same callback, countdown restarts
        std::this_thread::sleep_for(100ms);         // 200 ms in: 200 ms of margin each way
        DMQ_ASSERT_TRUE(s_fired.load() == 0);
        DMQ_ASSERT_TRUE(WaitFired(1));
        std::this_thread::sleep_for(100ms);
        DMQ_ASSERT_TRUE(s_fired.load() == 1);
    }

    // 3. Stop() before it fires: never runs
    {
        s_fired = 0;
        OneShotTimer t(&TestThread());
        t.Start(50ms, dmq::MakeDelegate(&OnFired));
        t.Stop();
        DMQ_ASSERT_TRUE(!t.IsRunning());
        std::this_thread::sleep_for(150ms);
        DMQ_ASSERT_TRUE(s_fired.load() == 0);
    }

    // 4. Stop() after the expiry is already queued to the busy thread: it
    //    still doesn't run (a plain Timer's queued callback would)
    {
        s_fired = 0;
        OneShotTimer t(&TestThread());
        BlockThread();
        t.Start(10ms, dmq::MakeDelegate(&OnFired));
        std::this_thread::sleep_for(80ms);          // expired: its call waits in the queue
        DMQ_ASSERT_TRUE(TestThread().GetQueueSize() >= 1);
        t.Stop();
        ReleaseThread();
        DMQ_ASSERT_TRUE(s_fired.load() == 0);
    }

    // 5. Restart while the old expiry is queued: the old one is ignored, the
    //    new one runs once, later
    {
        s_fired = 0;
        OneShotTimer t(&TestThread());
        BlockThread();
        t.Start(10ms, dmq::MakeDelegate(&OnFired));
        std::this_thread::sleep_for(80ms);
        t.Start(200ms);
        ReleaseThread();
        DMQ_ASSERT_TRUE(s_fired.load() == 0);       // the stale expiry did nothing
        DMQ_ASSERT_TRUE(WaitFired(1));
        std::this_thread::sleep_for(100ms);
        DMQ_ASSERT_TRUE(s_fired.load() == 1);
    }

    // 6. Destroyed while its expiry is queued: the callback doesn't run, and
    //    nothing touches the destroyed timer
    {
        s_fired = 0;
        auto t = std::make_unique<OneShotTimer>(&TestThread());
        BlockThread();
        t->Start(10ms, dmq::MakeDelegate(&OnFired));
        std::this_thread::sleep_for(80ms);
        t.reset();
        ReleaseThread();
        DMQ_ASSERT_TRUE(s_fired.load() == 0);
    }

    // 7. The callback may restart its own timer
    {
        Repeater r;
        r.timer.Start(10ms, dmq::MakeDelegate(&r, &Repeater::Run));
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (r.runs.load() < 3 && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(5ms);
        std::this_thread::sleep_for(100ms);
        DMQ_ASSERT_TRUE(r.runs.load() == 3);
        DMQ_ASSERT_TRUE(!r.timer.IsRunning());
    }

    // 8. A shorter restart while an earlier expiry is still queued: the queued
    //    one belongs to an older Start() and is ignored even though the new
    //    deadline has passed by the time it's handled
    {
        s_fired = 0;
        OneShotTimer t(&TestThread());
        BlockThread();
        t.Start(10ms, dmq::MakeDelegate(&OnFired));
        std::this_thread::sleep_for(80ms);          // expiry 1 queued
        t.Stop();
        t.Start(5ms);
        std::this_thread::sleep_for(80ms);          // expiry 2 queued, deadline passed
        ReleaseThread();
        DMQ_ASSERT_TRUE(s_fired.load() == 1);       // once: expiry 2 only
        DMQ_ASSERT_TRUE(!t.IsRunning());
    }

    // 9. Start(timeout, other) from inside the callback replaces it
    {
        s_other = 0;
        Replacer r;
        s_fired = 0;
        r.timer.Start(10ms, dmq::MakeDelegate(&r, &Replacer::Run));
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (s_other.load() < 1 && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(5ms);
        std::this_thread::sleep_for(100ms);
        DMQ_ASSERT_TRUE(s_other.load() == 1);
        DMQ_ASSERT_TRUE(!r.timer.IsRunning());
    }

    // 10. SetThread() after construction, as an owner that gets its thread later
    {
        s_fired = 0;
        OneShotTimer t;
        t.SetThread(&TestThread());
        t.Start(20ms, dmq::MakeDelegate(&OnFired));
        DMQ_ASSERT_TRUE(WaitFired(1));
        DMQ_ASSERT_TRUE(s_onTestThread.load());
    }

    // 11. The callback destroys its own timer
    {
        SelfDestruct d;
        d.timer->Start(10ms, dmq::MakeDelegate(&d, &SelfDestruct::Run));
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (!d.ran.load() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(5ms);
        DMQ_ASSERT_TRUE(d.ran.load());
        DMQ_ASSERT_TRUE(d.timer == nullptr);
    }

    // 12. No thread: runs on the thread that calls Timer::ProcessTimers()
    {
        s_fired = 0;
        OneShotTimer t;
        t.Start(20ms, dmq::MakeDelegate(&OnFired));
        DMQ_ASSERT_TRUE(WaitFired(1));
        DMQ_ASSERT_TRUE(!s_onTestThread.load());
    }

    // 13. A slow callback that restarts its own timer doesn't hold up
    //     ProcessTimers(), and may then destroy the timer (C1)
    {
        Timer probe;
        s_probeTicks = 0;
        auto probeConn = probe.OnExpired.Connect(dmq::MakeDelegate(&OnProbe));
        probe.Start(5ms);

        SlowRestartDestroy d;
        d.timer->Start(10ms, dmq::MakeDelegate(&d, &SlowRestartDestroy::Run));
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while (!d.ran.load() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(5ms);
        DMQ_ASSERT_TRUE(d.ran.load());
        DMQ_ASSERT_TRUE(d.timer == nullptr);
        // The probe kept ticking (every 5 ms) during the 60 ms of slow work
        DMQ_ASSERT_TRUE(d.probeTicks.load() >= 3);
        probe.Stop();
    }

    // 14. The callback's thread rejects the expiry (not running): the thread
    //     reports it and the timer stops instead of staying armed (C9)
    {
        s_fired = 0;
        Thread stopped("OneShotStopped");             // never created
        OneShotTimer t(&stopped);
        t.Start(10ms, dmq::MakeDelegate(&OnFired));
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (t.IsRunning() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(5ms);
        DMQ_ASSERT_TRUE(!t.IsRunning());
        DMQ_ASSERT_TRUE(s_fired.load() == 0);
    }

    // 15. A tick collected just before a restart (another timer's callback in
    //     the same ProcessTimers() pass calls Start()) belongs to the old
    //     Start(): its rejected dispatch must not disarm the new one. Both
    //     orders of the two timers in the list are tried.
    {
        Thread stopped("OneShotStale");                // never created: rejects
        for (int i = 0; i < 40; ++i) {
            auto t = std::make_unique<OneShotTimer>(&stopped);
            auto restarter = std::make_unique<Timer>();
            s_restartTarget = t.get();
            s_restarted = false;
            auto conn = restarter->OnExpired.Connect(dmq::MakeDelegate(&RestartOneShot));
            // A timer joins the list at its first Start(): alternate the order
            if (i % 2 == 0) {
                t->Start(2ms, dmq::MakeDelegate(&OnFired));
                restarter->Start(2ms, true);
            } else {
                // Joins the list first, but can't fire before t is armed;
                // the second Start() keeps its list position
                restarter->Start(10s, true);
                t->Start(2ms, dmq::MakeDelegate(&OnFired));
                restarter->Start(2ms, true);
            }
            const auto deadline = std::chrono::steady_clock::now() + 2s;
            while (!s_restarted.load() && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(1ms);
            DMQ_ASSERT_TRUE(s_restarted.load());
            std::this_thread::sleep_for(15ms);          // the rest of that pass
            DMQ_ASSERT_TRUE(t->IsRunning());            // restarted for 10 s
            t->Stop();
        }
    }

    TestThread().ExitThread();
    std::cout << "OneShotTimerTests PASSED!" << std::endl;
}
