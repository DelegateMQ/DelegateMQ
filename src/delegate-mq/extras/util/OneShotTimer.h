#ifndef DMQ_ONE_SHOT_TIMER_H
#define DMQ_ONE_SHOT_TIMER_H

/// @file OneShotTimer.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief "Run this on my thread once, in 200 ms": a one-shot timer in one
/// member, for timeouts, retries and debounce.
///
/// @code
/// class Door {
///     dmq::os::Thread m_thread{"Door"};
///     dmq::util::OneShotTimer m_autoClose{&m_thread};    // callbacks on m_thread
///
///     void OnOpened() { m_autoClose.Start(5s, dmq::MakeDelegate(this, &Door::Close)); }
///     void OnMotion() { m_autoClose.Start(5s); }          // restart: debounce
///     void OnClosed() { m_autoClose.Stop(); }
/// };
/// @endcode
///
/// The same with a dmq::util::Timer takes the timer, a ScopedConnection that
/// must be stored, and an async delegate, and a callback already queued to the
/// thread still runs after Stop() or a restart, so each handler re-checks the
/// time. OneShotTimer does that check itself:
///
/// - The callback runs at most once per Start(), on the thread given to the
///   constructor (none: the thread that calls Timer::ProcessTimers()).
/// - After Stop(), or a Start() that restarted the countdown, the earlier
///   expiry never runs the callback, even if it was already queued.
/// - Start() again before it fires restarts the countdown (debounce).
///   Start(timeout) keeps the callback; Start(timeout, callback) replaces it.
/// - Each expiry carries the generation of the Start() it belongs to; a
///   Start() or Stop() since then bumps it, and the callback runs only if the
///   generation still matches and the deadline has passed.
/// - Destroying the OneShotTimer stops it. A callback already queued then
///   finds it stopped and doesn't run; the state it checks is shared with the
///   queued call, so nothing touches the destroyed timer.
/// - Built on dmq::util::Timer: something must call Timer::ProcessTimers(),
///   as for any timer. Start()/Stop() take OS mutexes: call them from a
///   thread, not an interrupt. The callback runs holding the callback lock, so
///   it may call Start() or Stop() itself, and another thread's Start()/Stop()
///   (and the destructor) waits for a callback that is running. The expiry
///   itself never waits for a running callback, so Timer::ProcessTimers() isn't
///   held up by it.
/// - If the callback's thread rejects or discards the expiry (a full queue
///   under FullPolicy::DROP, a thread that isn't running or exits), the thread
///   reports it and the timer stops: IsRunning() is false again.
/// - Allocates like the rest of the library: Start(timeout, callback) copies
///   the callback, and each expiry is an async call to the thread. Start(timeout)
///   and Stop() don't allocate.
/// - Thread ports only (it dispatches to a thread); not with DMQ_THREAD_NONE.

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/delegate/Delegate.h"
#include "delegate-mq/delegate/DelegateAsync.h"
#include "delegate-mq/delegate/UnicastDelegate.h"
#include "delegate-mq/extras/util/Timer.h"
#include <cstdint>
#include <memory>

#if !defined(DMQ_HAS_THREADING)
    #error "OneShotTimer dispatches its callback to a thread: it needs a thread port (DMQ_THREAD_*)"
#endif

namespace dmq::util {

namespace detail {

struct OneShotState;

/// One queued expiry. Delivered: OnExpiredAsync() marks it. Destroyed without
/// being delivered (the thread rejected or discarded the message): disarms the
/// timer if it still belongs to the current Start(), so IsRunning() doesn't stay
/// true for an expiry that will never run.
struct OneShotExpiry
{
    XALLOCATOR
    std::weak_ptr<OneShotState> state;
    uint32_t gen = 0;
    bool delivered = false;

    OneShotExpiry(std::weak_ptr<OneShotState> s, uint32_t g) : state(std::move(s)), gen(g) {}
    OneShotExpiry(const OneShotExpiry&) = delete;
    OneShotExpiry& operator=(const OneShotExpiry&) = delete;
    inline ~OneShotExpiry();
};

/// The timer's state, shared between the OneShotTimer and the expiries it
/// queues, so a queued expiry outlives a destroyed timer harmlessly.
///
/// Two locks, so the expiry never waits for a running callback:
/// - callbackLock (recursive): held while the callback runs and by Start(),
///   Stop(), SetThread() and the destructor, so those wait for a running
///   callback, and the callback may call them itself. Guards callback, firing.
/// - tickLock: a leaf lock, never held across a callback. Guards thread,
///   generation, armed, deadline and the Timer calls. OnTick() (inside
///   Timer::ProcessTimers()) takes only this one.
/// Lock order: callbackLock, tickLock, Timer's locks.
struct OneShotState : std::enable_shared_from_this<OneShotState>
{
    XALLOCATOR

    dmq::RecursiveMutex callbackLock;
    dmq::Mutex tickLock;
    dmq::IThread* thread = nullptr;         // where the callback runs; nullptr: the timer thread
    uint32_t generation = 0;                // bumped by every Start() and Stop()
    bool armed = false;                     // Start()ed and not yet fired or stopped
    dmq::TimePoint deadline{};              // the earliest time this Start() may fire
    dmq::UnicastDelegate<void()> callback;
    bool firing = false;                    // the callback is running (moved out of `callback`)

    /// The timer thread, on each expiry (inside Timer::ProcessTimers()): stamp
    /// it with the current generation and hand it to the callback's thread.
    void OnTick()
    {
        uint32_t gen = 0;
        dmq::IThread* target = nullptr;
        {
            dmq::LockGuard<dmq::Mutex> guard(tickLock);
            // Before the deadline: a tick of the previous Start(), collected
            // just before a restart. Stamped with the new generation, its
            // dispatch could be rejected and disarm the new Start().
            if (!armed || Timer::GetNow() < deadline)
                return;
            gen = generation;
            target = thread;
        }
        if (target == nullptr) {
            OnExpired(gen);
            return;
        }
        // The queued call holds the state and checks for itself whether it
        // still belongs to the current Start(); the token disarms the timer if
        // the thread drops the call instead
        auto expiry = dmq::xmake_shared<OneShotExpiry>(weak_from_this(), gen);
        dmq::MakeDelegate(shared_from_this(), &OneShotState::OnExpiredAsync, *target)(std::move(expiry));
    }

    /// Clears `armed` if expiry gen still belongs to the current Start()
    void Disarm(uint32_t gen)
    {
        dmq::LockGuard<dmq::Mutex> guard(tickLock);
        if (armed && gen == generation)
            armed = false;
    }

    void OnExpiredAsync(std::shared_ptr<OneShotExpiry> expiry)
    {
        expiry->delivered = true;
        OnExpired(expiry->gen);
    }

    /// On the callback's thread: run the callback if this expiry belongs to
    /// the current Start(): same generation, deadline passed.
    void OnExpired(uint32_t gen)
    {
        dmq::LockGuard<dmq::RecursiveMutex> guard(callbackLock);
        {
            dmq::LockGuard<dmq::Mutex> tick(tickLock);
            if (!armed || gen != generation || Timer::GetNow() < deadline)
                return;
            armed = false;
        }
        // Moved out while it runs (no copy, no heap): a callback that calls
        // Start(timeout, other) replaces `callback` without destroying the
        // delegate that is running. Put back unless it was replaced.
        struct PutBack {
            OneShotState& state;
            dmq::UnicastDelegate<void()> running;
            ~PutBack() {           // also if the callback throws
                state.firing = false;
                if (state.callback.Empty())
                    state.callback = std::move(running);
            }
        } putBack{ *this, std::move(callback) };
        firing = true;
        if (putBack.running)
            putBack.running();
    }
};

inline OneShotExpiry::~OneShotExpiry()
{
    if (!delivered) {
        if (auto s = state.lock())
            s->Disarm(gen);
    }
}

} // namespace detail

class OneShotTimer
{
public:
    /// @param thread the thread the callback runs on; nullptr: the thread that
    ///        calls Timer::ProcessTimers()
    explicit OneShotTimer(dmq::IThread* thread = nullptr)
        : m_state(dmq::xmake_shared<detail::OneShotState>())
    {
        // Connected once, while the timer is stopped (Timer's rule for OnExpired)
        m_conn = m_timer.OnExpired.Connect(dmq::MakeDelegate(m_state, &detail::OneShotState::OnTick));
        SetThread(thread);
    }

    ~OneShotTimer() { Stop(); }

    OneShotTimer(const OneShotTimer&) = delete;
    OneShotTimer& operator=(const OneShotTimer&) = delete;

    /// @brief Run the callback on thread from now on (nullptr: the thread that
    ///        calls Timer::ProcessTimers()), for an owner that gets its thread
    ///        after construction. Stops the timer first.
    void SetThread(dmq::IThread* thread)
    {
        dmq::LockGuard<dmq::RecursiveMutex> guard(m_state->callbackLock);
        dmq::LockGuard<dmq::Mutex> tick(m_state->tickLock);
        StopLocked();
        m_state->thread = thread;
    }

    /// @brief Run callback once, timeout from now. If already running, the
    ///        countdown restarts and callback replaces the previous one.
    /// @param timeout how long from now until callback runs
    /// @param callback a synchronous delegate, e.g. MakeDelegate(this, &X::F):
    ///        it runs on the constructor's thread, so it needs no thread of its own
    void Start(dmq::Duration timeout, const dmq::Delegate<void()>& callback)
    {
        // An empty callback is a bug, not "keep the old one". Checked on the
        // delegate itself: a UnicastDelegate holding an empty delegate isn't Empty()
        DMQ_ASSERT_TRUE(!(callback == nullptr));
        dmq::UnicastDelegate<void()> copy;
        copy = callback;
        dmq::LockGuard<dmq::RecursiveMutex> guard(m_state->callbackLock);
        {
            dmq::LockGuard<dmq::Mutex> tick(m_state->tickLock);
            StartLocked(timeout);
        }
        m_state->callback = std::move(copy);
    }

    /// @brief Start, or restart, the countdown with the callback given before.
    ///        Faults (DMQ_ASSERT) if none was.
    void Start(dmq::Duration timeout)
    {
        dmq::LockGuard<dmq::RecursiveMutex> guard(m_state->callbackLock);
        DMQ_ASSERT_TRUE(!m_state->callback.Empty() || m_state->firing);
        dmq::LockGuard<dmq::Mutex> tick(m_state->tickLock);
        StartLocked(timeout);
    }

    /// @brief Cancel: the callback won't run for the current Start(), even if
    ///        the expiry is already queued to the thread.
    void Stop()
    {
        dmq::LockGuard<dmq::RecursiveMutex> guard(m_state->callbackLock);
        dmq::LockGuard<dmq::Mutex> tick(m_state->tickLock);
        StopLocked();
    }

    /// @brief True from Start() until the callback runs, Stop(), or the
    ///        callback's thread drops the expiry. Doesn't wait for a running callback.
    bool IsRunning() const
    {
        dmq::LockGuard<dmq::Mutex> tick(m_state->tickLock);
        return m_state->armed;
    }

private:
    // Under m_state->tickLock, held across the Timer call so another thread's
    // Start()/Stop() can't interleave (lock order: tickLock, then Timer's)
    void StartLocked(dmq::Duration timeout)
    {
        // Before Timer::Start(), whose expiry is then never earlier than it
        const dmq::TimePoint deadline = Timer::GetNow() + timeout;
        // First: it rejects a zero or negative timeout (throws or faults)
        // before any state changes
        m_timer.Start(timeout, /*once=*/true);
        m_state->generation++;
        m_state->armed = true;
        m_state->deadline = deadline;
    }

    void StopLocked()
    {
        m_state->generation++;
        m_state->armed = false;
        m_timer.Stop();
    }

    std::shared_ptr<detail::OneShotState> m_state;
    Timer m_timer;
    dmq::ScopedConnection m_conn;   // declared last: disconnected before the timer goes
};

} // namespace dmq::util

#endif // DMQ_ONE_SHOT_TIMER_H
