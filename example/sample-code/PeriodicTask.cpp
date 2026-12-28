/// @file
/// @brief A periodic control loop on its own thread that keeps its rate:
/// dmq::ThisThread::sleep_until() on absolute deadlines.
///
/// - **sleep_until(next), next += period:** each deadline is set from the
///   last deadline, not from when the work finished, so the work time and a
///   late wake are absorbed. 20 periods of 5 ms take about 100 ms. On the
///   RTOS ports it is the kernel's absolute wake (FreeRTOS xTaskDelayUntil,
///   CMSIS-RTOS2 osDelayUntil, ...).
/// - **sleep_for(period) after the work:** each pass takes period + work, so
///   the loop drifts by the work time every pass: 20 x (5 + 2) = 140 ms or
///   more, and a 200 Hz loop runs at about 140 Hz.
/// - Deadlines are dmq::TimePoint (dmq::Clock), the only time point
///   sleep_until() takes. Spans are measured with dmq::HighResClock, which
///   resolves well under 1 ms on every port.
/// - The loop runs as one call dispatched to a dmq::os::Thread, given a
///   higher priority band with SetPriority(). A bounded loop returns, so
///   ExitThread() isn't blocked; a loop that runs for the life of the system
///   checks a stop flag that shutdown clears.

#include "PeriodicTask.h"
#include "delegate-mq/DelegateMQ.h"
#include <chrono>
#include <iostream>

using namespace dmq;
using namespace dmq::os;
using namespace std;
using namespace std::chrono;

namespace Example
{
#if defined(DMQ_HAS_THREADING)
    class ControlTask
    {
    public:
        static constexpr int ITERATIONS = 20;
        static constexpr milliseconds PERIOD{ 5 };      // a 200 Hz loop
        static constexpr milliseconds WORK{ 2 };        // its work, each pass

        ControlTask() : m_thread("Control") {}
        ~ControlTask() { Stop(); }

        void Start()
        {
            m_thread.CreateThread();
            // Above the other threads, so the loop's wakes are on time. The
            // OS may refuse (Linux: raising needs CAP_SYS_NICE); the loop
            // still runs, at the default priority
            m_priorityRaised = m_thread.SetPriority(ThreadPriority::ABOVE_NORMAL);
        }

        /// Runs both loops on m_thread
        void Run() { MakeDelegate(this, &ControlTask::RunLoops, m_thread)(); }

        /// Run what is queued (the loops), then end the thread
        void Stop() { m_thread.ExitThread(); }

        // Read after Stop()
        bool PriorityRaised() const { return m_priorityRaised; }
        int UntilIterations() const { return m_untilIterations; }
        int ForIterations() const { return m_forIterations; }
        int EarlyWakes() const { return m_earlyWakes; }
        int LateWakes() const { return m_lateWakes; }
        HighResClock::duration UntilTotal() const { return m_untilTotal; }
        HighResClock::duration ForTotal() const { return m_forTotal; }

    private:
        void RunLoops()
        {
            RunSleepUntil();
            RunSleepFor();
        }

        /// Drift-free: wait for an absolute deadline, then move it one period
        void RunSleepUntil()
        {
            const auto start = HighResClock::now();
            TimePoint next = Clock::now();
            for (int i = 0; i < ITERATIONS; i++) {
                DoWork();
                next += PERIOD;
                ThisThread::sleep_until(next);  // returns at once if already past
                const TimePoint woke = Clock::now();
                if (woke < next)
                    m_earlyWakes++;             // never: sleep_until() doesn't wake early
                else if (woke - next > PERIOD)
                    m_lateWakes++;              // preempted (or a coarse OS timer): the next
                                                // passes catch up, so the rate holds on average
                m_untilIterations++;
            }
            m_untilTotal = HighResClock::now() - start;
        }

        /// Drifts: every pass takes the period plus the work
        void RunSleepFor()
        {
            const auto start = HighResClock::now();
            for (int i = 0; i < ITERATIONS; i++) {
                DoWork();
                ThisThread::sleep_for(PERIOD);
                m_forIterations++;
            }
            m_forTotal = HighResClock::now() - start;
        }

        /// The control law: read the sensors, compute, drive the outputs.
        /// Here, WORK of CPU time.
        static void DoWork()
        {
            const auto until = HighResClock::now() + WORK;
            while (HighResClock::now() < until) {
                // spin
            }
        }

        Thread m_thread;
        bool m_priorityRaised = false;
        int m_untilIterations = 0;      // the rest: m_thread only, read after Stop()
        int m_forIterations = 0;
        int m_earlyWakes = 0;
        int m_lateWakes = 0;
        HighResClock::duration m_untilTotal{};
        HighResClock::duration m_forTotal{};
    };

    static long long Ms(HighResClock::duration d)
    {
        return static_cast<long long>(duration_cast<milliseconds>(d).count());
    }

    bool PeriodicTaskExample()
    {
        ControlTask task;
        task.Start();
        task.Run();
        task.Stop();

        constexpr int N = ControlTask::ITERATIONS;
        const long long period = ControlTask::PERIOD.count();
        const long long work = ControlTask::WORK.count();

        cout << "[PeriodicTask] " << N << " x " << period << " ms periods, " << work << " ms work each, priority "
             << (task.PriorityRaised() ? "ABOVE_NORMAL" : "unchanged (refused by the OS)") << endl;
        cout << "[PeriodicTask] sleep_until(next): " << Ms(task.UntilTotal()) << " ms (ideal "
             << N * period << " ms), " << task.LateWakes() << " late wakes" << endl;
        cout << "[PeriodicTask] sleep_for(period): " << Ms(task.ForTotal()) << " ms (at least "
             << N * (period + work) << " ms: drifts " << work << " ms a pass)" << endl;

        // Only what a loaded machine can't break: every pass ran, sleep_until()
        // never woke early, and sleep_for() + work took at least its sum (10%
        // slack for a tick-rounded clock). Totals are printed, not checked:
        // on a busy CI runner (or under a sanitizer) either loop can run late.
        const bool ok = task.UntilIterations() == N && task.ForIterations() == N &&
                        task.EarlyWakes() == 0 &&
                        Ms(task.ForTotal()) >= N * (period + work) * 9 / 10;
        if (!ok)
            cout << "[PeriodicTask] ERROR: a loop missed iterations or woke early" << endl;
        return ok;
    }
#else
    bool PeriodicTaskExample()
    {
        // Needs a thread port (not bare metal)
        return true;
    }
#endif
}
