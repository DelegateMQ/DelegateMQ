// dmq::util::TickSupervisor (extras/util/TickSupervisor.h): NetworkNode and
// LinkNode use it to report TIMER/NOT_DRIVEN when their timer tick stops
// arriving (nothing calls Timer::ProcessTimers()). The test runner drives
// timers itself, so a real node never stalls here: these tests drive the
// supervisor directly, with a short limit.

#include "delegate-mq/DelegateMQ.h"
#include "delegate-mq/extras/util/TickSupervisor.h"
#include "UnitTestCommon.h"
#include <atomic>
#include <chrono>
#include <cstring>
#include <iostream>
#include <thread>

using namespace dmq;
using namespace dmq::util;
using namespace std::chrono_literals;

namespace {

std::atomic<int> s_reports{0};
std::atomic<int> s_aux{0};
std::atomic<bool> s_nameOk{false};

void OnError(const ErrorEvent& e)
{
    if (e.source != ErrorSource::TIMER || e.code != static_cast<int>(TimerError::NOT_DRIVEN))
        return;
    s_aux = e.aux;
    s_nameOk = (e.name != nullptr && std::strcmp(e.name, "TestNode") == 0);
    s_reports++;
}

void NoOp() {}

void Reset()
{
    s_reports = 0;
    s_aux = 0;
    s_nameOk = false;
}

bool WaitReports(int n, std::chrono::milliseconds timeout = 2000ms)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (s_reports.load() < n && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(5ms);
    return s_reports.load() >= n;
}

} // namespace

void TickSupervisorTests()
{
    const ErrorHandler saved = GetErrorHandler();
    SetErrorHandler(&OnError);

    // 1. Quiet before the limit, one report after it, none repeated
    {
        Reset();
        TickSupervisor s;
        s.Arm(std::chrono::milliseconds(50), "TestNode");
        DMQ_ASSERT_TRUE(s.Enabled());
        s.Check();
        DMQ_ASSERT_TRUE(s_reports.load() == 0);
        std::this_thread::sleep_for(60ms);
        s.Check();
        DMQ_ASSERT_TRUE(s_reports.load() == 1);
        DMQ_ASSERT_TRUE(s_aux.load() >= 50);
        DMQ_ASSERT_TRUE(s_nameOk.load());
        s.Check();
        DMQ_ASSERT_TRUE(s_reports.load() == 1);
    }

    // 2. Ticks keep it quiet; after a report, a tick rearms it
    {
        Reset();
        TickSupervisor s;
        s.Arm(std::chrono::milliseconds(50), "TestNode");
        for (int i = 0; i < 6; ++i) {
            std::this_thread::sleep_for(20ms);
            s.Tick();
            s.Check();
        }
        DMQ_ASSERT_TRUE(s_reports.load() == 0);
        std::this_thread::sleep_for(60ms);
        s.Check();
        DMQ_ASSERT_TRUE(s_reports.load() == 1);
        s.Tick();   // ticks resumed
        s.Check();
        DMQ_ASSERT_TRUE(s_reports.load() == 1);
        std::this_thread::sleep_for(60ms);
        s.Check();
        DMQ_ASSERT_TRUE(s_reports.load() == 2);
    }

    // 3. A zero limit turns it off
    {
        Reset();
        TickSupervisor s;
        s.Arm(dmq::Duration::zero(), "TestNode");
        DMQ_ASSERT_TRUE(!s.Enabled());
        std::this_thread::sleep_for(20ms);
        s.Check();
        DMQ_ASSERT_TRUE(s_reports.load() == 0);
    }

    // 4. The limit: DMQ_TIMER_STALL_TIMEOUT, and at least 4 tick periods
    {
        const dmq::Duration fast = TickSupervisor::LimitFor(std::chrono::milliseconds(10));
        const dmq::Duration slow = TickSupervisor::LimitFor(dmq::TIMER_STALL_TIMEOUT);
        if (dmq::TIMER_STALL_TIMEOUT > dmq::Duration::zero()) {
            DMQ_ASSERT_TRUE(fast == dmq::Duration(dmq::TIMER_STALL_TIMEOUT));
            DMQ_ASSERT_TRUE(slow == dmq::Duration(dmq::TIMER_STALL_TIMEOUT * 4));
        } else {
            DMQ_ASSERT_TRUE(fast == dmq::Duration::zero());
        }
    }

    // 4b. The check interval is half the limit, never zero: a one-tick limit
    // (DMQ_TIMER_STALL_TIMEOUT=1 on a millisecond port) would halve to zero,
    // which SetIdleHandler() faults on
    {
        DMQ_ASSERT_TRUE(TickSupervisor::CheckInterval(dmq::Duration(10)) == dmq::Duration(5));
        DMQ_ASSERT_TRUE(TickSupervisor::CheckInterval(dmq::Duration(1)) == dmq::Duration(1));
    }

    // 5. As the nodes use it: a thread's idle handler runs Check() with no
    // timer involved, so a tick that never comes is still reported
    {
        Reset();
        TickSupervisor s;
        dmq::os::Thread t("TickSupervisorTest");
        const dmq::Duration limit = std::chrono::milliseconds(60);
        s.Arm(limit, "TestNode");
        t.SetIdleHandler(dmq::MakeDelegate(&s, &TickSupervisor::Check), TickSupervisor::CheckInterval(limit));
        t.CreateThread();
        DMQ_ASSERT_TRUE(WaitReports(1));
        std::this_thread::sleep_for(100ms);
        DMQ_ASSERT_TRUE(s_reports.load() == 1);   // once per stall
        t.ExitThread();
    }

    // 6. Regression: a thread kept busy (a node publishing faster than the idle
    // interval) restarted the idle countdown on every message, so Check() never
    // ran and the stall went unreported. The idle handler now runs between
    // messages once starved for 2 intervals.
    {
        Reset();
        TickSupervisor s;
        dmq::os::Thread t("TickSupervisorBusy");
        const dmq::Duration limit = std::chrono::milliseconds(200);
        s.Arm(limit, "TestNode");
        t.SetIdleHandler(dmq::MakeDelegate(&s, &TickSupervisor::Check), TickSupervisor::CheckInterval(limit));
        t.CreateThread();
        std::atomic<bool> run{ true };
        std::thread producer([&]() {
            // A message every few ms (~16 ms on Windows): never 100 ms of quiet
            while (run.load()) {
                dmq::MakeDelegate(&NoOp, t)();
                std::this_thread::sleep_for(2ms);
            }
        });
        const bool reported = WaitReports(1);
        run = false;
        producer.join();
        t.ExitThread();
        DMQ_ASSERT_TRUE(reported);
    }

    SetErrorHandler(saved);
    std::cout << "TickSupervisorTests PASSED!" << std::endl;
}
