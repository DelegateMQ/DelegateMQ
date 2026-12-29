#include "Timer.h"
#include "Fault.h"
#include <array>
#include <stdexcept>
#include <chrono>
#include <algorithm>

namespace dmq::util {


std::atomic<bool> Timer::m_timerStopped{false};
std::atomic<void (*)()> Timer::m_scheduleChanged{nullptr};

//------------------------------------------------------------------------------
// Constructor
//------------------------------------------------------------------------------
Timer::Timer()
{
    const dmq::LockGuard<dmq::CriticalSection> lock(GetLock());
    m_enabled = false;
}

//------------------------------------------------------------------------------
// Destructor
//------------------------------------------------------------------------------
Timer::~Timer()
{
    // A ProcessTimers() pass that copied this timer's subscribers must not call
    // them once this returns: they may dispatch to a thread or object destroyed
    // next (a member Thread of the class that owns this timer). Under the
    // process lock: a call that hasn't started is cancelled; one that is running
    // on another thread is waited out; one running on this thread (the callback
    // destroying its own timer) is not waited for.
    for (;;)
    {
        {
            const dmq::LockGuard<dmq::RecursiveMutex> processLock(GetProcessLock());
            if (!m_slot || !m_invoking)
            {
                CancelPending();
                Unlink();
                return;
            }
        }

        // Running: take the invoke lock. On another thread this waits until the
        // callback returns; on the invoking thread (recursive) it doesn't.
        const dmq::LockGuard<dmq::RecursiveMutex> invokeLock(GetInvokeLock());
        const dmq::LockGuard<dmq::RecursiveMutex> processLock(GetProcessLock());
        if (m_slot && m_invoking)
        {
            // Still running while this thread holds the invoke lock: this thread
            // is the one running it. ProcessTimers() won't touch this timer again.
            CancelPending();
            Unlink();
            return;
        }
        // Finished (or a later pass took it again): check again
    }
}

//------------------------------------------------------------------------------
// CancelPending
//------------------------------------------------------------------------------
void Timer::CancelPending()
{
    // Caller holds GetProcessLock(). ProcessTimers() skips a slot set to nullptr.
    if (m_slot)
    {
        *m_slot = nullptr;
        m_slot = nullptr;
    }
    m_invoking = false;
}

//------------------------------------------------------------------------------
// Unlink
//------------------------------------------------------------------------------
void Timer::Unlink()
{
    // Caller holds GetProcessLock()
    const dmq::LockGuard<dmq::CriticalSection> lock(GetLock());

    // Remove 'this' from the intrusive linked list
    Timer** pp = &GetTimersHead();
    while (*pp != nullptr)
    {
        if (*pp == this)
        {
            *pp = this->m_next;
            this->m_next = nullptr;
            break;
        }
        pp = &((*pp)->m_next);
    }
}

//------------------------------------------------------------------------------
// Start
//------------------------------------------------------------------------------
void Timer::Start(dmq::Duration timeout, bool once)
{
    if (timeout <= dmq::Duration(0)) {
#if !defined(__cpp_exceptions) || defined(DMQ_ASSERTS)
        // Use the macro from Fault.h to halt the system
        DMQ_ASSERT();
        return;
#else
        throw std::invalid_argument("Timeout cannot be 0");
#endif
    }

    {
        const dmq::LockGuard<dmq::CriticalSection> lock(GetLock());

        m_timeout = timeout;
        m_once = once;
        m_expireTime = GetNow() + m_timeout;
        m_enabled = true;

        // Search for 'this' in the intrusive list
        bool found = false;
        Timer* p = GetTimersHead();
        while (p != nullptr)
        {
            if (p == this)
            {
                found = true;
                break;
            }
            p = p->m_next;
        }

        // Only add if not already in the list. 
        if (!found)
        {
            m_next = GetTimersHead();
            GetTimersHead() = this;
        }
    }

    // Outside the lock: a driver sleeping on GetNextExpiry() recomputes its deadline
    if (auto handler = m_scheduleChanged.load())
        handler();
}

//------------------------------------------------------------------------------
// Stop
//------------------------------------------------------------------------------
void Timer::Stop()
{
    const dmq::LockGuard<dmq::CriticalSection> lock(GetLock());

    m_enabled = false;

    // Don't remove immediately! Just set a flag.
    // Let ProcessTimers() handle the actual removal safely.
    m_timerStopped = true;
}

//------------------------------------------------------------------------------
// CheckExpired
//------------------------------------------------------------------------------
bool Timer::CheckExpired(dmq::TimePoint now, bool& fellBehind)
{
    if (!m_enabled)
        return false;

    // Has the timer expired?
    if (now < m_expireTime)
        return false;     // Not expired yet

    if (m_once)
    {
        m_enabled = false;
        m_timerStopped = true;
    }
    else
    {
        // Increment the timer to the next expiration
        m_expireTime += m_timeout;

        // Check if we are still behind (timer starvation). If the new deadline
        // is not after `now`, a whole period was missed. `>=`, not `>`: a
        // deadline equal to `now` would leave the timer due and fire it again
        // in the same ProcessTimers() call.
        if (now >= m_expireTime)
        {
            // The timer has fallen behind. Skip the missed periods and expire one
            // full period from now. Every expired timer so leaves this call with
            // a deadline after `now`, so it fires at most once per call.
            m_expireTime = now + m_timeout;

            // Timer processing is falling behind. Maybe user timer expiration is too
            // short, time processing takings too long, or CheckExpired not called
            // frequently enough. Reported by ProcessTimers() once the lock is
            // released: no log handler may run with interrupts masked.
            fellBehind = true;
        }
    }

    return true;
}

//------------------------------------------------------------------------------
// ProcessTimers
//------------------------------------------------------------------------------
void Timer::ProcessTimers()
{
    // Drains all expired timers across multiple passes so a single call always
    // fully clears the backlog, regardless of how many timers expired in the
    // same tick — mirrors TransportMonitor::Process()'s identical "batch cap
    // exceeded mid-drain" handling for the same MAX_TIMER_EXPIRED-sized batch.
    //
    // One `now` for the whole call: a timer that expires is re-armed after it
    // (CheckExpired()), so each pass finds fewer due timers and the call ends
    // even when callbacks take longer than the timers' periods. Reading the
    // clock per pass let a busy system find 16 due timers forever.
    const dmq::TimePoint now = GetNow();
    size_t remaining;

    do {
        std::array<dmq::Signal<void()>::Snapshot, dmq::MAX_TIMER_EXPIRED> snapshots;
        // expired[i] is the timer whose subscribers are in snapshots[i]. Each
        // timer points back at its entry (m_slot) until its callbacks have run;
        // ~Timer() sets the entry to nullptr to cancel them (see ~Timer()).
        std::array<Timer*, dmq::MAX_TIMER_EXPIRED> expired{};
        size_t count = 0;
        remaining = 0;
        bool fellBehind = false;

        // Clears the back-pointers of entries not yet run if a callback throws,
        // so no timer is left pointing into this stack frame. Disarmed once every
        // callback has run (each entry is cleared then), so the normal path
        // doesn't take the process lock again.
        struct SlotGuard {
            std::array<Timer*, dmq::MAX_TIMER_EXPIRED>& entries;
            bool active = true;
            ~SlotGuard() {
                if (!active)
                    return;
                const dmq::LockGuard<dmq::RecursiveMutex> processLock(GetProcessLock());
                for (Timer*& t : entries) {
                    if (t) {
                        t->m_slot = nullptr;
                        t->m_invoking = false;
                        t = nullptr;
                    }
                }
            }
        } slotGuard{ expired };

        {
            // Held until every timer found expired below has had its subscribers
            // copied and its slot set. ~Timer() takes it too, so none of those
            // timers can be destroyed in between.
            const dmq::LockGuard<dmq::RecursiveMutex> processLock(GetProcessLock());

            {
                const dmq::LockGuard<dmq::CriticalSection> lock(GetLock());

                // Remove disabled timer from the list if stopped
                if (m_timerStopped)
                {
                    Timer** pp = &GetTimersHead();
                    while (*pp != nullptr)
                    {
                        if (!((*pp)->m_enabled))
                        {
                            Timer* next = (*pp)->m_next;
                            (*pp)->m_next = nullptr;
                            *pp = next;
                        }
                        else
                        {
                            pp = &((*pp)->m_next);
                        }
                    }
                    m_timerStopped = false;
                }

                // Identify expired timers while holding the lock.
                Timer* t = GetTimersHead();
                while (t != nullptr)
                {
                    if (count >= dmq::MAX_TIMER_EXPIRED) {
                        // Batch is full for this pass. Deliberately do NOT call
                        // CheckExpired() on the remaining timers here — that would
                        // mutate their expiry state (advance m_expireTime / disable
                        // a one-shot) without capturing a snapshot, permanently
                        // dropping that expiration. Leaving them untouched lets the
                        // next pass process them correctly. Count only those that
                        // are due and that the next pass would take.
                        for (const Timer* rem = t; rem != nullptr; rem = rem->m_next) {
                            if (rem->m_enabled && rem->m_slot == nullptr && now >= rem->m_expireTime)
                                ++remaining;
                        }
                        break;
                    }

                    // A timer whose callbacks from an earlier expiry haven't finished
                    // (another thread's ProcessTimers(), or a ProcessTimers() called
                    // from one of its callbacks) is left for a later pass, untouched.
                    if (t->m_slot == nullptr && t->CheckExpired(now, fellBehind))
                        expired[count++] = t;
                    t = t->m_next;
                }
            }

            // Copy each expired timer's subscribers outside the critical section:
            // GetSnapshot() takes the signal's OS mutexes and can allocate, neither
            // of which is allowed with interrupts masked.
            for (size_t i = 0; i < count; ++i)
            {
                snapshots[i] = expired[i]->OnExpired.GetSnapshot();
                expired[i]->m_slot = &expired[i];
                expired[i]->m_invoking = false;
            }
        }

        // Call the client's expired callback functions outside the process lock.
        // This allows callbacks to perform thread-safe operations (like DataBus::Publish)
        // and to wait for another thread that destroys a different timer.
        // The Snapshot holds shared_ptrs to the delegates, so the callback targets
        // stay valid; a timer destroyed before its turn is skipped (~Timer()).
        for (size_t i = 0; i < count; ++i)
        {
            // Held while this timer's callbacks run, so ~Timer() on another thread
            // can wait for them (and on this thread, being recursive, doesn't).
            const dmq::LockGuard<dmq::RecursiveMutex> invokeLock(GetInvokeLock());
            bool run = false;
            {
                const dmq::LockGuard<dmq::RecursiveMutex> processLock(GetProcessLock());
                if (expired[i] != nullptr)
                {
                    expired[i]->m_invoking = true;
                    run = true;
                }
            }
            if (run)
                dmq::Signal<void()>::InvokeSnapshot(snapshots[i]);
            {
                const dmq::LockGuard<dmq::RecursiveMutex> processLock(GetProcessLock());
                if (expired[i] != nullptr)
                {
                    expired[i]->m_slot = nullptr;
                    expired[i]->m_invoking = false;
                    expired[i] = nullptr;
                }
            }
            snapshots[i] = {};  // release shared_ptr refs so delegates aren't held between calls
        }
        slotGuard.active = false;   // every entry was cleared above

        if (fellBehind) {
            // Rate-limited log: the first time, then every 100th. The count is
            // shared by every ProcessTimers() caller, so it is updated under the
            // process lock; the log and the report use a local copy, outside it.
            static uint32_t s_fellBehind = 0;
            uint32_t fellBehindCount = 0;
            {
                const dmq::LockGuard<dmq::RecursiveMutex> processLock(GetProcessLock());
                fellBehindCount = ++s_fellBehind;
            }
            if (fellBehindCount == 1 || fellBehindCount % 100 == 0)
                DMQ_LOG_WRN("Timer", "processing falling behind: periodic timers missed whole periods (%lu times)",
                            static_cast<unsigned long>(fellBehindCount));
            dmq::ReportError(dmq::ErrorSource::TIMER, static_cast<int>(dmq::TimerError::FELL_BEHIND), static_cast<int>(fellBehindCount));
        }
        if (remaining > 0) {
            // Rate-limited like the fell-behind log, with its count updated the
            // same way (under the process lock); the error report is not
            static uint32_t s_batchCap = 0;
            uint32_t batchCapCount = 0;
            {
                const dmq::LockGuard<dmq::RecursiveMutex> processLock(GetProcessLock());
                batchCapCount = ++s_batchCap;
            }
            if (batchCapCount == 1 || batchCapCount % 100 == 0)
                DMQ_LOG_WRN("Timer", "batch cap reached, %lu due timers remain: continuing (%lu times)",
                            static_cast<unsigned long>(remaining), static_cast<unsigned long>(batchCapCount));
            dmq::ReportError(dmq::ErrorSource::TIMER, static_cast<int>(dmq::TimerError::BATCH_CAP), static_cast<int>(remaining));
        }

    } while (remaining > 0);
}

//------------------------------------------------------------------------------
// GetNextExpiry
//------------------------------------------------------------------------------
dmq::Duration Timer::GetNextExpiry()
{
    const dmq::LockGuard<dmq::CriticalSection> lock(GetLock());

    bool found = false;
    dmq::TimePoint earliest{};
    for (const Timer* t = GetTimersHead(); t != nullptr; t = t->m_next)
    {
        if (t->m_enabled && (!found || t->m_expireTime < earliest))
        {
            earliest = t->m_expireTime;
            found = true;
        }
    }
    if (!found)
        return dmq::Duration::max();

    const dmq::TimePoint now = GetNow();
    return earliest <= now ? dmq::Duration(0) : std::chrono::duration_cast<dmq::Duration>(earliest - now);
}

//------------------------------------------------------------------------------
// SetScheduleChangedHandler
//------------------------------------------------------------------------------
void Timer::SetScheduleChangedHandler(void (*handler)()) noexcept
{
    m_scheduleChanged.store(handler);
}

//------------------------------------------------------------------------------
// GetNow
//------------------------------------------------------------------------------
dmq::TimePoint Timer::GetNow()
{
    // dmq::Duration is the clock's own duration on every port (nanoseconds on
    // the desktop ports and NuttX), so this cast only fixes the time_point type.
    return std::chrono::time_point_cast<dmq::Duration>(dmq::Clock::now());
}

} // namespace dmq::util