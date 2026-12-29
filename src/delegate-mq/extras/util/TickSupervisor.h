#ifndef DMQ_TICK_SUPERVISOR_H
#define DMQ_TICK_SUPERVISOR_H

/// @file TickSupervisor.h
/// @brief Notices a timer tick that stopped arriving, and says so.
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @details
/// NetworkNode and LinkNode do their work (receive, ACKs, retries) from a
/// dmq::util::Timer tick dispatched to their own thread. A Timer only fires when
/// the application calls Timer::ProcessTimers(). Without that call the node does
/// nothing and nothing reports it: no message is received, sent messages are
/// never retried or failed. This class turns that into an error.
///
/// The node's thread runs Check() from its idle handler, which the thread's own
/// queue wait drives, not a Timer, so it runs when the ticks don't. The tick
/// calls Tick(). When no tick has arrived for the limit, Check() logs an error
/// naming Timer::ProcessTimers() and reports `TIMER/NOT_DRIVEN` through
/// dmq::ReportError(), once per stall; a tick after that logs that ticks resumed.
///
/// Arm() runs before the thread starts; Tick() and Check() both run on that
/// thread, so the class needs no lock.

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/extras/util/Timer.h"
#include <chrono>
#include <cstdio>

namespace dmq::util {

class TickSupervisor
{
public:
    /// @brief The limit for a node ticking every tickPeriod: dmq::TIMER_STALL_TIMEOUT
    /// (DMQ_TIMER_STALL_TIMEOUT), and at least 4 periods. Zero when the check is off.
    static dmq::Duration LimitFor(dmq::Duration tickPeriod)
    {
        const dmq::Duration limit = dmq::TIMER_STALL_TIMEOUT;
        if (limit <= dmq::Duration::zero())
            return dmq::Duration::zero();
        return (tickPeriod * 4 > limit) ? tickPeriod * 4 : limit;
    }

    /// @brief How often the idle handler running Check() should run: half the
    /// limit, and never zero (a 1-tick limit would halve to zero, which
    /// SetIdleHandler() rejects).
    static dmq::Duration CheckInterval(dmq::Duration limit)
    {
        const dmq::Duration half = limit / 2;
        return (half > dmq::Duration::zero()) ? half : limit;
    }

    /// @brief Start watching. Call before the thread running Tick() and Check() starts.
    /// @param[in] limit - from LimitFor(); zero turns the check off.
    /// @param[in] name - the node, for the log and the error event (copied).
    void Arm(dmq::Duration limit, const char* name)
    {
        m_limit = limit;
        m_last = Timer::GetNow();
        m_reported = false;
        snprintf(m_name, sizeof(m_name), "%s", name ? name : "");
    }

    /// @return true if Arm() turned the check on: set the thread's idle handler.
    bool Enabled() const { return m_limit > dmq::Duration::zero(); }

    /// @brief Call from the timer tick.
    void Tick()
    {
        m_last = Timer::GetNow();
        if (m_reported) {
            m_reported = false;
            DMQ_LOG_INF("TickSupervisor", "[%s] timer ticks resumed", m_name);
        }
    }

    /// @brief Call from the thread's idle handler.
    void Check()
    {
        if (!Enabled() || m_reported)
            return;
        const dmq::Duration silent = Timer::GetNow() - m_last;
        if (silent < m_limit)
            return;
        m_reported = true;
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(silent).count();
        DMQ_LOG_ERR("TickSupervisor", "[%s] no timer tick for %ld ms: is Timer::ProcessTimers() called?",
                    m_name, static_cast<long>(ms));
        dmq::ReportError(dmq::ErrorSource::TIMER, static_cast<int>(dmq::TimerError::NOT_DRIVEN),
                         static_cast<int>(ms), 0, 0, m_name);
    }

private:
    dmq::Duration m_limit = dmq::Duration::zero();
    dmq::TimePoint m_last{};
    bool m_reported = false;
    char m_name[dmq::ErrorName::SIZE] = {};   // same limit as the error report's name
};

} // namespace dmq::util

#endif
