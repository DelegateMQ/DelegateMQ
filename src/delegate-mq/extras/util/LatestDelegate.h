#ifndef DMQ_LATEST_DELEGATE_H
#define DMQ_LATEST_DELEGATE_H

/// @file LatestDelegate.h
/// @brief Latest-value-only (coalescing / KEEP_LAST(1)) asynchronous delegate.
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @details
/// `dmq::util::LatestDelegate<void(Arg)>` dispatches values onto a target
/// `dmq::IThread` while bounding its queue footprint to **at most one wake-up
/// message in flight** at any time. If newer values arrive before the target
/// thread runs the pending delivery, they overwrite the single inline
/// `std::optional<ValueT>` slot and increment an overwrite counter rather than
/// piling up stale frames in the thread queue.
///
/// Typical uses:
/// - High-rate sensor/telemetry producer (e.g. 1 kHz) feeding a slower UI,
///   logger, or control task (e.g. 30 Hz): the consumer always receives the
///   freshest value, including the final value after a burst stops.
/// - Replacing `QoS::minSeparation` when dropping the newest sample would leave
///   a subscriber stuck on a stale value (`DataBus` `QoS::coalesce = true`).
///
/// Signature restrictions:
/// - Must be `void(T)` or `void(const T&)` where `T` is copy-constructible.
/// - Raw pointers (`T*`, `const T*`), mutable references (`T&`), and rvalue
///   references (`T&&`) are rejected at compile time: storing a pointer or
///   non-owning reference in a coalescing slot would dangle.
///
/// Cancellation & lifetime:
/// - Destroying, clearing, or reassigning a `LatestDelegate` (including
///   disconnecting a `Signal` connection that owns it) cancels any queued
///   wake-up that the target thread has not started yet. A delivery already
///   executing on the target thread runs to completion.
/// - If the target thread drops the wake-up message (`FullPolicy::DROP` /
///   `FullPolicy::TIMEOUT` or `ExitPolicy::DISCARD`), the wake-up token clears
///   the in-flight flag automatically so subsequent calls recover instead of
///   wedging. Note that the dropped call's value remains parked in the slot
///   with no delivery scheduled until the next call triggers a fresh wake-up
///   (the queue drop itself is reported via the thread's dropped handler and
///   `dmq::SetErrorHandler()`).
///
/// Thread safety:
/// - Safe for concurrent `operator()` calls from multiple producer threads.
/// - Zero atomic read-modify-write operations (protected by `dmq::Mutex`).
///
/// @code
///   // Direct use with a member function (Arg deduced):
///   auto conn = sensor.OnTemp.Connect(
///       dmq::util::MakeLatestDelegate(this, &Display::OnTemp, m_uiThread));
///
///   // Or with a standalone LatestDelegate to read overwrite counts:
///   dmq::util::LatestDelegate<void(float)> latest(
///       dmq::MakeDelegate(this, &Display::OnTemp), m_uiThread);
///   latest(21.0f);
///   latest(22.5f);
///   uint32_t skipped = latest.GetOverwrittenCount();
/// @endcode

#include "delegate-mq/delegate/DelegateAsync.h"
#include "delegate-mq/delegate/UnicastDelegate.h"
#include <cstdint>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>

namespace dmq::util {

namespace detail {

template <typename Arg>
struct LatestState {
    XALLOCATOR
    using ValueT = std::remove_cv_t<std::remove_reference_t<Arg>>;

    dmq::Mutex mutex;
    dmq::UnicastDelegate<void(Arg)> fn;
    std::optional<ValueT> slot;
    bool inFlight = false;
    bool everInvoked = false;
    uint32_t overwritten = 0;
};

/// @brief RAII token carried by the single in-flight wake-up message.
/// If the message is dropped by FullPolicy::DROP / TIMEOUT or discarded by
/// ExitPolicy::DISCARD without InvokeTarget() running, the destructor clears
/// `inFlight` so future invocations can dispatch again.
template <typename Arg>
struct LatestWakeToken {
    XALLOCATOR
    std::weak_ptr<LatestState<Arg>> state;
    bool consumed = false;

    explicit LatestWakeToken(std::weak_ptr<LatestState<Arg>> s)
        : state(std::move(s)) {}

    LatestWakeToken(const LatestWakeToken&) = delete;
    LatestWakeToken& operator=(const LatestWakeToken&) = delete;

    ~LatestWakeToken()
    {
        if (!consumed) {
            if (auto s = state.lock()) {
                dmq::LockGuard<dmq::Mutex> lock(s->mutex);
                s->inFlight = false;
            }
        }
    }
};

/// Clears `inFlight` unless disarmed: covers the gap between setting it and
/// the wake token existing (a throwing allocation would leave it set forever,
/// and no later call would dispatch again)
template <typename Arg>
struct InFlightRollback {
    LatestState<Arg>* state;
    bool armed = true;

    explicit InFlightRollback(LatestState<Arg>* s) : state(s) {}
    InFlightRollback(const InFlightRollback&) = delete;
    InFlightRollback& operator=(const InFlightRollback&) = delete;

    ~InFlightRollback()
    {
        if (armed) {
            dmq::LockGuard<dmq::Mutex> lock(state->mutex);
            state->inFlight = false;
        }
    }
};

} // namespace detail

template <typename Signature>
class LatestDelegate;

/// @brief Latest-value-only (coalescing) asynchronous delegate for `void(Arg)`.
template <typename Arg>
class LatestDelegate<void(Arg)> : public dmq::Delegate<void(Arg)>
{
    XALLOCATOR

    using ValueT   = std::remove_cv_t<std::remove_reference_t<Arg>>;
    using SelfType = LatestDelegate<void(Arg)>;
    using BaseType = dmq::Delegate<void(Arg)>;

    static_assert(!std::is_pointer_v<ValueT>,
                  "LatestDelegate: pointer arguments are not allowed (a stored pointer would dangle)");
    static_assert(!std::is_rvalue_reference_v<Arg>,
                  "LatestDelegate: rvalue reference arguments are not allowed; use void(T) or void(const T&)");
    static_assert(!std::is_lvalue_reference_v<Arg> || std::is_const_v<std::remove_reference_t<Arg>>,
                  "LatestDelegate: non-const reference arguments are not allowed; use void(T) or void(const T&)");
    static_assert(std::is_copy_constructible_v<ValueT>,
                  "LatestDelegate: argument type T must be copy-constructible");

public:
    LatestDelegate() = default;

    /// Construct from a pre-formed Delegate<void(Arg)> (DelegateMember, DelegateFree, etc.).
    LatestDelegate(const dmq::Delegate<void(Arg)>& func, dmq::IThread& thr)
        : m_state(dmq::xmake_shared<detail::LatestState<Arg>>())
        , m_thread(&thr)
    {
        m_state->fn = func;
    }

    /// Construct directly from a UnicastDelegate<void(Arg)> (no std::function wrapping).
    LatestDelegate(dmq::UnicastDelegate<void(Arg)> func, dmq::IThread& thr)
        : m_state(dmq::xmake_shared<detail::LatestState<Arg>>())
        , m_thread(&thr)
    {
        m_state->fn = std::move(func);
    }

    /// Construct from a raw callable (lambda, function pointer, functor).
    template <typename F,
              typename = std::enable_if_t<
                  (!std::is_class_v<std::decay_t<F>> ||
                   !std::is_base_of_v<dmq::Delegate<void(Arg)>, std::decay_t<F>>) &&
                  !std::is_same_v<std::decay_t<F>, dmq::UnicastDelegate<void(Arg)>>>>
    LatestDelegate(F&& func, dmq::IThread& thr)
        : m_state(dmq::xmake_shared<detail::LatestState<Arg>>())
        , m_thread(&thr)
    {
        using DecayedFn = std::decay_t<F>;
        if constexpr (!std::is_class_v<DecayedFn> && std::is_convertible_v<DecayedFn, void (*)(Arg)>) {
            m_state->fn = dmq::DelegateFree<void(Arg)>(func);
        } else {
            dmq::DelegateFunction<void(Arg)> fn(std::forward<F>(func));
            DMQ_SET_CALLABLE_TYPE(fn, F, void(Arg));
            m_state->fn = std::move(fn);
        }
    }

    /// Copy creates independent coalescing state so destroying either copy
    /// cancels only its own queued wake-up.
    LatestDelegate(const LatestDelegate& rhs)
        : m_thread(rhs.m_thread)
    {
        if (rhs.m_state) {
            m_state = dmq::xmake_shared<detail::LatestState<Arg>>();
            m_state->fn = rhs.m_state->fn;
        }
    }

    LatestDelegate& operator=(const LatestDelegate& rhs)
    {
        if (this != &rhs) {
            Clear();
            m_thread = rhs.m_thread;
            if (rhs.m_state) {
                m_state = dmq::xmake_shared<detail::LatestState<Arg>>();
                m_state->fn = rhs.m_state->fn;
            }
        }
        return *this;
    }

    LatestDelegate(LatestDelegate&& rhs) noexcept
        : m_state(std::move(rhs.m_state))
        , m_thread(rhs.m_thread)
    {
        rhs.m_thread = nullptr;
    }

    LatestDelegate& operator=(LatestDelegate&& rhs) noexcept
    {
        if (this != &rhs) {
            m_state = std::move(rhs.m_state);
            m_thread = rhs.m_thread;
            rhs.m_thread = nullptr;
        }
        return *this;
    }

    ~LatestDelegate() override = default;

    /// Store `arg` in the latest-value slot and dispatch a single wake-up to
    /// the target thread if one is not already in flight. Safe to call from
    /// multiple producer threads concurrently.
    void operator()(Arg arg) override
    {
        if (!m_state || !m_thread || m_state->fn.Empty())
            return;

        bool needDispatch = false;
        {
            dmq::LockGuard<dmq::Mutex> lock(m_state->mutex);
            m_state->everInvoked = true;
            if (m_state->slot.has_value())
                ++m_state->overwritten;
            m_state->slot.emplace(arg);
            if (!m_state->inFlight) {
                m_state->inFlight = true;
                needDispatch = true;
            }
        }

        if (needDispatch) {
            detail::InFlightRollback<Arg> rollback(m_state.get());
            auto token = dmq::xmake_shared<detail::LatestWakeToken<Arg>>(m_state);
            rollback.armed = false;     // the token clears inFlight from here on
            using DispatchDel = dmq::DelegateFreeAsync<void(std::shared_ptr<detail::LatestWakeToken<Arg>>)>;
            DispatchDel(&SelfType::InvokeTarget, *m_thread)(std::move(token));
        }
    }

    /// Deliver `arg` ONLY if no value has ever been submitted to this delegate
    /// yet (slot empty, not in flight, and `operator()` has not been called).
    /// Used for initial Last Value Cache (LVC) delivery in `DataBus::SubscribeLatest`
    /// so a stale cached snapshot can never overwrite or rewind a fresher live
    /// publish that arrived immediately after connecting.
    /// @return true if `arg` was accepted and dispatched; false if skipped.
    bool DeliverIfEmpty(Arg arg)
    {
        if (!m_state || !m_thread || m_state->fn.Empty())
            return false;

        bool needDispatch = false;
        {
            dmq::LockGuard<dmq::Mutex> lock(m_state->mutex);
            if (m_state->everInvoked || m_state->slot.has_value() || m_state->inFlight)
                return false;
            m_state->everInvoked = true;
            m_state->slot.emplace(arg);
            m_state->inFlight = true;
            needDispatch = true;
        }

        if (needDispatch) {
            detail::InFlightRollback<Arg> rollback(m_state.get());
            auto token = dmq::xmake_shared<detail::LatestWakeToken<Arg>>(m_state);
            rollback.armed = false;     // the token clears inFlight from here on
            using DispatchDel = dmq::DelegateFreeAsync<void(std::shared_ptr<detail::LatestWakeToken<Arg>>)>;
            DispatchDel(&SelfType::InvokeTarget, *m_thread)(std::move(token));
        }
        return true;
    }

    DMQ_DELEGATE_CAST_TO(SelfType, BaseType)

    SelfType* Clone() const override
    {
        return new(std::nothrow) SelfType(*this);
    }

    bool Equal(const dmq::DelegateBase& rhs) const override
    {
        auto derived = dmq::DelegateCast<SelfType>(rhs);
        if (!derived) return false;
        if (Empty() && derived->Empty()) return true;
        if (Empty() || derived->Empty()) return false;
        if (!m_state->fn.GetDelegate() || !derived->m_state->fn.GetDelegate()) return false;
        return m_thread == derived->m_thread &&
               m_state->fn.GetDelegate()->Equal(*derived->m_state->fn.GetDelegate());
    }

    using dmq::DelegateBase::operator==;
    using dmq::DelegateBase::operator!=;
    bool operator==(std::nullptr_t) const noexcept override { return Empty(); }
    bool operator!=(std::nullptr_t) const noexcept override { return !Empty(); }

    bool Empty() const noexcept { return !m_state || !m_thread || m_state->fn.Empty(); }

    /// Empties the delegate and cancels any queued wake-up that has not started.
    void Clear() noexcept
    {
        m_state.reset();
        m_thread = nullptr;
    }

    void operator=(std::nullptr_t) noexcept { Clear(); }

    /// Number of undelivered values overwritten by newer ones since creation
    /// or the last ResetOverwrittenCount().
    uint32_t GetOverwrittenCount() const
    {
        if (!m_state) return 0;
        dmq::LockGuard<dmq::Mutex> lock(m_state->mutex);
        return m_state->overwritten;
    }

    /// Reset the overwrite counter to 0.
    void ResetOverwrittenCount()
    {
        if (!m_state) return;
        dmq::LockGuard<dmq::Mutex> lock(m_state->mutex);
        m_state->overwritten = 0;
    }

    /// True if a wake-up message is currently queued on the target thread.
    bool IsInFlight() const
    {
        if (!m_state) return false;
        dmq::LockGuard<dmq::Mutex> lock(m_state->mutex);
        return m_state->inFlight;
    }

    /// True if a newer value is waiting in the slot to be delivered.
    bool HasPendingValue() const
    {
        if (!m_state) return false;
        dmq::LockGuard<dmq::Mutex> lock(m_state->mutex);
        return m_state->slot.has_value();
    }

private:
    static void InvokeTarget(std::shared_ptr<detail::LatestWakeToken<Arg>> token)
    {
        if (!token)
            return;
        auto state = token->state.lock();
        if (!state)
            return;

        std::optional<ValueT> val;
        {
            dmq::LockGuard<dmq::Mutex> lock(state->mutex);
            token->consumed = true;
            if (state->slot.has_value()) {
                if constexpr (std::is_move_constructible_v<ValueT>)
                    val.emplace(std::move(*state->slot));
                else
                    val.emplace(*state->slot);
                state->slot.reset();
            }
            state->inFlight = false;
        }

        if (val.has_value() && !state->fn.Empty())
            state->fn(*val);
    }

    std::shared_ptr<detail::LatestState<Arg>> m_state;
    dmq::IThread* m_thread = nullptr;
};

/// @brief Create a latest-value coalescing delegate for a free or static function.
template <typename Arg>
LatestDelegate<void(Arg)> MakeLatestDelegate(void(*func)(Arg), dmq::IThread& thr)
{
    return LatestDelegate<void(Arg)>(func, thr);
}

/// @brief Create a latest-value coalescing delegate from a pre-formed Delegate<void(Arg)>.
template <typename Arg>
LatestDelegate<void(Arg)> MakeLatestDelegate(const dmq::Delegate<void(Arg)>& func, dmq::IThread& thr)
{
    return LatestDelegate<void(Arg)>(func, thr);
}

/// @brief Create a latest-value coalescing delegate for a non-const member function.
template <typename TClass, typename Arg>
LatestDelegate<void(Arg)> MakeLatestDelegate(TClass* obj, void (TClass::*method)(Arg), dmq::IThread& thr)
{
    return LatestDelegate<void(Arg)>(dmq::MakeDelegate(obj, method), thr);
}

/// @brief Create a latest-value coalescing delegate for a const member function.
template <typename TClass, typename Arg>
LatestDelegate<void(Arg)> MakeLatestDelegate(const TClass* obj, void (TClass::*method)(Arg) const, dmq::IThread& thr)
{
    return LatestDelegate<void(Arg)>(dmq::MakeDelegate(obj, method), thr);
}

/// @brief Create a latest-value coalescing delegate for a non-const member function (shared_ptr owner).
template <typename TClass, typename Arg>
LatestDelegate<void(Arg)> MakeLatestDelegate(std::shared_ptr<TClass> obj, void (TClass::*method)(Arg), dmq::IThread& thr)
{
    return LatestDelegate<void(Arg)>(dmq::MakeDelegate(std::move(obj), method), thr);
}

/// @brief Create a latest-value coalescing delegate for a const member function (shared_ptr owner).
template <typename TClass, typename Arg>
LatestDelegate<void(Arg)> MakeLatestDelegate(std::shared_ptr<TClass> obj, void (TClass::*method)(Arg) const, dmq::IThread& thr)
{
    return LatestDelegate<void(Arg)>(dmq::MakeDelegate(std::move(obj), method), thr);
}

/// @brief Create a latest-value coalescing delegate for a lambda or functor (specify Arg explicitly).
/// @code
///   auto d = dmq::util::MakeLatestDelegate<int>([](int v) { ... }, workerThread);
/// @endcode
template <typename Arg, typename F>
LatestDelegate<void(Arg)> MakeLatestDelegate(F&& func, dmq::IThread& thr)
{
    return LatestDelegate<void(Arg)>(std::forward<F>(func), thr);
}

} // namespace dmq::util

#endif // DMQ_LATEST_DELEGATE_H
