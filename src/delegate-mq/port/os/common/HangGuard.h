#ifndef DMQ_HANG_GUARD_H
#define DMQ_HANG_GUARD_H

/// @file HangGuard.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Upper limits for the waits the library can't abandon: a thread's start
/// and exit, a queue drain, a Stop() waiting for calls in progress on other
/// threads. A wait that goes dmq::HANG_TIMEOUT (DMQ_HANG_TIMEOUT_MS) without
/// progress reports ThreadError::WAIT_HUNG and faults, instead of hanging silently.
///
/// @details These waits can't simply time out and carry on: the caller frees
/// memory the other side may still be using, so returning early would be a
/// use-after-free. A wait past the limit therefore never returns. It names the
/// object and the wait (dmq::HangWait), so the hang shows up as a named fault
/// rather than a system that stops with no report.
///
/// - **Progress restarts the limit.** A caller passes a counter that the other
///   side advances (a message finished, a drain pass that took messages), so a
///   long drain that keeps moving never faults.
/// - **Zero waits forever** (DMQ_HANG_TIMEOUT_MS = 0): no time check runs.
/// - **Report order:** printf() first, as FaultHandler() does, so the line is on
///   the console even when a log or error handler is gone (static destruction);
///   then dmq::ReportError(), DMQ_LOG_ERR(), and FaultHandler() with the
///   caller's file and line.
/// - **Locks:** call ReportHungWait() with no lock held that the error or log
///   handler could take. Callers waiting on a condition variable copy the name
///   to the stack and unlock first.
/// - **Before the scheduler runs** dmq::Clock doesn't advance on some RTOS
///   ports, so a deadline never expires there: no false fault.
///
/// No heap and no stored callables: the poll helper calls its arguments on the
/// spot. Ports and extras/ include this header directly.

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/extras/util/Fault.h"
#include <cstdint>
#include <cstdio>

namespace dmq::detail {

/// @brief A hang limit that restarts on progress. Not thread-safe: one waiter.
class HangDeadline
{
public:
    /// @param[in] progress - the progress counter's value at the start of the wait
    explicit HangDeadline(uint32_t progress = 0) noexcept
        : m_progress(progress), m_since(dmq::Clock::now()) {}

    /// @brief Restart the limit if the counter moved since the last call.
    /// @return true if the wait went dmq::HANG_TIMEOUT without progress.
    bool Expired(uint32_t progress) noexcept
    {
        if (dmq::HANG_TIMEOUT.count() == 0)
            return false;
        const dmq::TimePoint now = dmq::Clock::now();
        if (progress != m_progress) {
            m_progress = progress;
            m_since = now;
            return false;
        }
        return now - m_since >= dmq::HANG_TIMEOUT;
    }

    /// @brief Expired() for a wait with no progress counter.
    bool Expired() noexcept { return Expired(m_progress); }

private:
    uint32_t m_progress;
    dmq::TimePoint m_since;
};

/// @brief The longest single native wait a bounded wait uses: it then checks
/// its deadline. Short enough that a progress check runs often, long enough
/// that an idle wait costs nothing. A 16-bit FreeRTOS tick holds it at any
/// tick rate up to 65 kHz.
inline constexpr std::chrono::milliseconds HANG_WAIT_STEP{1000};

/// @brief One native wait's length: HANG_WAIT_STEP, or the limit itself when it
/// is shorter (so a short DMQ_HANG_TIMEOUT_MS is still met within a step).
inline constexpr std::chrono::milliseconds HangStep() noexcept
{
    return (dmq::HANG_TIMEOUT.count() != 0 && dmq::HANG_TIMEOUT < HANG_WAIT_STEP)
        ? dmq::HANG_TIMEOUT : HANG_WAIT_STEP;
}

/// @brief Report a hung wait, then fault. Never returns.
/// @param[in] name - the thread's or component's name (copied before any lock
///   that guards it was released); may be null
/// @param[in] what - which wait
/// @param[in] file, line - the wait's location, for FaultHandler()
DMQ_NORETURN inline void ReportHungWait(const char* name, dmq::HangWait what,
                                        const char* file, unsigned short line)
{
    const char* n = (name != nullptr) ? name : "";
    const unsigned ms = static_cast<unsigned>(dmq::HANG_TIMEOUT.count());
    // First, before any handler: a last message right before a fault may printf
    printf("DelegateMQ: %s wait hung on '%s': no progress for %u ms (DMQ_HANG_TIMEOUT_MS)\n",
           dmq::HangWaitName(what), n, ms);
    fflush(stdout);
    dmq::ReportError(dmq::ErrorSource::THREAD, static_cast<int>(dmq::ThreadError::WAIT_HUNG),
                     static_cast<int>(what), 0, 0, n);
    DMQ_LOG_ERR("HangGuard", "%s wait hung on '%s': no progress for %u ms",
                dmq::HangWaitName(what), n, ms);
    dmq::util::FaultHandler(file, line);
}

/// @brief Wait until done() is true, calling sleep() between checks. Faults
/// (ReportHungWait()) after dmq::HANG_TIMEOUT without progress.
/// @param[in] done - the condition to wait for
/// @param[in] sleep - one short pause (a tick, a millisecond)
/// @param[in] progress - returns a counter the other side advances; a change
///   restarts the limit
template <class Done, class Sleep, class Progress>
void PollUntil(Done done, Sleep sleep, Progress progress, const char* name, dmq::HangWait what,
               const char* file, unsigned short line)
{
    HangDeadline deadline(progress());
    while (!done()) {
        if (deadline.Expired(progress()))
            ReportHungWait(name, what, file, line);
        sleep();
    }
}

/// @brief Where a bounded wait is, for its report: the thread's or component's
/// name and the caller's file and line. Built by DMQ_HANG_SITE(name).
struct HangSite
{
    const char* name;
    const char* file;
    unsigned short line;
};

/// @brief No progress counter: PollUntil() with a constant one.
inline uint32_t NoProgress() noexcept { return 0u; }

} // namespace dmq::detail

/// A HangSite for a wait made here (this file and line), on behalf of name.
#define DMQ_HANG_SITE(name) \
    ::dmq::detail::HangSite{ (name), __FILE__, static_cast<unsigned short>(__LINE__) }

/// Report a hung wait here (this file and line), then fault.
#define DMQ_HUNG_WAIT(name, what) \
    ::dmq::detail::ReportHungWait((name), (what), __FILE__, static_cast<unsigned short>(__LINE__))

/// dmq::detail::PollUntil() with this file and line.
#define DMQ_POLL_UNTIL(done, sleep, progress, name, what) \
    ::dmq::detail::PollUntil((done), (sleep), (progress), (name), (what), \
                             __FILE__, static_cast<unsigned short>(__LINE__))

#endif // DMQ_HANG_GUARD_H
