#ifndef DMQ_THREAD_WATCHDOG_H
#define DMQ_THREAD_WATCHDOG_H

/// @file ThreadWatchdog.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief A thread's watchdog state, shared by the dmq::os::Thread ports, so the
/// watchdog behaves the same on every port.
///
/// @details `CreateThread(watchdogTimeout)` arms it; the worker loop stamps a
/// heartbeat, and `Thread::WatchdogCheckAll()` reports a thread whose heartbeat is
/// older than its timeout. The rules, on every port:
/// * A timeout of `std::nullopt` or zero means no watchdog. A negative timeout, one
///   above WATCHDOG_MAX_TIMEOUT_MS, or one shorter than
///   `DMQ_WATCHDOG_HEARTBEAT_DIVISOR + 2` kernel ticks faults in `CreateThread()`
///   (too short to tell a busy thread from a hung one).
/// * Watching starts when the loop is ready for messages: after the start handler
///   and the start gate. A slow start handler is not reported.
/// * Each message, idle handler run and the exit handler gets the full timeout:
///   the loop stamps the heartbeat before each, and after every queue wait.
/// * While the queue is empty the loop waits at most timeout / divisor, so an idle
///   thread stamps the heartbeat that often.
/// * Times are 32-bit millisecond counts with wrap-safe differences: no 64-bit
///   atomics, no atomic read-modify-write (Cortex-M0).
///
/// Port calls, all but Beat() and LoopStarted() under the port's watchdog list
/// lock: Arm() in CreateThread() before the thread runs, Disarm() in ExitThread()
/// and when a create fails, Expired() in WatchdogCheckAll(). On the thread:
/// LoopStarted() before its loop, Beat() before each handler and after each queue
/// wait, HeartbeatWait() to bound the queue wait.

#include "delegate-mq/delegate/DelegateOpt.h"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <optional>

namespace dmq::os {

/// @brief The longest watchdog timeout, in milliseconds (about 12.4 days): a
/// quarter of the 32-bit millisecond range, so a late check never sees the
/// difference wrap.
inline constexpr uint32_t WATCHDOG_MAX_TIMEOUT_MS = 0x3FFFFFFFu;

namespace detail {

/// @brief Now, as a 32-bit millisecond count that wraps (differences only).
inline uint32_t WatchdogNowMs() noexcept
{
    return static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        dmq::Clock::now().time_since_epoch()).count());
}

/// @brief Check and convert CreateThread()'s watchdog timeout.
/// @param[in] timeout - the timeout; std::nullopt or zero for none.
/// @param[in] tick - the kernel tick (desktop ports: DMQ_WATCHDOG_DESKTOP_TICK_MS).
/// @return the timeout in milliseconds, rounded up; 0 for none. Faults on a
///   negative timeout, one above WATCHDOG_MAX_TIMEOUT_MS, or one shorter than
///   DMQ_WATCHDOG_HEARTBEAT_DIVISOR + 2 ticks.
inline uint32_t WatchdogTimeoutMs(const std::optional<dmq::Duration>& timeout,
                                  std::chrono::microseconds tick)
{
    if (!timeout.has_value() || timeout.value() == dmq::Duration::zero())
        return 0;
    // Range first, in dmq::Duration: converting a huge millisecond Duration (the
    // RTOS clocks) to microseconds would overflow, and could wrap into range.
    // Negative: a mistake, not "off" (that's std::nullopt or zero).
    DMQ_ASSERT_TRUE(timeout.value() > dmq::Duration::zero());
    DMQ_ASSERT_TRUE(timeout.value() <= std::chrono::milliseconds(WATCHDOG_MAX_TIMEOUT_MS));
    const auto us = std::chrono::ceil<std::chrono::microseconds>(timeout.value());
    // A heartbeat wait can't be shorter than a tick, and a thread may wait a tick
    // more to run: below this a busy thread looks hung
    DMQ_ASSERT_TRUE(us >= tick * (dmq::WATCHDOG_HEARTBEAT_DIVISOR + 2));
    return static_cast<uint32_t>(std::chrono::ceil<std::chrono::milliseconds>(us).count());
}

/// @brief One thread's watchdog: its timeout and heartbeat.
class ThreadWatchdog
{
public:
    /// @brief CreateThread(), under the watchdog list lock, before the thread runs:
    /// set the timeout (WatchdogTimeoutMs()). Not watched until LoopStarted().
    void Arm(uint32_t timeoutMs) noexcept
    {
        m_watched.store(false);
        m_lastAliveMs.store(WatchdogNowMs());
        m_timeoutMs.store(timeoutMs);
    }

    /// @brief ExitThread() once the thread has finished (or on its self-exit), or a
    /// failed create, under the watchdog list lock: stop watching it.
    void Disarm() noexcept
    {
        m_timeoutMs.store(0);
        m_watched.store(false);
    }

    /// @brief On the thread, after its start handler and start gate, before its
    /// loop: watched from now on.
    void LoopStarted() noexcept
    {
        if (m_timeoutMs.load() == 0)
            return;
        // The heartbeat before the flag: a check that sees the flag sees this stamp
        m_lastAliveMs.store(WatchdogNowMs());
        m_watched.store(true);
    }

    /// @brief On the thread: alive now. Before each handler, after each queue wait,
    /// and from Thread::ThreadCheck(). A thread without a watchdog reads no clock.
    void Beat() noexcept
    {
        if (m_timeoutMs.load() != 0)
            m_lastAliveMs.store(WatchdogNowMs());
    }

    /// @return true if a watchdog timeout is set.
    bool IsArmed() const noexcept { return m_timeoutMs.load() != 0; }

    /// @brief The longest queue wait for the loop: timeout / divisor, rounded up,
    /// at least 1 us. Pass it through ThreadIdleTimer::WaitTimeUs(), then the
    /// port's round-up tick conversion.
    /// @return the wait, or a negative duration for "no bound" (no watchdog).
    std::chrono::microseconds HeartbeatWait() const noexcept
    {
        const int64_t timeoutMs = static_cast<int64_t>(m_timeoutMs.load());
        if (timeoutMs == 0)
            return std::chrono::microseconds(-1);
        const int64_t divisor = static_cast<int64_t>(dmq::WATCHDOG_HEARTBEAT_DIVISOR);
        return std::chrono::microseconds((timeoutMs * 1000 + divisor - 1) / divisor);
    }

    /// @brief WatchdogCheckAll(), under the watchdog list lock: has the thread been
    /// silent for longer than its timeout?
    /// @param[out] stalledFor - the time since the last heartbeat, if expired.
    /// @return true if the thread is watched and its heartbeat is too old.
    bool Expired(dmq::Duration& stalledFor) const noexcept
    {
        // The timeout first (Arm() and Disarm() can't change it during a check:
        // both run under the lock), then the flag, then the heartbeat, then the
        // clock. LoopStarted() stamps before setting the flag, and a heartbeat
        // stored after it's loaded is newer: never a stale one against a new timeout.
        const uint32_t timeoutMs = m_timeoutMs.load();
        if (timeoutMs == 0 || !m_watched.load())
            return false;
        const uint32_t lastAlive = m_lastAliveMs.load();
        const uint32_t now = WatchdogNowMs();
        const uint32_t delta = now - lastAlive;
        // Wrap-safe; a negative difference (a heartbeat stored after the load,
        // newer than now) is alive
        if (static_cast<int32_t>(delta) > 0 && delta > timeoutMs)
        {
            stalledFor = std::chrono::duration_cast<dmq::Duration>(std::chrono::milliseconds(delta));
            return true;
        }
        return false;
    }

private:
    std::atomic<uint32_t> m_timeoutMs{0};    // 0: no watchdog
    std::atomic<uint32_t> m_lastAliveMs{0};  // WatchdogNowMs() at the last heartbeat
    std::atomic<bool> m_watched{false};      // the loop has started (LoopStarted())
};

} // namespace detail
} // namespace dmq::os

#endif // DMQ_THREAD_WATCHDOG_H
