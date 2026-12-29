#ifndef DMQ_REPLY_TO_CALLER_H
#define DMQ_REPLY_TO_CALLER_H

/// @file ReplyToCaller.h
/// @brief Non-blocking C++17 cross-thread request/response and reply-to-caller continuations.
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @details
/// `dmq::util::ReplyToCaller<void(Args...)>`, `dmq::util::ReplyScope`, and
/// `dmq::util::AsyncRequest()` provide non-blocking cross-thread request/response
/// in strict C++17 with **no C++20 coroutines and no coroutine heap frames**.
///
/// ### Two Complementary Patterns
///
/// 1. **Service-side continuation (`ReplyToCaller` + `ReplyScope`)**:
///    An asynchronous service accepts a `ReplyToCaller<void(Args...)>` callback
///    with no thread parameter. When constructed on a caller's `dmq::IThread`,
///    `ReplyToCaller` automatically captures `dmq::ThisThread::GetCurrent()`.
///    Later, when the worker invokes `reply(args...)`, the callback automatically
///    bounces back onto the caller's thread (or runs inline if the caller was
///    not an `IThread`, such as `main()`, or is already on that thread).
///    An explicit `dmq::IThread&` overload is also provided for callers on
///    non-`IThread` threads that want replies routed to a specific worker.
///
/// @code
/// // Service API (takes no caller thread):
/// void PrimeService::IsPrimeAsync(int n, dmq::util::ReplyToCaller<void(int, bool)> reply) {
///     dmq::MakeDelegate(this, &PrimeService::ComputePrime, m_thread)
///         .AsyncInvoke(n, std::move(reply));
/// }
/// void PrimeService::ComputePrime(int n, dmq::util::ReplyToCaller<void(int, bool)> reply) {
///     reply(n, IsPrime(n));  // automatically bounces back to caller's IThread
/// }
///
/// // Caller (on UiThread): ReplyScope cancels pending replies on destruction.
/// class UiPanel {
///     dmq::util::ReplyScope m_replies;
/// public:
///     void Check(int n) {
///         m_service.IsPrimeAsync(n, m_replies.MakeReply(this, &UiPanel::OnPrime));
///     }
///     void OnPrime(int n, bool isPrime) { /* runs on UiThread, no locks needed */ }
/// };
/// @endcode
///
/// 2. **One-line non-blocking cross-thread request (`AsyncRequest`)**:
///    The non-blocking counterpart to `dmq::util::AsyncInvoke()`. Dispatches
///    work onto `targetThread` and delivers the return value (or void completion)
///    back to `reply` on the caller's thread without blocking the caller:
///
/// @code
/// dmq::util::AsyncRequest(
///     &mathSvc, &MathService::Compute, workerThread,
///     m_replies.MakeReply(this, &UiPanel::OnResult),
///     arg1, arg2);
/// @endcode
///
/// ### Lifetime & Cancellation
/// - `ReplyScope` is a single RAII member (analogous to `dmq::ScopedConnection`
///   for pending replies). Calling `CancelAll()` or destroying the `ReplyScope`
///   invalidates every outstanding `ReplyToCaller` issued from it and waits for
///   any callbacks or cross-thread dispatches currently executing on other
///   threads to finish before returning.
/// - Destroy or call `CancelAll()` on `ReplyScope` *before* stopping/destroying
///   the caller's `IThread`: because cross-thread dispatches are tracked as
///   in-flight under `ReplyScope`, once `CancelAll()` / `~ReplyScope()` returns
///   no reply is touching or will ever touch the caller's `IThread`.
/// - Cancelled replies are counted via `ReplyScope::GetCancelledCount()`.
///   Requests whose `std::shared_ptr` work target expired (or whose work
///   delegate was empty) log via `DMQ_LOG_WRN` and increment
///   `ReplyScope::GetAbandonedCount()`.
/// - `MakeReplyToCaller(std::shared_ptr<T>, &T::Method)` uses weak-pointer
///   tracking (`DelegateMemberSp`) when no `ReplyScope` is used.
///
/// ### Signature, Allocation & Embedded Discipline
/// - Raw pointers (`T*`, `const T*`) and non-const references (`T&`, `T&&`) are
///   rejected at compile time in `ReplyToCaller<void(Args...)>`: pass values,
///   `const T&`, or `std::shared_ptr<T>`.
/// - Library internals use plain function pointers and `UnicastDelegate` (no
///   capturing lambdas and no `std::function` internally), zero atomic RMWs
///   (Cortex-M0 safe), and are `-fno-exceptions -fno-rtti` and `DMQ_ALLOCATOR`
///   compatible. Member and free-function overloads of `MakeReplyToCaller`,
///   `ReplyScope::MakeReply`, and `AsyncRequest` avoid `std::function`
///   completely; the convenience lambda overloads delegate through
///   `dmq::MakeDelegate(lambda)` (`DelegateFunction` / `std::function`), which
///   may heap-allocate captures larger than `std::function`'s small-buffer
///   optimization.
/// - Each cross-thread reply clones the bound `UnicastDelegate` alongside the
///   async message (from the fixed-block allocator under `DMQ_ALLOCATOR`, or
///   heap otherwise). This fits request/response rates well; for high-rate
///   telemetry/streaming, prefer `LatestDelegate` or a persistent `DelegateAsync`.

#include "delegate-mq/delegate/DelegateAsync.h"
#include "delegate-mq/delegate/UnicastDelegate.h"
#include "delegate-mq/port/os/common/HangGuard.h"
#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <type_traits>
#include <utility>

#if !defined(DMQ_HAS_THREADING)
    #error "ReplyToCaller dispatches across threads: it needs a thread port (DMQ_THREAD_*)"
#endif

namespace dmq::util {

template <typename Signature>
class ReplyToCaller;

class ReplyScope;

namespace detail {

/// @brief Per-thread in-flight entry for ReplyScopeState, keyed by
///        `dmq::ThisThread::CurrentKey()` so every OS thread / RTOS task
///        (including `main()`, plain `std::thread`, and non-DelegateMQ RTOS
///        tasks) is tracked independently.
struct ReplyThreadSlot {
    uintptr_t threadKey = 0;
    uint32_t count = 0;
};

/// @brief Shared cancellation/lifetime state owned by one ReplyScope.
struct ReplyScopeState {
    XALLOCATOR
    dmq::Mutex mutex;
    bool alive = true;
    uint32_t generation = 0;
    uint32_t totalInFlight = 0;
    uint32_t totalLeft = 0;     // calls that finished (wraps): WaitIdle()'s progress
    uint32_t cancelled = 0;
    uint32_t abandoned = 0;
    std::array<ReplyThreadSlot, dmq::REPLY_SCOPE_MAX_THREADS> activeThreads{};

    void EnterLocked(uintptr_t key)
    {
        ++totalInFlight;
        ReplyThreadSlot* freeSlot = nullptr;
        for (auto& s : activeThreads) {
            if (s.count > 0 && s.threadKey == key) {
                ++s.count;
                return;
            }
            if (s.count == 0 && freeSlot == nullptr)
                freeSlot = &s;
        }
        // More than DMQ_REPLY_SCOPE_MAX_THREADS distinct threads active on one scope at once.
        DMQ_ASSERT_TRUE(freeSlot != nullptr);
        freeSlot->threadKey = key;
        freeSlot->count = 1;
    }

    void LeaveLocked(uintptr_t key)
    {
        --totalInFlight;
        ++totalLeft;
        for (auto& s : activeThreads) {
            if (s.count > 0 && s.threadKey == key) {
                --s.count;
                if (s.count == 0)
                    s.threadKey = 0;
                return;
            }
        }
        DMQ_ASSERT();
    }

    uint32_t CountForLocked(uintptr_t key) const
    {
        for (const auto& s : activeThreads) {
            if (s.count > 0 && s.threadKey == key)
                return s.count;
        }
        return 0;
    }
};

struct ScopeInFlightGuard {
    ReplyScopeState* state = nullptr;
    uintptr_t threadKey = 0;

    ScopeInFlightGuard(ReplyScopeState* s, uintptr_t key) noexcept
        : state(s), threadKey(key) {}

    ScopeInFlightGuard(const ScopeInFlightGuard&) = delete;
    ScopeInFlightGuard& operator=(const ScopeInFlightGuard&) = delete;

    ~ScopeInFlightGuard()
    {
        if (state != nullptr) {
            dmq::LockGuard<dmq::Mutex> lock(state->mutex);
            state->LeaveLocked(threadKey);
        }
    }
};

struct ReplyAccess {
    template <typename Sig>
    static bool TrySkipIfCancelled(const ReplyToCaller<Sig>& reply)
    {
        return reply.TrySkipIfCancelled();
    }

    template <typename Sig>
    static void MarkAbandoned(const ReplyToCaller<Sig>& reply)
    {
        reply.MarkAbandoned();
    }
};

template <typename T>
struct IsUnicastDelegate : std::false_type {};

template <typename Sig>
struct IsUnicastDelegate<dmq::UnicastDelegate<Sig>> : std::true_type {};

template <typename T>
struct IsReplyToCaller : std::false_type {};

template <typename Sig>
struct IsReplyToCaller<ReplyToCaller<Sig>> : std::true_type {};

template <typename F>
inline constexpr bool IsReplyCallableV =
    dmq::trait::is_callable<F>::value &&
    !std::is_base_of_v<dmq::DelegateBase, std::decay_t<F>> &&
    !IsUnicastDelegate<std::decay_t<F>>::value &&
    !IsReplyToCaller<std::decay_t<F>>::value;

} // namespace detail

/// @brief Non-blocking continuation that delivers a reply back onto the
///        capturing caller's `dmq::IThread` (or inline if called from a
///        non-`IThread` context such as `main()`).
/// @tparam Args Reply callback parameter types (`void(Args...)`).
template <typename... Args>
class ReplyToCaller<void(Args...)>
{
    static_assert((!std::is_pointer_v<std::remove_reference_t<Args>> && ...),
                  "ReplyToCaller: raw pointer arguments are disallowed (pass values, const T&, or std::shared_ptr)");
    static_assert(((!std::is_rvalue_reference_v<Args> &&
                    (!std::is_lvalue_reference_v<Args> || std::is_const_v<std::remove_reference_t<Args>>)) && ...),
                  "ReplyToCaller: non-const reference arguments are disallowed (pass values or const T&)");

public:
    using Callback = dmq::UnicastDelegate<void(Args...)>;

    ReplyToCaller() = default;

    /// @brief Construct from a delegate, capturing the current thread via
    ///        `dmq::ThisThread::GetCurrent()`.
    explicit ReplyToCaller(Callback callback)
        : m_callback(std::move(callback))
        , m_callerThread(dmq::ThisThread::GetCurrent())
    {
    }

    /// @brief Construct from a delegate with an explicit reply thread.
    ReplyToCaller(Callback callback, dmq::IThread& replyThread)
        : m_callback(std::move(callback))
        , m_callerThread(&replyThread)
    {
    }

    /// @brief Construct from any `dmq::Delegate<void(Args...)>`, capturing the
    ///        current thread via `dmq::ThisThread::GetCurrent()`.
    explicit ReplyToCaller(const dmq::Delegate<void(Args...)>& callback)
        : m_callback(callback)
        , m_callerThread(dmq::ThisThread::GetCurrent())
    {
    }

    /// @brief Construct from any `dmq::Delegate<void(Args...)>` with an explicit
    ///        reply thread.
    ReplyToCaller(const dmq::Delegate<void(Args...)>& callback, dmq::IThread& replyThread)
        : m_callback(callback)
        , m_callerThread(&replyThread)
    {
    }

    ReplyToCaller(const ReplyToCaller&) = default;
    ReplyToCaller(ReplyToCaller&&) noexcept = default;
    ReplyToCaller& operator=(const ReplyToCaller&) = default;
    ReplyToCaller& operator=(ReplyToCaller&&) noexcept = default;
    ~ReplyToCaller() = default;

    /// @brief True if a callback is bound (does not check scope cancellation).
    bool Empty() const noexcept { return !static_cast<bool>(m_callback); }
    explicit operator bool() const noexcept { return !Empty(); }

    /// @brief True if this reply is bound to a ReplyScope that has been
    ///        cancelled or destroyed.
    bool IsCancelled() const
    {
        if (!m_scoped)
            return false;
        auto scope = m_scope.lock();
        if (!scope)
            return true;
        dmq::LockGuard<dmq::Mutex> lock(scope->mutex);
        return !scope->alive || scope->generation != m_generation;
    }

    /// @brief Captured caller thread (`nullptr` if constructed outside an IThread).
    dmq::IThread* GetCallerThread() const noexcept { return m_callerThread; }

    /// @brief Dispatch priority used when bouncing back onto the caller thread.
    dmq::Priority GetPriority() const noexcept { return m_priority; }
    void SetPriority(dmq::Priority priority) noexcept { m_priority = priority; }

    /// @brief Deliver the reply back to the caller's thread (or inline if already
    ///        on that thread or if `GetCallerThread() == nullptr`).
    /// @return true if delivered inline or queued to the caller thread (that
    ///         thread can still reject it, e.g. queue full or stopped: it reports
    ///         that itself, THREAD/QUEUE_DROPPED, and the scope's counters don't
    ///         see it); false if empty or its `ReplyScope` was cancelled/destroyed.
    bool operator()(Args... args) const
    {
        if (!m_callback)
            return false;

        // Check the scope and mark this delivery in-flight BEFORE touching
        // m_callerThread: once the scope is cancelled or destroyed, the caller
        // may already have destroyed its thread. In-flight, CancelAll() and
        // ~ReplyScope() wait for this call (inline or the queued dispatch) to
        // finish before the caller can stop or destroy m_callerThread.
        std::shared_ptr<detail::ReplyScopeState> scope;
        uintptr_t curKey = 0;
        if (m_scoped) {
            scope = m_scope.lock();
            if (!scope)
                return false;
            curKey = dmq::ThisThread::CurrentKey();
            dmq::LockGuard<dmq::Mutex> lock(scope->mutex);
            if (!scope->alive || scope->generation != m_generation) {
                ++scope->cancelled;
                return false;
            }
            scope->EnterLocked(curKey);
        }

        detail::ScopeInFlightGuard dispatchGuard(scope.get(), curKey);

        // Already on the caller thread, or caller was not an IThread (e.g. main()):
        // run inline without an extra hop (the scope was checked above).
        if (m_callerThread == nullptr || m_callerThread->IsCurrentThread()) {
            m_callback(std::forward<Args>(args)...);
            return true;
        }

        // Bounce back onto the caller's IThread via a plain function pointer async
        // delegate (zero capturing lambda, zero std::function).
        auto d = dmq::MakeDelegate(&ReplyToCaller::DeliverOnThread, *m_callerThread);
        d.SetPriority(m_priority);
        d.AsyncInvoke(m_callback, m_scope, m_generation, m_scoped, std::forward<Args>(args)...);
        return true;
    }

    /// @brief Clear the bound callback and scope reference.
    void Clear() noexcept
    {
        m_callback.Clear();
        m_callerThread = nullptr;
        m_scope.reset();
        m_generation = 0;
        m_scoped = false;
    }

private:
    friend class ReplyScope;
    friend struct detail::ReplyAccess;

    ReplyToCaller(Callback callback, dmq::IThread* callerThread,
                  std::weak_ptr<detail::ReplyScopeState> scope, uint32_t generation)
        : m_callback(std::move(callback))
        , m_callerThread(callerThread)
        , m_scope(std::move(scope))
        , m_generation(generation)
        , m_scoped(true)
    {
    }

    /// @brief Check cancellation before running work in AsyncRequest(),
    ///        incrementing the scope's cancelled counter once if skipped.
    bool TrySkipIfCancelled() const
    {
        if (!m_scoped)
            return false;
        auto scope = m_scope.lock();
        if (!scope)
            return true;
        dmq::LockGuard<dmq::Mutex> lock(scope->mutex);
        if (!scope->alive || scope->generation != m_generation) {
            ++scope->cancelled;
            return true;
        }
        return false;
    }

    /// @brief Record an abandoned request (expired shared_ptr work target or
    ///        empty work delegate) on the owning ReplyScope, if any.
    void MarkAbandoned() const
    {
        if (!m_scoped)
            return;
        if (auto scope = m_scope.lock()) {
            dmq::LockGuard<dmq::Mutex> lock(scope->mutex);
            ++scope->abandoned;
        }
    }

    static void DeliverOnThread(Callback cb,
                                std::weak_ptr<detail::ReplyScopeState> weakScope,
                                uint32_t gen,
                                bool scoped,
                                std::decay_t<Args>... args)
    {
        // forward: moves the by-value copies, still binds a T& parameter
        (void)DeliverImpl(cb, weakScope, gen, scoped, std::forward<Args>(args)...);
    }

    static bool DeliverImpl(const Callback& cb,
                            const std::weak_ptr<detail::ReplyScopeState>& weakScope,
                            uint32_t gen,
                            bool scoped,
                            Args... args)
    {
        if (!cb)
            return false;

        if (!scoped) {
            cb(std::forward<Args>(args)...);
            return true;
        }

        auto scope = weakScope.lock();
        if (!scope)
            return false;

        uintptr_t curKey = dmq::ThisThread::CurrentKey();
        {
            dmq::LockGuard<dmq::Mutex> lock(scope->mutex);
            if (!scope->alive || scope->generation != gen) {
                ++scope->cancelled;
                return false;
            }
            scope->EnterLocked(curKey);
        }

        detail::ScopeInFlightGuard guard(scope.get(), curKey);
        cb(std::forward<Args>(args)...);
        return true;
    }

    Callback m_callback;
    dmq::IThread* m_callerThread = nullptr;
    std::weak_ptr<detail::ReplyScopeState> m_scope;
    uint32_t m_generation = 0;
    dmq::Priority m_priority = dmq::Priority::NORMAL;
    bool m_scoped = false;
};

// -----------------------------------------------------------------------------
// Unscoped factory helpers: MakeReplyToCaller(...)
// -----------------------------------------------------------------------------

/// @brief Wrap a raw member function as a ReplyToCaller capturing the current thread.
template <typename TClass, typename... Args>
ReplyToCaller<void(Args...)> MakeReplyToCaller(TClass* obj, void (TClass::*func)(Args...))
{
    return ReplyToCaller<void(Args...)>(dmq::MakeDelegate(obj, func));
}

template <typename TClass, typename... Args>
ReplyToCaller<void(Args...)> MakeReplyToCaller(const TClass* obj, void (TClass::*func)(Args...) const)
{
    return ReplyToCaller<void(Args...)>(dmq::MakeDelegate(obj, func));
}

/// @brief Wrap a raw member function as a ReplyToCaller targeting an explicit reply thread.
template <typename TClass, typename... Args>
ReplyToCaller<void(Args...)> MakeReplyToCaller(TClass* obj, void (TClass::*func)(Args...), dmq::IThread& replyThread)
{
    return ReplyToCaller<void(Args...)>(dmq::MakeDelegate(obj, func), replyThread);
}

template <typename TClass, typename... Args>
ReplyToCaller<void(Args...)> MakeReplyToCaller(const TClass* obj, void (TClass::*func)(Args...) const, dmq::IThread& replyThread)
{
    return ReplyToCaller<void(Args...)>(dmq::MakeDelegate(obj, func), replyThread);
}

/// @brief Wrap a shared_ptr member function (weak-tracked via DelegateMemberSp),
///        capturing the current thread.
/// @note If the target `shared_ptr` expires before the reply runs on the caller
///       thread, `DelegateMemberSp` skips invoking the method without a callback.
template <typename TClass, typename... Args>
ReplyToCaller<void(Args...)> MakeReplyToCaller(std::shared_ptr<TClass> obj, void (TClass::*func)(Args...))
{
    return ReplyToCaller<void(Args...)>(dmq::MakeDelegate(std::move(obj), func));
}

template <typename TClass, typename... Args>
ReplyToCaller<void(Args...)> MakeReplyToCaller(std::shared_ptr<TClass> obj, void (TClass::*func)(Args...) const)
{
    return ReplyToCaller<void(Args...)>(dmq::MakeDelegate(std::move(obj), func));
}

/// @brief Wrap a shared_ptr member function targeting an explicit reply thread.
template <typename TClass, typename... Args>
ReplyToCaller<void(Args...)> MakeReplyToCaller(std::shared_ptr<TClass> obj, void (TClass::*func)(Args...), dmq::IThread& replyThread)
{
    return ReplyToCaller<void(Args...)>(dmq::MakeDelegate(std::move(obj), func), replyThread);
}

template <typename TClass, typename... Args>
ReplyToCaller<void(Args...)> MakeReplyToCaller(std::shared_ptr<TClass> obj, void (TClass::*func)(Args...) const, dmq::IThread& replyThread)
{
    return ReplyToCaller<void(Args...)>(dmq::MakeDelegate(std::move(obj), func), replyThread);
}

/// @brief Wrap a free function pointer as a ReplyToCaller capturing the current thread.
template <typename... Args>
ReplyToCaller<void(Args...)> MakeReplyToCaller(void (*func)(Args...))
{
    return ReplyToCaller<void(Args...)>(dmq::MakeDelegate(func));
}

/// @brief Wrap a free function pointer targeting an explicit reply thread.
template <typename... Args>
ReplyToCaller<void(Args...)> MakeReplyToCaller(void (*func)(Args...), dmq::IThread& replyThread)
{
    return ReplyToCaller<void(Args...)>(dmq::MakeDelegate(func), replyThread);
}

/// @brief Wrap an existing Delegate<void(Args...)> as a ReplyToCaller.
template <typename... Args>
ReplyToCaller<void(Args...)> MakeReplyToCaller(const dmq::Delegate<void(Args...)>& d)
{
    return ReplyToCaller<void(Args...)>(d);
}

template <typename... Args>
ReplyToCaller<void(Args...)> MakeReplyToCaller(const dmq::Delegate<void(Args...)>& d, dmq::IThread& replyThread)
{
    return ReplyToCaller<void(Args...)>(d, replyThread);
}

/// @brief Wrap an existing UnicastDelegate<void(Args...)> as a ReplyToCaller.
template <typename... Args>
ReplyToCaller<void(Args...)> MakeReplyToCaller(dmq::UnicastDelegate<void(Args...)> d)
{
    return ReplyToCaller<void(Args...)>(std::move(d));
}

template <typename... Args>
ReplyToCaller<void(Args...)> MakeReplyToCaller(dmq::UnicastDelegate<void(Args...)> d, dmq::IThread& replyThread)
{
    return ReplyToCaller<void(Args...)>(std::move(d), replyThread);
}

/// @brief Wrap a std::function<void(Args...)> as a ReplyToCaller.
template <typename... Args>
ReplyToCaller<void(Args...)> MakeReplyToCaller(std::function<void(Args...)> fn)
{
    return ReplyToCaller<void(Args...)>(dmq::MakeDelegate(std::move(fn)));
}

template <typename... Args>
ReplyToCaller<void(Args...)> MakeReplyToCaller(std::function<void(Args...)> fn, dmq::IThread& replyThread)
{
    return ReplyToCaller<void(Args...)>(dmq::MakeDelegate(std::move(fn)), replyThread);
}

/// @brief Wrap a lambda or functor (signature deduced from operator()) as a ReplyToCaller.
template <typename F, typename = std::enable_if_t<detail::IsReplyCallableV<F>>>
auto MakeReplyToCaller(F&& fn)
{
    using Sig = typename dmq::trait::function_traits<decltype(&std::remove_reference_t<F>::operator())>::function_type;
    return ReplyToCaller<Sig>(dmq::MakeDelegate(std::forward<F>(fn)));
}

template <typename F, typename = std::enable_if_t<detail::IsReplyCallableV<F>>>
auto MakeReplyToCaller(F&& fn, dmq::IThread& replyThread)
{
    using Sig = typename dmq::trait::function_traits<decltype(&std::remove_reference_t<F>::operator())>::function_type;
    return ReplyToCaller<Sig>(dmq::MakeDelegate(std::forward<F>(fn)), replyThread);
}

// -----------------------------------------------------------------------------
// ReplyScope: RAII lifetime & cancellation guard for pending replies
// -----------------------------------------------------------------------------

/// @brief RAII cancellation scope for `ReplyToCaller` callbacks.
/// @details Store as a member of any object that issues non-blocking requests.
///          Destroying the scope or calling `CancelAll()` invalidates all
///          outstanding replies issued from it (and waits for any in-flight
///          callback on another thread to complete) so raw `this` callbacks
///          cannot dangle and late replies never touch a stopped caller thread.
///          After `CancelAll()`, the scope remains reusable for new requests.
class ReplyScope
{
public:
    /// @brief Construct an active ReplyScope.
    /// @details Allocates the shared scope state up front (from `xallocator`
    ///          under `DMQ_ALLOCATOR`) so concurrent `MakeReply()` calls from
    ///          multiple threads are race-free without extra locking.
    ReplyScope() : m_state(dmq::xmake_shared<detail::ReplyScopeState>()) {}

    /// @brief Destroys the scope, invalidating all pending replies and waiting
    ///        for callbacks and in-flight dispatches on other threads to finish.
    /// @note Polls with a 1 ms sleep per pass (one RTOS tick on coarser tick
    ///       rates). Do not destroy a ReplyScope while holding a mutex that a
    ///       reply callback acquires, or while stalling a FullPolicy::TIMEOUT
    ///       caller thread's queue.
    ~ReplyScope()
    {
        {
            dmq::LockGuard<dmq::Mutex> lock(m_state->mutex);
            m_state->alive = false;
            ++m_state->generation;
        }
        WaitIdle();
    }

    ReplyScope(const ReplyScope&) = delete;
    ReplyScope& operator=(const ReplyScope&) = delete;

    /// @brief Invalidate all outstanding replies issued from this scope before
    ///        this call. Waits until callbacks and in-flight cross-thread
    ///        dispatches on other threads finish (never waits on the calling
    ///        thread's own in-flight callbacks, even if multiple callbacks from
    ///        this scope are active concurrently). New replies created after
    ///        `CancelAll()` are active normally.
    /// @note Polls with a 1 ms sleep per pass (one RTOS tick on coarser tick
    ///       rates). Do not call while holding a mutex that a reply callback
    ///       acquires, or while stalling a FullPolicy::TIMEOUT caller thread's
    ///       queue.
    void CancelAll()
    {
        {
            dmq::LockGuard<dmq::Mutex> lock(m_state->mutex);
            ++m_state->generation;
        }
        WaitIdle();
    }

    /// @brief Number of replies skipped because this scope was cancelled.
    uint32_t GetCancelledCount() const
    {
        dmq::LockGuard<dmq::Mutex> lock(m_state->mutex);
        return m_state->cancelled;
    }

    /// @brief Reset the cancelled-reply counter to zero.
    void ResetCancelledCount()
    {
        dmq::LockGuard<dmq::Mutex> lock(m_state->mutex);
        m_state->cancelled = 0;
    }

    /// @brief Number of AsyncRequest calls abandoned because the work target
    ///        expired (`shared_ptr`) or the work delegate was empty.
    uint32_t GetAbandonedCount() const
    {
        dmq::LockGuard<dmq::Mutex> lock(m_state->mutex);
        return m_state->abandoned;
    }

    /// @brief Reset the abandoned-request counter to zero.
    void ResetAbandonedCount()
    {
        dmq::LockGuard<dmq::Mutex> lock(m_state->mutex);
        m_state->abandoned = 0;
    }

    /// @brief Create a scoped ReplyToCaller bound to a raw member function,
    ///        capturing `dmq::ThisThread::GetCurrent()`.
    template <typename TClass, typename... Args>
    ReplyToCaller<void(Args...)> MakeReply(TClass* obj, void (TClass::*func)(Args...))
    {
        return BindScoped<Args...>(dmq::UnicastDelegate<void(Args...)>(dmq::MakeDelegate(obj, func)),
                                   dmq::ThisThread::GetCurrent());
    }

    template <typename TClass, typename... Args>
    ReplyToCaller<void(Args...)> MakeReply(const TClass* obj, void (TClass::*func)(Args...) const)
    {
        return BindScoped<Args...>(dmq::UnicastDelegate<void(Args...)>(dmq::MakeDelegate(obj, func)),
                                   dmq::ThisThread::GetCurrent());
    }

    /// @brief Create a scoped ReplyToCaller bound to a raw member function,
    ///        targeting an explicit reply thread.
    template <typename TClass, typename... Args>
    ReplyToCaller<void(Args...)> MakeReply(TClass* obj, void (TClass::*func)(Args...), dmq::IThread& replyThread)
    {
        return BindScoped<Args...>(dmq::UnicastDelegate<void(Args...)>(dmq::MakeDelegate(obj, func)),
                                   &replyThread);
    }

    template <typename TClass, typename... Args>
    ReplyToCaller<void(Args...)> MakeReply(const TClass* obj, void (TClass::*func)(Args...) const, dmq::IThread& replyThread)
    {
        return BindScoped<Args...>(dmq::UnicastDelegate<void(Args...)>(dmq::MakeDelegate(obj, func)),
                                   &replyThread);
    }

    /// @brief Create a scoped ReplyToCaller bound to a shared_ptr member function.
    template <typename TClass, typename... Args>
    ReplyToCaller<void(Args...)> MakeReply(std::shared_ptr<TClass> obj, void (TClass::*func)(Args...))
    {
        return BindScoped<Args...>(dmq::UnicastDelegate<void(Args...)>(dmq::MakeDelegate(std::move(obj), func)),
                                   dmq::ThisThread::GetCurrent());
    }

    template <typename TClass, typename... Args>
    ReplyToCaller<void(Args...)> MakeReply(std::shared_ptr<TClass> obj, void (TClass::*func)(Args...) const)
    {
        return BindScoped<Args...>(dmq::UnicastDelegate<void(Args...)>(dmq::MakeDelegate(std::move(obj), func)),
                                   dmq::ThisThread::GetCurrent());
    }

    template <typename TClass, typename... Args>
    ReplyToCaller<void(Args...)> MakeReply(std::shared_ptr<TClass> obj, void (TClass::*func)(Args...), dmq::IThread& replyThread)
    {
        return BindScoped<Args...>(dmq::UnicastDelegate<void(Args...)>(dmq::MakeDelegate(std::move(obj), func)),
                                   &replyThread);
    }

    template <typename TClass, typename... Args>
    ReplyToCaller<void(Args...)> MakeReply(std::shared_ptr<TClass> obj, void (TClass::*func)(Args...) const, dmq::IThread& replyThread)
    {
        return BindScoped<Args...>(dmq::UnicastDelegate<void(Args...)>(dmq::MakeDelegate(std::move(obj), func)),
                                   &replyThread);
    }

    /// @brief Create a scoped ReplyToCaller bound to a free function pointer.
    template <typename... Args>
    ReplyToCaller<void(Args...)> MakeReply(void (*func)(Args...))
    {
        return BindScoped<Args...>(dmq::UnicastDelegate<void(Args...)>(dmq::MakeDelegate(func)),
                                   dmq::ThisThread::GetCurrent());
    }

    template <typename... Args>
    ReplyToCaller<void(Args...)> MakeReply(void (*func)(Args...), dmq::IThread& replyThread)
    {
        return BindScoped<Args...>(dmq::UnicastDelegate<void(Args...)>(dmq::MakeDelegate(func)),
                                   &replyThread);
    }

    /// @brief Create a scoped ReplyToCaller bound to a Delegate<void(Args...)>.
    template <typename... Args>
    ReplyToCaller<void(Args...)> MakeReply(const dmq::Delegate<void(Args...)>& d)
    {
        return BindScoped<Args...>(dmq::UnicastDelegate<void(Args...)>(d),
                                   dmq::ThisThread::GetCurrent());
    }

    template <typename... Args>
    ReplyToCaller<void(Args...)> MakeReply(const dmq::Delegate<void(Args...)>& d, dmq::IThread& replyThread)
    {
        return BindScoped<Args...>(dmq::UnicastDelegate<void(Args...)>(d),
                                   &replyThread);
    }

    /// @brief Create a scoped ReplyToCaller bound to a UnicastDelegate<void(Args...)>.
    template <typename... Args>
    ReplyToCaller<void(Args...)> MakeReply(dmq::UnicastDelegate<void(Args...)> d)
    {
        return BindScoped<Args...>(std::move(d), dmq::ThisThread::GetCurrent());
    }

    template <typename... Args>
    ReplyToCaller<void(Args...)> MakeReply(dmq::UnicastDelegate<void(Args...)> d, dmq::IThread& replyThread)
    {
        return BindScoped<Args...>(std::move(d), &replyThread);
    }

    /// @brief Create a scoped ReplyToCaller bound to a std::function<void(Args...)>.
    template <typename... Args>
    ReplyToCaller<void(Args...)> MakeReply(std::function<void(Args...)> fn)
    {
        return BindScoped<Args...>(dmq::UnicastDelegate<void(Args...)>(dmq::MakeDelegate(std::move(fn))),
                                   dmq::ThisThread::GetCurrent());
    }

    template <typename... Args>
    ReplyToCaller<void(Args...)> MakeReply(std::function<void(Args...)> fn, dmq::IThread& replyThread)
    {
        return BindScoped<Args...>(dmq::UnicastDelegate<void(Args...)>(dmq::MakeDelegate(std::move(fn))),
                                   &replyThread);
    }

    /// @brief Create a scoped ReplyToCaller bound to a lambda or functor.
    template <typename F, typename = std::enable_if_t<detail::IsReplyCallableV<F>>>
    auto MakeReply(F&& fn)
    {
        using Sig = typename dmq::trait::function_traits<decltype(&std::remove_reference_t<F>::operator())>::function_type;
        return BindScopedSig<Sig>(dmq::UnicastDelegate<Sig>(dmq::MakeDelegate(std::forward<F>(fn))),
                                  dmq::ThisThread::GetCurrent());
    }

    template <typename F, typename = std::enable_if_t<detail::IsReplyCallableV<F>>>
    auto MakeReply(F&& fn, dmq::IThread& replyThread)
    {
        using Sig = typename dmq::trait::function_traits<decltype(&std::remove_reference_t<F>::operator())>::function_type;
        return BindScopedSig<Sig>(dmq::UnicastDelegate<Sig>(dmq::MakeDelegate(std::forward<F>(fn))),
                                  &replyThread);
    }

private:
    template <typename... Args>
    ReplyToCaller<void(Args...)> BindScoped(dmq::UnicastDelegate<void(Args...)> cb, dmq::IThread* callerThread)
    {
        uint32_t gen = 0;
        {
            dmq::LockGuard<dmq::Mutex> lock(m_state->mutex);
            gen = m_state->generation;
        }
        return ReplyToCaller<void(Args...)>(std::move(cb), callerThread, m_state, gen);
    }

    template <typename Sig>
    struct SigBinder;

    template <typename... Args>
    struct SigBinder<void(Args...)> {
        static ReplyToCaller<void(Args...)> Bind(ReplyScope& self,
                                                 dmq::UnicastDelegate<void(Args...)> cb,
                                                 dmq::IThread* callerThread)
        {
            return self.BindScoped<Args...>(std::move(cb), callerThread);
        }
    };

    template <typename Sig>
    auto BindScopedSig(dmq::UnicastDelegate<Sig> cb, dmq::IThread* callerThread)
    {
        return SigBinder<Sig>::Bind(*this, std::move(cb), callerThread);
    }

    void WaitIdle()
    {
        const uintptr_t currentKey = dmq::ThisThread::CurrentKey();
        // Bounded: faults after dmq::HANG_TIMEOUT with no reply finishing
        // (HangWait::IDLE_WAIT, see HangGuard.h)
        dmq::detail::HangDeadline deadline;
        for (;;) {
            uint32_t progress;
            {
                dmq::LockGuard<dmq::Mutex> lock(m_state->mutex);
                // Done once every in-flight entry belongs to the calling thread itself.
                if (m_state->totalInFlight <= m_state->CountForLocked(currentKey))
                    break;
                // Calls finished, not the in-flight level: new calls arriving
                // while one is stuck must not count as progress
                progress = m_state->totalLeft;
            }
            // Outside the mutex: the error and log handlers may reply
            if (deadline.Expired(progress))
                DMQ_HUNG_WAIT("ReplyToCaller", dmq::HangWait::IDLE_WAIT);
            // A 1 ms poll, not a condition variable: this runs only at
            // CancelAll() or teardown, while a reply already running finishes,
            // and it keeps ReplyScopeState to a mutex and counters.
            dmq::ThisThread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    std::shared_ptr<detail::ReplyScopeState> m_state;
};

// -----------------------------------------------------------------------------
// AsyncRequest: one-line non-blocking cross-thread request/response
// -----------------------------------------------------------------------------

namespace detail {

template <typename Ret, typename ReplySig, typename... WorkArgs>
void RunAsyncRequestHelper(dmq::UnicastDelegate<Ret(WorkArgs...)> work,
                           ReplyToCaller<ReplySig> reply,
                           std::decay_t<WorkArgs>... args)
{
    if (ReplyAccess::TrySkipIfCancelled(reply))
        return;
    // Empty() alone misses a UnicastDelegate holding an empty delegate (a null
    // function, an expired shared_ptr target)
    if (work.Empty() || *work.GetDelegate() == nullptr) {
        ReplyAccess::MarkAbandoned(reply);
        DMQ_LOG_WRN("ReplyToCaller", "AsyncRequest abandoned: empty or expired work delegate");
        return;
    }
    if constexpr (std::is_void_v<Ret>) {
        work(std::move(args)...);
        (void)reply();
    } else {
        Ret result = work(std::move(args)...);
        (void)reply(std::move(result));
    }
}

template <typename TClass, typename MemberFunc, typename Ret, typename ReplySig, typename... WorkArgs>
void RunAsyncRequestSpHelper(std::weak_ptr<TClass> weakObj,
                             MemberFunc func,
                             ReplyToCaller<ReplySig> reply,
                             std::decay_t<WorkArgs>... args)
{
    if (ReplyAccess::TrySkipIfCancelled(reply))
        return;
    auto obj = weakObj.lock();
    if (!obj) {
        ReplyAccess::MarkAbandoned(reply);
        DMQ_LOG_WRN("ReplyToCaller", "AsyncRequest abandoned: shared_ptr target expired before execution");
        return;
    }
    if constexpr (std::is_void_v<Ret>) {
        std::invoke(func, obj.get(), std::move(args)...);
        (void)reply();
    } else {
        Ret result = std::invoke(func, obj.get(), std::move(args)...);
        (void)reply(std::move(result));
    }
}

/// Compile-time checks shared by every AsyncRequest overload: the call passes
/// one argument per work parameter, and reply accepts work's result.
template <typename Ret, typename ReplySig, size_t WorkArgCount, size_t CallArgCount>
constexpr void CheckAsyncRequest()
{
    static_assert(WorkArgCount == CallArgCount,
                  "AsyncRequest: argument count mismatch with work");
    if constexpr (std::is_void_v<Ret>) {
        static_assert(std::is_invocable_v<ReplyToCaller<ReplySig>>,
                      "AsyncRequest: void work requires ReplyToCaller<void()>");
    } else {
        static_assert(std::is_invocable_v<ReplyToCaller<ReplySig>, Ret>,
                      "AsyncRequest: reply signature cannot accept work's return type");
    }
}

template <typename... T> struct WorkArgList {};

/// The shared_ptr member-function overloads (const and non-const): weak-tracked.
template <typename Ret, typename TClass, typename MemberFn, typename ReplySig,
          typename... WorkArgs, typename... CallArgs>
void AsyncRequestSp(WorkArgList<WorkArgs...>, std::shared_ptr<TClass> obj, MemberFn func,
                    dmq::IThread& targetThread, ReplyToCaller<ReplySig> reply, CallArgs&&... args)
{
    CheckAsyncRequest<Ret, ReplySig, sizeof...(WorkArgs), sizeof...(CallArgs)>();
    if (ReplyAccess::TrySkipIfCancelled(reply))
        return;
    if (!obj || !func) {
        ReplyAccess::MarkAbandoned(reply);
        DMQ_LOG_WRN("ReplyToCaller", "AsyncRequest abandoned: null shared_ptr target or member pointer");
        return;
    }
    dmq::MakeDelegate(&RunAsyncRequestSpHelper<TClass, MemberFn, Ret, ReplySig, WorkArgs...>, targetThread)
        .AsyncInvoke(std::weak_ptr<TClass>(obj), func, std::move(reply), std::forward<CallArgs>(args)...);
}

} // namespace detail

/// @brief Non-blocking cross-thread request/response using an existing delegate.
/// @details Dispatches `work(args...)` asynchronously onto `targetThread`, then
///          delivers its return value (or void completion) back to `reply` on
///          the caller's thread. Always dispatches work asynchronously onto
///          `targetThread` (never re-entrantly).
template <typename Ret, typename... WorkArgs, typename ReplySig, typename... CallArgs>
void AsyncRequest(const dmq::Delegate<Ret(WorkArgs...)>& work,
                  dmq::IThread& targetThread,
                  ReplyToCaller<ReplySig> reply,
                  CallArgs&&... args)
{
    AsyncRequest(dmq::UnicastDelegate<Ret(WorkArgs...)>(work), targetThread,
                 std::move(reply), std::forward<CallArgs>(args)...);
}

/// @brief Non-blocking cross-thread request/response using a UnicastDelegate.
template <typename Ret, typename... WorkArgs, typename ReplySig, typename... CallArgs>
void AsyncRequest(dmq::UnicastDelegate<Ret(WorkArgs...)> work,
                  dmq::IThread& targetThread,
                  ReplyToCaller<ReplySig> reply,
                  CallArgs&&... args)
{
    detail::CheckAsyncRequest<Ret, ReplySig, sizeof...(WorkArgs), sizeof...(CallArgs)>();
    if (detail::ReplyAccess::TrySkipIfCancelled(reply))
        return;

    dmq::MakeDelegate(&detail::RunAsyncRequestHelper<Ret, ReplySig, WorkArgs...>, targetThread)
        .AsyncInvoke(std::move(work),
                     std::move(reply),
                     std::forward<CallArgs>(args)...);
}

/// @brief Non-blocking cross-thread request/response on a raw member function.
template <typename TClass, typename Ret, typename... WorkArgs, typename ReplySig, typename... CallArgs>
void AsyncRequest(TClass* obj,
                  Ret (TClass::*func)(WorkArgs...),
                  dmq::IThread& targetThread,
                  ReplyToCaller<ReplySig> reply,
                  CallArgs&&... args)
{
    AsyncRequest(dmq::MakeDelegate(obj, func), targetThread, std::move(reply), std::forward<CallArgs>(args)...);
}

template <typename TClass, typename Ret, typename... WorkArgs, typename ReplySig, typename... CallArgs>
void AsyncRequest(const TClass* obj,
                  Ret (TClass::*func)(WorkArgs...) const,
                  dmq::IThread& targetThread,
                  ReplyToCaller<ReplySig> reply,
                  CallArgs&&... args)
{
    AsyncRequest(dmq::MakeDelegate(obj, func), targetThread, std::move(reply), std::forward<CallArgs>(args)...);
}

/// @brief Non-blocking cross-thread request/response on a shared_ptr member function.
/// @note Weak-tracked: if `obj` is null or expires before `targetThread` runs
///       the request, `reply` is not invoked (no default-constructed `Ret{}` is
///       delivered), a warning is logged via `DMQ_LOG_WRN`, and (for scoped
///       replies) `ReplyScope::GetAbandonedCount()` is incremented.
template <typename TClass, typename Ret, typename... WorkArgs, typename ReplySig, typename... CallArgs>
void AsyncRequest(std::shared_ptr<TClass> obj,
                  Ret (TClass::*func)(WorkArgs...),
                  dmq::IThread& targetThread,
                  ReplyToCaller<ReplySig> reply,
                  CallArgs&&... args)
{
    detail::AsyncRequestSp<Ret>(detail::WorkArgList<WorkArgs...>{}, std::move(obj), func,
                                targetThread, std::move(reply), std::forward<CallArgs>(args)...);
}

template <typename TClass, typename Ret, typename... WorkArgs, typename ReplySig, typename... CallArgs>
void AsyncRequest(std::shared_ptr<TClass> obj,
                  Ret (TClass::*func)(WorkArgs...) const,
                  dmq::IThread& targetThread,
                  ReplyToCaller<ReplySig> reply,
                  CallArgs&&... args)
{
    detail::AsyncRequestSp<Ret>(detail::WorkArgList<WorkArgs...>{}, std::move(obj), func,
                                targetThread, std::move(reply), std::forward<CallArgs>(args)...);
}

/// @brief Non-blocking cross-thread request/response on a free function pointer.
template <typename Ret, typename... WorkArgs, typename ReplySig, typename... CallArgs>
void AsyncRequest(Ret (*func)(WorkArgs...),
                  dmq::IThread& targetThread,
                  ReplyToCaller<ReplySig> reply,
                  CallArgs&&... args)
{
    AsyncRequest(dmq::MakeDelegate(func), targetThread, std::move(reply), std::forward<CallArgs>(args)...);
}

/// @brief Non-blocking cross-thread request/response on a lambda, functor, or std::function.
template <typename F, typename ReplySig, typename... CallArgs,
          typename = std::enable_if_t<detail::IsReplyCallableV<F> || dmq::trait::is_std_function<std::decay_t<F>>::value>>
void AsyncRequest(F&& func,
                  dmq::IThread& targetThread,
                  ReplyToCaller<ReplySig> reply,
                  CallArgs&&... args)
{
    AsyncRequest(dmq::MakeDelegate(std::forward<F>(func)), targetThread, std::move(reply), std::forward<CallArgs>(args)...);
}

} // namespace dmq::util

#endif // DMQ_REPLY_TO_CALLER_H
