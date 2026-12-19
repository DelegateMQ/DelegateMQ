#ifndef ASYNC_INVOKE_H
#define ASYNC_INVOKE_H

/// @file AsyncInvoke.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2025.
///
/// @brief Helper functions for simplified, one-line blocking cross-thread invocation.
///
/// @details
/// The `AsyncInvoke` helper functions run any callable (free function, lambda, or
/// member function) on a specific target thread and wait for it to finish.
///
/// **Key Features:**
/// * **Automatic Context Switching:** Detects whether the caller is already
///   executing on the target thread.
///   - If **Yes**: it calls the function directly, which avoids a self-deadlock.
///   - If **No**: it creates a temporary async-wait delegate, marshals the
///     arguments, and waits for the function to run on the target thread.
/// * **Blocking Wait:** Waits up to `timeout` for the call to complete.
/// * **The result says whether the call ran:** a function returning `R` gives a
///   `std::optional<R>`, empty if the call did not run (the timeout expired
///   before it started, thread not running, queue full, null target); a `void`
///   function gives `bool`, `false` in the same cases. A timed-out call is
///   abandoned, not run later; one that already started is waited for.
///
/// Out-parameters (`T&`) work with a free function, `std::function`, a lambda
/// with a fixed signature, or a member function: the target writes the caller's
/// variable. A generic lambda (`auto` parameters) gets copies of its arguments.
///
/// Example:
/// @code
/// auto n = dmq::util::AsyncInvoke(this, &Db::Count, m_thread, 100ms);
/// if (!n)
///     return Error::Timeout;      // Count() did not run
/// @endcode

#include "delegate-mq/delegate/DelegateOpt.h"

#if !defined(DMQ_HAS_SEMAPHORE)
    #error "AsyncInvoke waits for the target thread: it needs a thread port with a semaphore (DMQ_HAS_SEMAPHORE)"
#endif

#include "delegate-mq/delegate/IThread.h"
#include "delegate-mq/delegate/DelegateAsyncWait.h"
// Not used here: kept because code that includes DelegateMQ.h relies on it
// (Async-SQLite uses std::any_cast without including <any>).
#include <any>
#include <functional>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>

namespace dmq::util {

namespace detail {
    /// AsyncInvoke()'s result for a function returning R
    template <class R>
    struct AsyncInvokeResult { using type = std::optional<R>; };
    template <>
    struct AsyncInvokeResult<void> { using type = bool; };

    template <class R>
    using AsyncInvokeResultT = typename AsyncInvokeResult<R>::type;

    /// The result for a call that did not run
    template <class R>
    AsyncInvokeResultT<R> NotRun()
    {
        if constexpr (std::is_void_v<R>)
            return false;
        else
            return std::nullopt;
    }

    /// Convert a delegate's AsyncInvoke() result (std::optional<R>, or
    /// std::optional<bool> for void) to AsyncInvoke()'s
    template <class R, class Opt>
    AsyncInvokeResultT<R> FromDelegate(Opt&& retVal)
    {
        if constexpr (std::is_void_v<R>) {
            return retVal.has_value();
        } else {
            if (retVal.has_value())
                return AsyncInvokeResultT<R>(std::move(*retVal));
            return std::nullopt;
        }
    }

    /// Call directly, on the caller's (= the target) thread
    template <class R, class F>
    AsyncInvokeResultT<R> CallHere(F&& call)
    {
        if constexpr (std::is_void_v<R>) {
            std::forward<F>(call)();
            return true;
        } else {
            return AsyncInvokeResultT<R>(std::forward<F>(call)());
        }
    }
} // namespace detail

/// Invoke a free function, std::function or lambda on `thread` and wait for it.
/// @param[in] func - the function/lambda to invoke
/// @param[in] thread - the thread to invoke func on
/// @param[in] timeout - the time to wait for invoke to complete
/// @param[in] args - the function argument(s) passed to func
/// @return std::optional<R> holding func's return value, empty if func did not
///         run (timeout, thread not running, queue full, null func); for a void
///         func, true if it ran.
template <class Func, class... Args>
auto AsyncInvoke(Func func, dmq::IThread& thread, const dmq::Duration& timeout, Args&&... args)
{
    using RetType = decltype(func(std::forward<Args>(args)...));
    using F = std::decay_t<Func>;
    static_assert(!std::is_reference_v<RetType>,
        "AsyncInvoke: a reference return value would dangle across threads");

    if constexpr (std::is_pointer_v<F> || trait::is_std_function<F>::value) {
        if (!func)
            return detail::NotRun<RetType>();
    }

    if (thread.IsCurrentThread())
        return detail::CallHere<RetType>([&]() -> RetType { return func(std::forward<Args>(args)...); });

    if constexpr (std::is_pointer_v<F> || trait::is_std_function<F>::value || trait::is_callable<F>::value) {
        // Bound with its own signature, so T& parameters reach the caller's variables
        auto delegate = dmq::MakeDelegate(func, thread, timeout);
        return detail::FromDelegate<RetType>(delegate.AsyncInvoke(std::forward<Args>(args)...));
    } else {
        // A generic lambda has no single signature: bridge it with the argument
        // types decayed (copies; references and arrays can't be stored)
        std::function<RetType(std::decay_t<Args>...)> typedFunc = func;
        auto delegate = dmq::MakeDelegate(typedFunc, thread, timeout);
        return detail::FromDelegate<RetType>(delegate.AsyncInvoke(std::forward<Args>(args)...));
    }
}

/// Invoke a member function on `thread` through a raw pointer and wait for it.
/// @param[in] tclass - the class instance (pointer); must outlive the call
/// @param[in] func - the member function pointer
/// @param[in] thread - the thread to invoke func on
/// @param[in] timeout - the time to wait for invoke to complete
/// @param[in] args - the function argument(s) passed to func
/// @return As the free-function overload; empty/false also for a null tclass or func.
template <class TClass, class Func, class... Args>
auto AsyncInvoke(TClass* tclass, Func func, dmq::IThread& thread, const dmq::Duration& timeout, Args&&... args)
{
    using RetType = decltype(std::invoke(func, tclass, std::forward<Args>(args)...));
    static_assert(!std::is_reference_v<RetType>,
        "AsyncInvoke: a reference return value would dangle across threads");

    if (tclass == nullptr || func == nullptr)
        return detail::NotRun<RetType>();

    if (thread.IsCurrentThread())
        return detail::CallHere<RetType>([&]() -> RetType { return std::invoke(func, tclass, std::forward<Args>(args)...); });

    auto delegate = dmq::MakeDelegate(tclass, func, thread, timeout);
    return detail::FromDelegate<RetType>(delegate.AsyncInvoke(std::forward<Args>(args)...));
}

/// Invoke a member function on `thread` through a shared pointer and wait for it.
/// @param[in] tclass - the class instance (shared_ptr)
/// @param[in] func - the member function pointer
/// @param[in] thread - the thread to invoke func on
/// @param[in] timeout - the time to wait for invoke to complete
/// @param[in] args - the function argument(s) passed to func
/// @return As the free-function overload; empty/false also for an empty tclass or null func.
template <class TClass, class Func, class... Args>
auto AsyncInvoke(std::shared_ptr<TClass> tclass, Func func, dmq::IThread& thread, const dmq::Duration& timeout, Args&&... args)
{
    using RetType = decltype(std::invoke(func, tclass.get(), std::forward<Args>(args)...));
    static_assert(!std::is_reference_v<RetType>,
        "AsyncInvoke: a reference return value would dangle across threads");

    if (tclass == nullptr || func == nullptr)
        return detail::NotRun<RetType>();

    if (thread.IsCurrentThread())
        return detail::CallHere<RetType>([&]() -> RetType { return std::invoke(func, tclass.get(), std::forward<Args>(args)...); });

    auto delegate = dmq::MakeDelegate(tclass, func, thread, timeout);
    return detail::FromDelegate<RetType>(delegate.AsyncInvoke(std::forward<Args>(args)...));
}

} // namespace dmq::util

#endif
