#ifndef DMQ_WATCHDOG_HOOK_H
#define DMQ_WATCHDOG_HOOK_H

/// @file WatchdogHook.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief The watchdog hook: an application function that Thread::WatchdogCheckAll()
/// calls for each hung thread before it faults, to capture the failure.
///
/// @details DelegateMQ captures nothing itself. The hook gets the hung thread, so the
/// application can do what its platform allows: read the thread's saved registers
/// from the OS (the program counter shows where it's stuck), start a core dump, or
/// write the thread's name to RAM that survives the reset. WatchdogCheckAll() reports
/// every hung thread to the hook (two deadlocked threads are both reported), then
/// calls WatchdogHandler() once, which never returns.
///
/// The hook runs in the task that calls WatchdogCheckAll(), not in the hung thread,
/// while that call holds the watchdog list lock (WatchdogHandler() runs after it
/// releases it). So the hook must not create or
/// destroy threads, wait on other threads, allocate, or use delegates, signals or the
/// DataBus. A hardware watchdog keeps counting meanwhile: the hook must finish before
/// it fires. It shouldn't try to recover; the fault that follows is the recovery.
///
/// Included by DelegateMQ.h after the selected thread port, which defines
/// dmq::os::Thread. Not available on bare metal (DMQ_THREAD_NONE: no threads).

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/extras/util/Fault.h"
#include <atomic>

namespace dmq::os {

/// @brief What the watchdog hook gets about one hung thread.
struct WatchdogInfo
{
    /// The hung thread. Its GetThreadId() is the OS's handle (TaskHandle_t on
    /// FreeRTOS, TX_THREAD* on ThreadX, ...), for reading its saved context.
    Thread& thread;

    /// The thread's name, as passed to its constructor.
    const char* threadName;

    /// Time since the thread was last alive (more than its watchdog timeout).
    dmq::Duration stalledFor;
};

/// @brief A watchdog hook: a plain function, not a delegate, so calling it never
/// locks or allocates.
using WatchdogHook = void (*)(const WatchdogInfo& info);

namespace detail {
    inline std::atomic<WatchdogHook> g_watchdogHook{nullptr};
}

/// @brief Set the function Thread::WatchdogCheckAll() calls for each hung thread,
/// before WatchdogHandler(). nullptr removes it. See the file notes for what the
/// hook may and may not do.
inline void SetWatchdogHook(WatchdogHook hook) noexcept { detail::g_watchdogHook.store(hook); }

namespace detail {

/// @brief One WatchdogCheckAll() pass, for the thread ports: report each expired
/// thread to the hook under the watchdog list lock (the thread can't be destroyed
/// meanwhile), then, after the lock is released, fault once.
///
/// @code
/// detail::WatchdogReport report;
/// {
///     LockGuard lock(GetWatchdogLock());
///     // for each thread: if expired, report.Expired(...)
/// }
/// report.Finish();   // WatchdogHandler() logs: never under the lock
/// @endcode
class WatchdogReport
{
public:
    /// @brief A watched thread has expired: keep the first one's name, and call
    /// the hook, if one is set.
    void Expired(Thread& thread, const char* threadName, dmq::Duration stalledFor)
    {
        if (!m_expired)
        {
            // Copied: the Thread may be gone once the lock is released
            size_t i = 0;
            for (; threadName != nullptr && threadName[i] != '\0' && i + 1 < sizeof(m_first); ++i)
                m_first[i] = threadName[i];
            m_first[i] = '\0';
            m_expired = true;
        }
        // A hook that calls WatchdogCheckAll() again (a bug) re-enters here on the
        // same thread: the watchdog lock is recursive. Don't call the hook again.
        // Constant-initialized, so no guard; reset on every exit, a throw included.
        static std::atomic<bool> running{false};
        if (running.load())
            return;
        if (WatchdogHook hook = g_watchdogHook.load())
        {
            struct Running
            {
                std::atomic<bool>& flag;
                explicit Running(std::atomic<bool>& f) : flag(f) { flag.store(true); }
                ~Running() { flag.store(false); }
                Running(const Running&) = delete;
                Running& operator=(const Running&) = delete;
            } running_(running);
            hook(WatchdogInfo{ thread, threadName, stalledFor });
        }
    }

    /// @brief After every thread is checked and the watchdog list lock released:
    /// WatchdogHandler() with the first expired thread's name, if any expired. It
    /// never returns then.
    void Finish() const
    {
        if (m_expired)
            ::WatchdogHandler(m_first);
    }

private:
    // The first expired thread's name, for WatchdogHandler()'s one line: a
    // truncated name only shortens that line, so not a DMQ_* setting
    char m_first[64] = {};
    bool m_expired = false;
};

} // namespace detail
} // namespace dmq::os

#endif // DMQ_WATCHDOG_HOOK_H
