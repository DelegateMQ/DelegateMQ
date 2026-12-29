#ifndef DMQ_DISPATCH_GATE_H
#define DMQ_DISPATCH_GATE_H

/// @file DispatchGate.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief DispatchGate: lets an RTOS Thread drain and delete its queue while
/// other threads may be posting to it.
///
/// @details DispatchDelegate() runs on the posting thread, so a post can be in
/// the middle of its queue send when the Thread exits and deletes the queue
/// (a freed kernel object, or on Zephyr a freed buffer, written to). The gate
/// closes the queue to new posts and counts the ones in progress:
///
/// - DispatchDelegate(): `Enter()` before the send (false: the thread is not
///   running, report NOT_RUNNING), `Leave()` after it.
/// - ExitThread(): `Close()` first, so no new post gets in, then
///   `DrainIdle()` before the queue is deleted: it empties the queue, waits
///   for the posts already inside to finish, and empties it again. Emptying it
///   first frees the slots a post blocked on a full queue (FullPolicy::TIMEOUT)
///   is waiting for, so the exit doesn't wait out its dispatch timeout.
/// - CreateThread(): `Open()` once the queue exists.
///
/// The count is updated under a short dmq::CriticalSection (no OS mutex, so it
/// works before the scheduler starts and never blocks; no atomic
/// read-modify-write, for Cortex-M0). Closed until the first Open().

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/port/os/common/HangGuard.h"
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace dmq::os::detail {

class DispatchGate
{
public:
    /// Before a post. @return false if the gate is closed: post nothing
    bool Enter()
    {
        dmq::LockGuard<dmq::CriticalSection> lock(Lock());
        if (m_closed.load())
            return false;
        m_inFlight.store(m_inFlight.load() + 1u);
        return true;
    }

    /// After a post that Enter() let in, sent or not
    void Leave()
    {
        dmq::LockGuard<dmq::CriticalSection> lock(Lock());
        m_inFlight.store(m_inFlight.load() - 1u);
    }

    /// Refuse new posts (the thread is exiting)
    void Close()
    {
        dmq::LockGuard<dmq::CriticalSection> lock(Lock());
        m_closed.store(true);
    }

    /// Accept posts (the queue exists)
    void Open()
    {
        dmq::LockGuard<dmq::CriticalSection> lock(Lock());
        m_closed.store(false);
    }

    bool IsOpen() const { return !m_closed.load(); }

    /// After Close(): wait until every post that got in has left. Bounded: a
    /// post that never leaves faults after dmq::HANG_TIMEOUT without one
    /// leaving (HangWait::PRIORITY_GATE, see HangGuard.h).
    /// @param sleep yields for about one tick; called only while one is in
    /// progress, so never before the scheduler runs (no post can be)
    /// @param site the Thread's name and the caller's location: DMQ_HANG_SITE(name)
    template <class Sleep>
    void WaitIdle(Sleep sleep, const dmq::detail::HangSite& site) const
    {
        dmq::detail::HangDeadline deadline(m_inFlight.load());
        while (m_inFlight.load() != 0u) {
            if (deadline.Expired(m_inFlight.load()))
                dmq::detail::ReportHungWait(site.name, dmq::HangWait::PRIORITY_GATE, site.file, site.line);
            sleep();
        }
    }

    /// After Close(): drain the queue (cancelling each message, see
    /// CancelThreadMsg()), wait for the posts in progress, drain what they
    /// added. The queue is then empty for good and may be deleted.
    /// @param queue the port's delegate queue (its DrainAndDelete())
    /// Bounded: posts that stay in progress fault after dmq::HANG_TIMEOUT with
    /// none leaving and nothing drained (HangWait::DRAIN, see HangGuard.h).
    /// @param sleep as for WaitIdle()
    /// @param site as for WaitIdle()
    /// @return the messages discarded, for ReportDiscarded()
    template <class Queue, class Sleep>
    size_t DrainIdle(Queue& queue, Sleep sleep, const dmq::detail::HangSite& site) const
    {
        // Drain on every pass: each message taken frees a slot, so a post
        // blocked on a full queue finishes now, even when more posts are
        // blocked than the queue has slots
        size_t discarded = queue.DrainAndDelete();
        // Progress: a message drained (discarded rises) or a post leaving
        // (in-flight falls). The difference moves on either; a sum wouldn't
        // when a drained slot lets a blocked post in and out (+1 and -1).
        // Unsigned: wraps harmlessly, only a change matters.
        auto progress = [&]() { return static_cast<uint32_t>(discarded) - m_inFlight.load(); };
        dmq::detail::HangDeadline deadline(progress());
        while (m_inFlight.load() != 0u) {
            if (deadline.Expired(progress()))
                dmq::detail::ReportHungWait(site.name, dmq::HangWait::DRAIN, site.file, site.line);
            sleep();
            discarded += queue.DrainAndDelete();
        }
        return discarded + queue.DrainAndDelete();
    }

private:
    static dmq::CriticalSection& Lock() { return dmq::detail::ImmortalLock<dmq::CriticalSection, DispatchGate>::Get(); }

    std::atomic<bool> m_closed{true};
    std::atomic<uint32_t> m_inFlight{0};
};

} // namespace dmq::os::detail

#endif // DMQ_DISPATCH_GATE_H
