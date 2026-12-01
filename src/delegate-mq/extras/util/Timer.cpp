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
    // Wait out a ProcessTimers() that found this timer expired and hasn't
    // copied its subscribers yet (see GetProcessLock()).
    const dmq::LockGuard<dmq::RecursiveMutex> processLock(GetProcessLock());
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
bool Timer::CheckExpired(bool& fellBehind)
{
    if (!m_enabled)
        return false;

    // Has the timer expired?
    if (GetNow() < m_expireTime)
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

        // Check if we are still behind (timer starvation)
        // If the new deadline is STILL in the past, we are falling behind.
        const dmq::TimePoint now = GetNow();
        if (now > m_expireTime)
        {
            // The timer has fallen behind. Skip the missed periods and expire one
            // full period from now; expiring at `now` would fire again on the
            // very next ProcessTimers() call.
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
    size_t count;

    do {
        std::array<dmq::Signal<void()>::Snapshot, dmq::MAX_TIMER_EXPIRED> snapshots;
        count = 0;
        size_t remaining = 0;
        bool fellBehind = false;

        {
            // Held until every timer found expired below has had its subscribers
            // copied. ~Timer() takes it too, so none of those timers can be
            // destroyed in between.
            const dmq::LockGuard<dmq::RecursiveMutex> processLock(GetProcessLock());

            std::array<Timer*, dmq::MAX_TIMER_EXPIRED> expired;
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
                        // next pass process them correctly.
                        Timer* rem = t;
                        while (rem != nullptr) { ++remaining; rem = rem->m_next; }
                        break;
                    }

                    if (t->CheckExpired(fellBehind))
                        expired[count++] = t;
                    t = t->m_next;
                }
            }

            // Copy each expired timer's subscribers outside the critical section:
            // GetSnapshot() takes the signal's OS mutexes and can allocate, neither
            // of which is allowed with interrupts masked.
            for (size_t i = 0; i < count; ++i)
                snapshots[i] = expired[i]->OnExpired.GetSnapshot();
        }

        // Call the client's expired callback functions outside the lock.
        // This allows callbacks to perform thread-safe operations (like DataBus::Publish)
        // without risking a deadlock with the global timer lock.
        // The Snapshot holds shared_ptrs to the delegates, so even if a Timer
        // was deleted on another thread after the lock was released, the
        // callback targets remain valid.
        for (size_t i = 0; i < count; ++i)
        {
            dmq::Signal<void()>::InvokeSnapshot(snapshots[i]);
            snapshots[i] = {};  // release shared_ptr refs so delegates aren't held between calls
        }

        if (fellBehind) {
            // Rate-limited log: the first time, then every 100th. A plain counter
            // (one driver calls ProcessTimers(); a lost count is harmless).
            static uint32_t s_fellBehind = 0;
            if (++s_fellBehind == 1 || s_fellBehind % 100 == 0)
                DMQ_LOG_WRN("Timer", "processing falling behind: periodic timers missed whole periods (%lu times)",
                            static_cast<unsigned long>(s_fellBehind));
            dmq::ReportError(dmq::ErrorSource::TIMER, static_cast<int>(dmq::TimerError::FELL_BEHIND), static_cast<int>(s_fellBehind));
        }
        if (remaining > 0) {
            DMQ_LOG_WRN("Timer", "batch cap reached, %lu timers remain: continuing", static_cast<unsigned long>(remaining));
            dmq::ReportError(dmq::ErrorSource::TIMER, static_cast<int>(dmq::TimerError::BATCH_CAP), static_cast<int>(remaining));
        }

    } while (count == dmq::MAX_TIMER_EXPIRED);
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
    // time_point_cast converts the internal clock resolution (nanos) 
    // to your custom resolution (millis) inside the time_point wrapper.
    return std::chrono::time_point_cast<dmq::Duration>(dmq::Clock::now());
}

} // namespace dmq::util