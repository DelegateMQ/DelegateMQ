#ifndef DMQ_THREAD_HOOKS_H
#define DMQ_THREAD_HOOKS_H

/// @file ThreadHooks.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2025.
///
/// @brief Start, exit and idle handler support shared by the dmq::os::Thread ports.
///
/// @details Each port exposes SetStartHandler()/SetExitHandler()/SetIdleHandler()
/// and calls these helpers from its worker loop, so the handler semantics stay the
/// same on every port:
/// * The start handler runs on the worker thread before any message, and
///   CreateThread() returns only after it completes.
/// * The exit handler runs on the worker thread after the last message, on every
///   loop return path (ThreadExitGuard).
/// * The idle handler runs on the worker thread once its queue has been empty for
///   the idle interval, then every interval while it stays empty; any processed
///   message restarts the countdown (ThreadIdleTimer). A queue that never empties
///   doesn't starve it: after IDLE_STARVED_INTERVALS intervals without a run, it
///   runs between two messages.
///
/// Both helpers take a copy of the handler when the loop starts, so they can run
/// after the owning Thread object has been destroyed (a thread that exits itself).

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/delegate/UnicastDelegate.h"
#include <atomic>
#include <cstdint>

namespace dmq::os {

#if defined(DMQ_DATABUS_TOOLS)
namespace detail {
/// Set by ThreadMonitor::Register() to its deregistration, so a Thread that is
/// destroyed while registered is never polled again. Constant-initialized (no
/// guarded static, no ThreadMonitor unless something registers). load/store only.
inline std::atomic<void (*)(const void*)> g_threadDestroyedHook{nullptr};
} // namespace detail
#endif

/// @brief Called first thing by every port's ~Thread(), before anything it
/// tears down: ThreadMonitor forgets the thread (it no longer calls its
/// SnapshotStats()). No-op without DMQ_DATABUS_TOOLS or ThreadMonitor in use.
inline void NotifyThreadDestroyed(const void* thread)
{
#if defined(DMQ_DATABUS_TOOLS)
    if (auto hook = detail::g_threadDestroyedHook.load())
        hook(thread);
#else
    (void)thread;
#endif
}

/// @brief Runs a thread's exit handler when the worker loop's stack frame unwinds.
/// Declare it at the top of the loop function, before any return.
/// @details With a progress counter it advances that counter just before the
/// handler runs, so the handler gets a full DMQ_HANG_TIMEOUT_MS of its own in
/// ExitThread()'s bounded waits (HangGuard.h). Not when mayBeFreed is given
/// and set: there the Thread object may already be freed (a port that
/// allows deleting the Thread from its own callback passes it).
class ThreadExitGuard
{
public:
    /// @param[in] handler - the exit handler, copied
    /// @param[in] progress - the Thread's message counter (single writer: this
    ///   thread), or null
    /// @param[in] mayBeFreed - a flag on the loop's stack, set when the Thread may
    ///   have been freed (it detached from its owner); null when it can't be.
    ///   Not a flag also set by a self-exit that another ExitThread() still
    ///   waits for (desktop ports: a handler run by an ExitPolicy::DRAIN exit)
    explicit ThreadExitGuard(const dmq::UnicastDelegate<void()>& handler,
                             std::atomic<uint32_t>* progress = nullptr,
                             const bool* mayBeFreed = nullptr)
        : m_handler(handler), m_progress(progress), m_mayBeFreed(mayBeFreed) {}
    ~ThreadExitGuard() { Fire(); }

    /// @brief Run the exit handler now rather than at scope exit, e.g. before the
    /// loop signals ExitThread() that it has finished. Runs it at most once.
    void Fire()
    {
        // Marked first: a handler that throws must not run again from the
        // destructor as the stack unwinds
        if (m_fired)
            return;
        m_fired = true;
        // A plain store, no read-modify-write (Cortex-M0); this thread is the
        // counter's only writer
        if (m_progress != nullptr && !(m_mayBeFreed != nullptr && *m_mayBeFreed))
            m_progress->store(m_progress->load() + 1u);
        if (m_handler)
            m_handler();
    }

private:
    ThreadExitGuard(const ThreadExitGuard&) = delete;
    ThreadExitGuard& operator=(const ThreadExitGuard&) = delete;

    dmq::UnicastDelegate<void()> m_handler;
    std::atomic<uint32_t>* m_progress;
    const bool* m_mayBeFreed;
    bool m_fired = false;
};

/// @brief Tracks when a worker loop's idle handler is next due.
/// @details Usage per loop iteration: bound the queue wait with WaitTime(); if the
/// wait ends with the queue empty and IsDue(), call Run(); after processing a
/// message, call Restart(), then RunIfStarved() unless exit was requested (and
/// handle a self-exit from it as after Run()). All methods are no-ops when no
/// handler is set.
class ThreadIdleTimer
{
public:
    /// A handler that hasn't run for this many intervals, because the queue never
    /// emptied, runs between two messages (RunIfStarved()).
    static constexpr int IDLE_STARVED_INTERVALS = 2;

    ThreadIdleTimer(const dmq::UnicastDelegate<void()>& handler, dmq::Duration interval)
        : m_handler(handler), m_interval(interval), m_due(dmq::Clock::now() + interval),
          m_lastRun(dmq::Clock::now()) {}

    /// @brief Start the countdown from now: call once the loop is ready to take
    /// messages, after its start handler and start gate. The time spent there
    /// isn't quiet time, so the handler isn't due (or starved) at once.
    void Reset()
    {
        m_lastRun = dmq::Clock::now();
        m_due = m_lastRun + m_interval;
    }

    /// @return true if an idle handler is set.
    bool Enabled() const { return static_cast<bool>(m_handler); }

    /// @brief Bound a queue wait so the loop wakes when the idle handler is due.
    /// @param[in] wait - the loop's own wait bound (e.g. the watchdog heartbeat),
    ///   or a negative duration to mean "wait forever".
    /// @return the shorter of `wait` and the time until the idle handler is due
    ///   (never negative when the idle handler is enabled); `wait` unchanged otherwise.
    dmq::Duration WaitTime(dmq::Duration wait) const
    {
        if (!Enabled())
            return wait;
        dmq::Duration untilIdle = m_due - dmq::Clock::now();
        if (untilIdle < dmq::Duration::zero())
            untilIdle = dmq::Duration::zero();
        if (wait < dmq::Duration::zero() || untilIdle < wait)
            return untilIdle;
        return wait;
    }

    /// @brief WaitTime() in microseconds, the time until due rounded up: for a
    /// queue wait bounded by ThreadWatchdog::HeartbeatWait(), which can be shorter
    /// than dmq::Duration's unit (milliseconds on some ports).
    /// @param[in] wait - the loop's own bound, or a negative duration for none.
    /// @return the shorter of `wait` and the time until the idle handler is due
    ///   (never negative when it is enabled); `wait` unchanged otherwise.
    std::chrono::microseconds WaitTimeUs(std::chrono::microseconds wait) const
    {
        if (!Enabled())
            return wait;
        auto untilIdle = std::chrono::ceil<std::chrono::microseconds>(m_due - dmq::Clock::now());
        if (untilIdle < std::chrono::microseconds::zero())
            untilIdle = std::chrono::microseconds::zero();
        if (wait < std::chrono::microseconds::zero() || untilIdle < wait)
            return untilIdle;
        return wait;
    }

    /// @return true if the idle handler is set and its interval has elapsed.
    bool IsDue() const { return Enabled() && dmq::Clock::now() >= m_due; }

    /// @brief Restart the countdown. Call after processing each message.
    void Restart()
    {
        if (Enabled())
            m_due = dmq::Clock::now() + m_interval;
    }

    /// @brief Invoke the idle handler and restart the countdown.
    void Run()
    {
        m_handler();
        m_lastRun = dmq::Clock::now();
        m_due = m_lastRun + m_interval;
    }

    /// @brief Call after Restart(): run the idle handler if a queue that never
    /// emptied has kept it from running for IDLE_STARVED_INTERVALS intervals.
    /// Without this, a thread busy with steady traffic would never run it.
    /// @return true if the handler ran (the caller checks for a self-exit).
    bool RunIfStarved()
    {
        if (!Enabled() || dmq::Clock::now() - m_lastRun < m_interval * IDLE_STARVED_INTERVALS)
            return false;
        Run();
        return true;
    }

private:
    const dmq::UnicastDelegate<void()> m_handler;
    const dmq::Duration m_interval;
    dmq::TimePoint m_due;
    dmq::TimePoint m_lastRun;   // last handler run, or the loop's start
};

} // namespace dmq::os

#endif
