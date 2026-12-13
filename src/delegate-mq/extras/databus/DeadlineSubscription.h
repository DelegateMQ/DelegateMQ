#ifndef DMQ_DEADLINE_SUBSCRIPTION_H
#define DMQ_DEADLINE_SUBSCRIPTION_H

/// @file DeadlineSubscription.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2025.
///
/// @brief RAII helper that combines a DataBus subscription with a deadline timer.
///
/// @details
/// `DeadlineSubscription<T>` monitors a DataBus topic and fires a user callback
/// if no message arrives within a configurable deadline window. It is built
/// entirely from existing DelegateMQ primitives — `DataBus::Subscribe`, `Timer`,
/// and `ScopedConnection` — and adds no library-internal mechanism.
///
/// **How it works:**
/// A `Timer` is started at construction time. Every incoming message resets the
/// timer. If the timer fires before the next message arrives, the `onMissed`
/// callback is invoked, and again every `deadline` for as long as the topic
/// stays silent. Both the data handler and the deadline callback are
/// dispatched to the same optional worker thread.
///
/// **Lifetime:**
/// The object is non-copyable and non-movable. All resources — the DataBus
/// connection, the timer expiry connection, and the timer itself — are released
/// automatically when the object is destroyed: the DataBus connection first,
/// then the timer is stopped before its expiry connection is removed (on bare
/// metal with `Timer::ProcessTimers()` in an interrupt, `Timer.h` requires a
/// timer stopped before its `OnExpired` subscribers change).
///
/// When a `thread` argument is supplied, stop or join that thread before
/// destroying this object. `ScopedConnection` prevents new callbacks from being
/// queued, but any callback already waiting in the thread's message queue will
/// still execute and will access members of this object. This is the same rule
/// that applies to any async delegate that captures a raw pointer.
///
/// **`Timer::ProcessTimers()` requirement:**
/// The deadline timer fires only when `Timer::ProcessTimers()` is called. On
/// platforms with a running `Thread`, this is typically driven by the thread's
/// internal timer. On bare-metal targets, call `ProcessTimers()` from the main
/// super-loop or a SysTick handler. If `ProcessTimers()` is not called, the
/// deadline callback silently never fires.
///
/// **`onMissed` callback context:**
/// - With a `thread` argument: the callback is dispatched asynchronously to
///   that thread, matching the delivery context of the data handler.
/// - Without a `thread` argument: the callback fires synchronously on whatever
///   thread calls `Timer::ProcessTimers()`. On bare-metal this may be an ISR —
///   keep the callback short and non-blocking.
///
/// **Usage:**
/// @code
/// dmq::databus::DeadlineSubscription<SensorData> m_watch{
///     "sensor/temp",
///     std::chrono::milliseconds(500),
///     [](const SensorData& d) { /* handle data */ },
///     []()                    { /* deadline missed — sensor silent */ },
///     &m_workerThread
/// };
/// @endcode

#include "DataBus.h"
#include "delegate-mq/extras/util/Timer.h"
#if defined(DMQ_HAS_THREADING)
    #include "delegate-mq/extras/util/TimerDelegate.h"  // the thread overload; not on bare metal
#endif
#include "delegate-mq/delegate/UnicastDelegate.h"
#include <string>

namespace dmq::databus {

template <typename T>
class DeadlineSubscription {
    XALLOCATOR
public:
    /// Construct a deadline-monitored DataBus subscription.
    ///
    /// @param topic     DataBus topic to subscribe to.
    /// @param deadline  Maximum allowed interval between deliveries. Must be > 0.
    /// @param handler   Called on each data delivery. Accepts any callable (lambda,
    ///                  function pointer, member delegate, UnicastDelegate).
    /// @param onMissed  Called when no delivery arrives within the deadline window.
    ///                  Accepts any callable with signature void().
    /// @param thread    Optional worker thread for both callbacks. If nullptr,
    ///                  handler fires on the publisher's thread and onMissed fires
    ///                  on the Timer::ProcessTimers() thread.
    template <typename H, typename M>
    DeadlineSubscription(
        const dmq::xstring& topic,
        dmq::Duration deadline,
        H&& handler,
        M&& onMissed,
        dmq::IThread* thread = nullptr)
        : m_deadline(deadline)
    {
        if constexpr (detail::IsDelegateOf<void(const T&), H>)
            m_handler = std::forward<H>(handler);
        else
            m_handler = dmq::DelegateFunction<void(const T&)>(std::forward<H>(handler));

        if constexpr (detail::IsDelegateOf<void(), M>)
            m_onMissed = std::forward<M>(onMissed);
        else
            m_onMissed = dmq::DelegateFunction<void()>(std::forward<M>(onMissed));

        // Connect onMissed to the timer expiry signal, dispatching to thread if provided
#if defined(DMQ_HAS_THREADING)
        if (thread) {
            m_timerConn = m_timer.OnExpired.Connect(
                dmq::util::MakeTimerDelegate(this, &DeadlineSubscription::OnTimerExpired, *thread));
        } else
#else
        // Bare metal: no thread to dispatch to (onMissed runs where
        // Timer::ProcessTimers() runs, e.g. the tick interrupt)
        DMQ_ASSERT_TRUE(thread == nullptr);
#endif
        {
            m_timerConn = m_timer.OnExpired.Connect(
                dmq::MakeDelegate(this, &DeadlineSubscription::OnTimerExpired));
        }

        // Arm the timer immediately. It fires if no delivery arrives within deadline.
        m_timer.Start(m_deadline, false);

        // Subscribe and reset the timer on every delivery
        m_conn = DataBus::Subscribe<T>(topic, dmq::MakeDelegate(this, &DeadlineSubscription::OnDataReceived), thread);
    }

    /// The data connection first (no more timer resets), then the timer is
    /// stopped before its expiry connection is removed: with
    /// Timer::ProcessTimers() in an interrupt (bare metal), a running timer's
    /// OnExpired list must not change (Timer.h)
    ~DeadlineSubscription() {
        m_conn.Disconnect();
        m_timer.Stop();
        m_timerConn.Disconnect();
    }

    DeadlineSubscription(const DeadlineSubscription&) = delete;
    DeadlineSubscription& operator=(const DeadlineSubscription&) = delete;
    DeadlineSubscription(DeadlineSubscription&&) = delete;
    DeadlineSubscription& operator=(DeadlineSubscription&&) = delete;

private:
    void OnDataReceived(const T& data) {
        m_timer.Start(m_deadline, false); // reset deadline window
        m_handler(data);
    }

    void OnTimerExpired() {
        m_onMissed();
    }

    // The destructor disconnects m_conn, stops m_timer and disconnects
    // m_timerConn in that order; m_timer then destructs (removed from the
    // global timer list).
    dmq::Duration m_deadline;
    dmq::UnicastDelegate<void(const T&)> m_handler;
    dmq::UnicastDelegate<void()> m_onMissed;
    dmq::util::Timer m_timer;
    dmq::ScopedConnection m_timerConn;
    dmq::ScopedConnection m_conn;
};

} // namespace dmq::databus


#endif // DMQ_DEADLINE_SUBSCRIPTION_H
