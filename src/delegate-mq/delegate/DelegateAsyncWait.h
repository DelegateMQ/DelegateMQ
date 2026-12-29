#ifndef DMQ_DELEGATE_ASYNC_WAIT_H
#define DMQ_DELEGATE_ASYNC_WAIT_H

#include "DelegateOpt.h"
#ifdef DMQ_HAS_SEMAPHORE

/// @file DelegateAsyncWait.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, Aug 2020.
///
/// @brief Delegate "`AsyncWait`" series of classes used to invoke a function asynchronously and
/// block waiting for completion by the target thread. 
/// 
/// @details Asynchronous delegate that invokes the target function on the specified thread of control
/// and waits for the function to be executed or a timeout occurs. Use IsSuccess() to determine if 
/// asynchronous call succeeded before using the return value and outgoing argument values.
/// 
/// A `IThread` implementation is required to serialize and dispatch an async delegate onto
/// a destination thread of control. 
/// 
/// Delegate "`AsyncWait`" series of classes used to invoke a function asynchronously and wait for 
/// completion by the destination target thread. Invoking a function asynchronously requires making 
/// a clone of the object to be sent to the destination thread message queue. The destination thread 
/// calls `Invoke()` to invoke the target function. The source thread blocks on a semaphore 
/// waiting for the destination thread to complete the function invoke. If the caller timeout expires
/// before the destination thread starts the call, the target function is not invoked; a call that has
/// already started is waited for, however long it takes.
///
/// A call made on the destination thread itself fails at once (`IsSuccess()` false) and is reported
/// (`THREAD/WOULD_DEADLOCK`): the thread would otherwise wait for itself until the timeout.
/// 
/// The `m_lock` mutex is used to protect shared state data between the source and destination 
/// threads using the two thread-safe functions below:
///
/// `RetType operator()(Args... args)` - called by the source thread to initiate the async
/// function call. May throw `std::bad_alloc` if dynamic storage allocation fails and `DMQ_ASSERTS` 
/// is not defined. Clone() also may throw `std::bad_alloc` unless 'DMQ_ASSERTS'. All other delegate 
/// class functions do not throw exceptions.
///
/// `void Invoke(std::shared_ptr<DelegateMsg> msg)` - called by the destination
/// thread to invoke the target function. The destination thread must not call any other
/// delegate instance functions.
/// 
/// Limitations:
/// 
/// * Cannot use rvalue reference (T&&) as a target function argument.
/// 
/// * The target function cannot return a `std::unique_ptr` since `AsyncWait` destination 
/// target thread stores the return value (`m_retVal`) for later use by the calling source thread.
/// 
/// * Cannot insert `DelegateMemberAsyncWait` into an ordered container. e.g. `std::list` ok, 
/// `std::set` not ok.
/// 
/// * `std::function` compares the function signature type, not the underlying object instance.
/// See `DelegateFunction<>` class for more info.
///
/// Code within `<common_code>` and `</common_code>` is updated using src_dup.py. Manually update 
/// the code within the `DelegateFreeAsyncWait` `common_code` tags, then run the script to 
/// propagate to the remaining delegate classes to simplify code maintenance.
/// 
/// `python src_dup.py DelegateAsyncWait.h`

#include "Delegate.h"
#include "Semaphore.h"
#include "IThread.h"
#include "IInvoker.h"
#include <atomic>
#include <optional>
#include <tuple>
#include <chrono>

DMQ_OPTIMIZE_ON

namespace dmq {

// 1000 Hours (approx 41 days).
// Safe "infinite" wait that prevents integer overflow when added to current time 
// on systems with nanosecond clock resolution (Linux/Windows).
constexpr auto WAIT_INFINITE = std::chrono::hours(1000);

/// @brief Stores all function arguments suitable for blocking asynchronous calls.
/// Argument data is not stored in the heap.
/// @tparam Args The target function arguments.
template <class...Args>
class DelegateAsyncWaitMsg : public DelegateMsg
{
public:
    DMQ_MSG_TYPE(DelegateAsyncWaitMsg)

    /// Constructor
    /// @param[in] invoker - the invoker instance
    /// @param[in] priority - the delegate message priority
    /// @param[in] args - a parameter pack of all target function arguments
    DelegateAsyncWaitMsg(std::shared_ptr<IThreadInvoker> invoker, Priority priority, Args... args) : DelegateMsg(invoker, priority),
        m_args(std::forward<Args>(args)...) {}

    /// Delete the default constructor
    DelegateAsyncWaitMsg() = delete;

    /// Delete the copy constructor
    DelegateAsyncWaitMsg(const DelegateAsyncWaitMsg&) = delete;

    /// Delete the copy assignment operator
    DelegateAsyncWaitMsg& operator=(const DelegateAsyncWaitMsg&) = delete;

    /// Delete the move constructor and move assignment
    DelegateAsyncWaitMsg(DelegateAsyncWaitMsg&&) = delete;
    DelegateAsyncWaitMsg& operator=(DelegateAsyncWaitMsg&&) = delete;

    virtual ~DelegateAsyncWaitMsg() = default;

    /// Release the blocked sender without invoking: its wait ends with the invoke
    /// not succeeded (GetInvokeSucceeded() stays false), so the call reports failure.
    void Cancel() override { m_sema.Signal(); }

    /// Get all function arguments 
    /// @return A tuple of all function arguments
    std::tuple<Args...>& GetArgs() { return m_args; }

    /// Get the semaphore used to signal the sending thread that the receiving 
    /// thread has invoked the target function. 
    /// @return The semaphore reference.
    Semaphore& GetSema() { return m_sema; }

    /// Get a mutex shared between sender and receiver threads.
    /// @return The lock reference.
    Mutex& GetLock() { return m_lock; }

    /// True if the sending thread is waiting for the receiver thread to call the function.
    /// False if the sending thread delegate timeout occurred and is not waiting.
    /// @return `true` if the sending thread is waiting for the receiving thread to complete
    /// the target function invoke.
    bool GetInvokerWaiting() { return m_invokerWaiting; }

    /// Set to true when source thread is waiting for destination thread to complete the
    /// function call.
    /// @param[in] invokerWaiting The status of the invoker waiting flag.
    void SetInvokerWaiting(bool invokerWaiting) { m_invokerWaiting = invokerWaiting; }

    /// True if the destination thread's target function invoke completed without an
    /// exception propagating out of it. False if the target function threw (or hasn't
    /// been invoked yet). Distinct from the source thread's semaphore wait succeeding:
    /// the semaphore is always signaled on scope exit from `Invoke()`, including via an
    /// exception, so this flag is what lets the source thread tell the two cases apart.
    /// @return `true` if the target function invoke completed successfully.
    bool GetInvokeSucceeded() { return m_invokeSucceeded; }

    /// Set to true by the destination thread immediately after the target function
    /// invoke returns without throwing.
    /// @param[in] invokeSucceeded The status of the invoke-succeeded flag.
    void SetInvokeSucceeded(bool invokeSucceeded) { m_invokeSucceeded = invokeSucceeded; }

private:
    /// A tuple with each function argument element 
    std::tuple<Args...> m_args;

    /// Semaphore to signal waiting thread
    Semaphore m_sema;

    /// Lock to protect shared data 
    Mutex m_lock;                       

    /// True if source thread is waiting for destination thread invoke to complete
    bool m_invokerWaiting = false;

    /// True once the destination thread's target function invoke has completed
    /// without an exception propagating out of it
    bool m_invokeSucceeded = false;
};

namespace detail {

/// @brief Lock guarding every `DelegateXAsyncWait` instance's last-call result.
/// @details One lock shared by all instances rather than one per instance: each call
/// clones its delegate, and on RTOS ports a `dmq::Mutex` is a kernel object, so a
/// per-instance lock would create one on every call. It is held only to copy one
/// result in or out. Intentionally never destroyed (same as `Timer::GetLock()`), so a
/// delegate destroyed during static destruction can still use it.
inline RecursiveMutex& AsyncWaitResultLock() {
    static dmq::detail::Immortal<RecursiveMutex> s_lock;
    return s_lock.Get();
}

/// @brief Non-template holder for a `DelegateXAsyncWait<...>` instance's dispatch state
/// (destination thread, message priority, timeout, and whether the last async call
/// succeeded). The last call's return value is stored, typed, on the owning delegate.
/// None of this depends on the bound function's signature or target class, so every
/// `DelegateFreeAsyncWait`/`DelegateMemberAsyncWait`/`DelegateMemberAsyncWaitSp`/
/// `DelegateFunctionAsyncWait` instantiation composes this one definition instead of each
/// generating its own copy of these five fields plus their Assign()/Equal()/move-ctor
/// plumbing.
class AsyncWaitDispatchState {
public:
    AsyncWaitDispatchState() = default;

    /// A copy takes the dispatch settings but not the last-call result.
    AsyncWaitDispatchState(const AsyncWaitDispatchState& rhs) noexcept
        : m_thread(rhs.m_thread), m_priority(rhs.m_priority), m_timeout(rhs.m_timeout) {}

    AsyncWaitDispatchState& operator=(const AsyncWaitDispatchState& rhs) noexcept {
        if (this != &rhs) {
            m_thread = rhs.m_thread;
            m_priority = rhs.m_priority;
            m_timeout = rhs.m_timeout;
            ResetResult();
        }
        return *this;
    }

    IThread* GetThread() const noexcept { return m_thread; }
    void SetThread(IThread* thread) noexcept { m_thread = thread; }
    Priority GetPriority() const noexcept { return m_priority; }
    void SetPriority(Priority priority) noexcept { m_priority = priority; }
    Duration GetTimeout() const noexcept { return m_timeout; }
    void SetTimeout(Duration timeout) noexcept { m_timeout = timeout; }

    bool IsSuccess() const noexcept {
        const dmq::LockGuard<RecursiveMutex> lock(AsyncWaitResultLock());
        return m_success;
    }

    /// Reset the last call's success flag.
    void ResetResult() noexcept {
        const dmq::LockGuard<RecursiveMutex> lock(AsyncWaitResultLock());
        m_success = false;
    }

    /// Record whether the last call succeeded.
    void SetSuccess(bool success) noexcept {
        const dmq::LockGuard<RecursiveMutex> lock(AsyncWaitResultLock());
        m_success = success;
    }

    bool Equal(const AsyncWaitDispatchState& rhs) const noexcept {
        return m_thread == rhs.m_thread && m_priority == rhs.m_priority && m_timeout == rhs.m_timeout;
    }

    /// Strict weak order over the fields `Equal()` compares.
    bool Less(const AsyncWaitDispatchState& rhs) const noexcept {
        if (m_thread != rhs.m_thread)
            return std::less<IThread*>{}(m_thread, rhs.m_thread);
        if (m_priority != rhs.m_priority)
            return m_priority < rhs.m_priority;
        return m_timeout < rhs.m_timeout;
    }

private:
    IThread* m_thread = nullptr;
    Priority m_priority = Priority::NORMAL;
    Duration m_timeout = WAIT_INFINITE;
    bool m_success = false;
};

/// @brief Checks that a blocking call can be made, before anything is allocated
/// for it.
/// @param[in] thread The destination thread, or `nullptr` if unbound (a delegate
/// bound through its sync base class).
/// @return `true` if the call can be dispatched. `false` after reporting
/// `THREAD/NOT_RUNNING` (no thread) or `THREAD/WOULD_DEADLOCK` (called on `thread`
/// itself: the queued call could only run after the wait ends, so the caller would
/// block until the timeout, for good with `WAIT_INFINITE`, and the call would run
/// later, unobserved).
inline bool AsyncWaitTargetReady(IThread* thread) {
    if (!thread) {
        dmq::ReportError(dmq::ErrorSource::THREAD, static_cast<int>(dmq::ThreadError::NOT_RUNNING));
        return false;
    }
    if (thread->IsCurrentThread()) {
        dmq::ReportError(dmq::ErrorSource::THREAD, static_cast<int>(dmq::ThreadError::WOULD_DEADLOCK));
        return false;
    }
    return true;
}

/// @brief Builds the argument message, dispatches it to `thread`, and waits (up to
/// `timeout`) for the destination thread to signal completion.
/// @details Templated only on `Args...`, not on the owning delegate's target-object or
/// return type, so this single instantiation is shared by every `DelegateXAsyncWait<...>`
/// signature that takes the same arguments, instead of each owning class generating its
/// own copy of this logic.
/// @param[in] invoker The already-cloned delegate to invoke on the destination thread,
/// type-erased through `IThreadInvoker`.
/// @param[in] thread The destination thread, checked by `AsyncWaitTargetReady()`.
/// @param[in] priority The message priority.
/// @param[in] timeout How long to wait for the destination thread to invoke the function.
/// @param[in] args The function arguments, if any.
/// @return `true` if the destination thread invoked the target function and the invoke
/// completed without an exception propagating out of it; `false` otherwise. A call that
/// had already started when `timeout` expired is waited for and counts as success.
/// The caller is responsible for pulling the return value off its own cloned delegate
/// (written there by `Invoke()` on the destination thread) when this returns `true`.
template <class... Args>
bool DispatchAsyncWait(std::shared_ptr<IThreadInvoker> invoker, IThread& thread, Priority priority,
    Duration timeout, Args&&... args) {
    // Create a new message instance for sending to the destination thread. Erase to
    // the non-templated DelegateMsg base BEFORE constructing the shared_ptr (rather
    // than xmake_shared<DelegateAsyncWaitMsg<Args...>>) so the shared_ptr control
    // block is not templated on Args... -- one control-block type is then shared
    // across every DelegateAsyncWait signature instead of duplicated per signature.
    // `rawMsg` stays valid for the whole function (kept alive by `msg`) and is used
    // for every access specific to the concrete DelegateAsyncWaitMsg<Args...> type;
    // `msg` itself is only needed, as the erased base, for DispatchDelegate().
    auto* rawMsg = new(std::nothrow) DelegateAsyncWaitMsg<Args...>(std::move(invoker), priority, std::forward<Args>(args)...);
    if (!rawMsg)
        BAD_ALLOC();
    DelegateMsg* msgBase = rawMsg;
    std::shared_ptr<DelegateMsg> msg(msgBase, std::default_delete<DelegateMsg>(), dmq::stl_allocator<DelegateMsg>());
    rawMsg->SetInvokerWaiting(true);

    // Dispatch message onto the callback destination thread. Invoke()
    // will be called by the destination thread.
    if (thread.DispatchDelegate(msg)) {
        // Wait for destination thread to execute the delegate function and get return value
        // Its result isn't needed: GetInvokeSucceeded() below is the answer.
        (void)rawMsg->GetSema().Wait(timeout);
    }

    // Single lock: read the result and clear InvokerWaiting atomically. Invoke()
    // holds this lock for the whole target call, so once it's acquired the call has
    // either completed or will never run (InvokerWaiting is cleared below).
    const dmq::LockGuard<Mutex> lock(rawMsg->GetLock());
    // Success means the target call completed without throwing -- including a call
    // that was already running when the timeout expired (the lock above waited for
    // it). The semaphore is signaled even when the target threw or the message was
    // cancelled, so the wait succeeding doesn't mean the call succeeded.
    bool success = rawMsg->GetInvokeSucceeded();
    // Set flag that source is not waiting anymore
    rawMsg->SetInvokerWaiting(false);
    return success;
}

} // namespace detail

template <class R>
class DelegateFreeAsyncWait; // Not defined

/// @brief `DelegateFreeAsyncWait<>` class asynchronously block invokes a free target function.
/// @tparam RetType The return type of the bound delegate function.
/// @tparam Args The argument types of the bound delegate function.
/// @note The default timeout is dmq::WAIT_INFINITE (1000 hours): a call to a
/// thread that is stuck, has exited or is waiting on the caller blocks the caller
/// with no error. DMQ_HANG_TIMEOUT_MS doesn't cover it (it bounds the library's
/// own waits, not an application's call). Pass a timeout sized to the work and
/// check IsSuccess(), or AsyncInvoke()'s std::optional.
template <class RetType, class... Args>
class DelegateFreeAsyncWait<RetType(Args...)> : public DelegateFree<RetType(Args...)>, public IThreadInvoker {
public:
    typedef RetType(*FreeFunc)(Args...);
    using ClassType = DelegateFreeAsyncWait<RetType(Args...)>;
    using BaseType = DelegateFree<RetType(Args...)>;
    DMQ_DELEGATE_CAST_TO(ClassType, BaseType)

    static_assert(!(std::disjunction_v<trait::is_non_const_shared_ptr_reference<Args>...>),
        "Non-const std::shared_ptr reference/pointer arguments are not allowed");

    /// @brief Constructor to create a class instance.
    /// @param[in] func The target free function to store.
    /// @param[in] thread The execution thread to invoke `func`.
    /// @param[in] timeout The calling thread timeout for destination thread to
    /// invoke the target function. 
    DelegateFreeAsyncWait(FreeFunc func, IThread& thread, Duration timeout = WAIT_INFINITE) :
        BaseType(func) {
        Bind(func, thread, timeout);
    }

    /// @brief Copy constructor that creates a copy of the given instance.
    /// @details This constructor initializes a new object as a copy of the 
    /// provided `rhs` (right-hand side) object. The `rhs` object is used to 
    /// set the state of the new instance.
    /// @param[in] rhs The object to copy from.
    DelegateFreeAsyncWait(const ClassType& rhs) :
        BaseType(rhs) {
        Assign(rhs);
    }

    /// @brief Move constructor that transfers ownership of resources.
    /// @param[in] rhs The object to move from.
    DelegateFreeAsyncWait(ClassType&& rhs) noexcept :
        BaseType(std::move(rhs)), m_state(rhs.m_state) {
        rhs.Clear();
    }

    DelegateFreeAsyncWait() = default;

    /// @brief Bind a free function to the delegate.
    /// @details This method associates a free function (`func`) with the delegate. 
    /// Once the function is bound, the delegate can be used to invoke the function.
    /// @param[in] func The free function to bind to the delegate. This function must 
    /// match the signature of the delegate.
    /// @param[in] thread The execution thread to invoke `func`.
    /// @param[in] timeout The calling thread timeout for destination thread to
    /// invoke the target function. 
    void Bind(FreeFunc func, IThread& thread, Duration timeout = WAIT_INFINITE) {
        m_state.SetThread(&thread);
        m_state.SetTimeout(timeout);
        BaseType::Bind(func);
    }

    // <common_code>

    /// @brief Assigns the state of one object to another.
    /// @details Copy the state from the `rhs` (right-hand side) object to the
    /// current object.
    /// @param[in] rhs The object whose state is to be copied.
    void Assign(const ClassType& rhs) {
        m_state = rhs.m_state;
        m_retVal.reset();
        BaseType::Assign(rhs);
    }

    /// @brief Creates a copy of the current object.
    /// @details Clones the current instance of the class by creating a new object
    /// and copying the state of the current object to it. 
    /// @return A pointer to a new `ClassType` instance or nullptr if allocation fails.
    /// @post The caller is responsible for deleting the clone object and checking for 
    /// nullptr.
    virtual ClassType* Clone() const override {
        return new(std::nothrow) ClassType(*this);
    }

    /// @brief Assignment operator that assigns the state of one object to another.
    /// @param[in] rhs The object whose state is to be assigned to the current object.
    /// @return A reference to the current object.
    ClassType& operator=(const ClassType& rhs) {
        if (&rhs != this) {
            BaseType::operator=(rhs);
            Assign(rhs);
        }
        return *this;
    }

    /// @brief Move assignment operator that transfers ownership of resources.
    /// @param[in] rhs The object to move from.
    /// @return A reference to the current object.
    ClassType& operator=(ClassType&& rhs) noexcept {
        if (&rhs != this) {
            BaseType::operator=(std::move(rhs));
            m_state = rhs.m_state;    // Use the resource
            m_retVal.reset();
            rhs.Clear();
        }
        return *this;
    }

    /// @brief Clear the target function.
    virtual void operator=(std::nullptr_t) noexcept override {
        return this->Clear();
    }

    /// @brief Clear the target function and the last call's result, so
    /// `IsSuccess()` and `GetRetVal()` don't report a call made before.
    void Clear() noexcept {
        BaseType::Clear();
        const dmq::LockGuard<RecursiveMutex> lock(detail::AsyncWaitResultLock());
        m_state.SetSuccess(false);
        m_retVal.reset();
    }

    /// @brief Compares two delegate objects for equality.
    /// @param[in] rhs The `DelegateBase` object to compare with the current object.
    /// @return `true` if the two delegate objects are equal, `false` otherwise.
    virtual bool Equal(const DelegateBase& rhs) const override {
        auto derivedRhs = dmq::DelegateCast<ClassType>(rhs);
        return derivedRhs &&
            m_state.Equal(derivedRhs->m_state) &&
            BaseType::Equal(rhs);
    }

    /// Compares two delegate objects for equality.
    /// @return `true` if the objects are equal, `false` otherwise.
    bool operator==(const ClassType& rhs) const noexcept { return Equal(rhs); }

    /// Overload operator== to compare the delegate to nullptr
    /// @return `true` if delegate is null.
    virtual bool operator==(std::nullptr_t) const noexcept override {
        return this->Empty();
    }

    /// Overload operator!= to compare the delegate to nullptr
    /// @return `true` if delegate is not null.
    virtual bool operator!=(std::nullptr_t) const noexcept override {
        return !this->Empty();
    }

    /// Overload operator== to compare the delegate to nullptr
    /// @return `true` if delegate is null.
    friend bool operator==(std::nullptr_t, const ClassType& rhs) noexcept {
        return rhs.Empty();
    }

    /// Overload operator!= to compare the delegate to nullptr
    /// @return `true` if delegate is not null.
    friend bool operator!=(std::nullptr_t, const ClassType& rhs) noexcept {
        return !rhs.Empty();
    }

    /// @brief Invoke delegate function asynchronously and block for function return value.
    /// Called by the source thread.
    /// @details Invoke delegate function asynchronously and wait for the return value.
    /// This function is called by the source thread. Dispatches the delegate data into the 
    /// destination thread message queue. `Invoke()` must be called by the destination 
    /// thread to invoke the target function. Always safe to call.
    /// 
    /// If the destination thread invokes the function within `m_timeout`, the return 
    /// value is obtained from the destination thread function call. If `m_timeout` expires 
    /// before the destination thread starts the call, the target function is not invoked
    /// and a default return value is returned. If the call has already started when
    /// `m_timeout` expires, the caller waits for it to finish and gets its return value.
    /// Use `IsSuccess()` to check for success before using the return value. Alternatively, 
    /// use `AsyncInvoke()` and check the `std::optional` return value.
    /// 
    /// The `DelegateAsyncWaitMsg` does not duplicate and copy the function arguments into heap
    /// memory. The source thread waits on the destintation thread to complete, therefore argument
    /// data is shared between the source and destination threads and simultaneous access is prevented
    /// using a mutex.
    /// @param[in] args The function arguments, if any.
    /// @return The bound function return value, if any. Use `IsSuccess()` to determine if 
    /// the return value is valid before use.
    virtual RetType operator()(Args... args) override {
        // The result lives in locals, so concurrent callers sharing this instance
        // (e.g. one Signal emitted from two threads) each get their own return value.
        std::optional<RetStorage> retVal;
        bool success = DispatchWait(retVal, std::forward<Args>(args)...);
        SetLastResult(success, retVal);

        if constexpr (std::is_void<RetType>::value == false) {
            // Two returns, not success ? TakeRet() : RetType(): MSVC 2022 copies
            // a class-type ?: result (an extra temporary and destructor call)
            // instead of constructing it in place.
            if (success)
                return TakeRet(retVal);
            return RetType();
        }
    }

    /// @brief Invoke delegate function asynchronously and block for function return value.
    /// Called by the source thread. Always safe to call, including concurrently.
    /// @param[in] args The function arguments, if any.
    /// @return The bound function return value stored withing `std::optional`. Use
    /// `has_value()` to check if the the return value is valid. `value()` contains
    /// the target function return value.
    auto AsyncInvoke(Args... args) {
        std::optional<RetStorage> retVal;
        bool success = DispatchWait(retVal, std::forward<Args>(args)...);
        SetLastResult(success, retVal);

        if constexpr (std::is_void<RetType>::value == true) {
            return success ? std::optional<bool>(true) : std::optional<bool>();
        } else {
            return success ? std::optional<RetType>(TakeRet(retVal)) : std::optional<RetType>();
        }
    }

    /// @brief Invoke the delegate function on the destination thread. Called by the 
    /// destination thread.
    /// @details Each source thread call to `operator()` generate a call to `Invoke()` 
    /// on the destination thread. A lock is used to protect source and destination thread shared 
    /// data. A semaphore is used to signal the source thread when the destination thread 
    /// completes the target function call.
    /// 
    /// If source thread timeout expires and before the destination thread invokes the 
    /// target function, the target function is not called.
    /// @param[in] msg The delegate message created and sent within `operator()(Args... args)`.
    /// @return `true` if target function invoked or timeout expired; `false` if error. 
    virtual bool Invoke(std::shared_ptr<DelegateMsg> msg) override {
        static_assert(!(is_unique_ptr<RetType>::value), "std::unique_ptr return value not allowed");
        static_assert(!std::is_reference_v<RetType>,
            "Reference return values are not allowed on async-wait delegates (the caller would get a dangling reference)");
        static_assert(!(std::disjunction_v<std::is_rvalue_reference<Args>...>),
            "Rvalue reference (T&&) arguments are not allowed on async delegates");

        // Typecast the base pointer to back correct derived to instance
        auto delegateMsg = dmq::MsgCast<DelegateAsyncWaitMsg<Args...>>(msg);
        if (delegateMsg == nullptr)
            return false;

        // Protect data shared between source and destination threads
        const dmq::LockGuard<Mutex> lock(delegateMsg->GetLock());

        // Is the source thread waiting for the target function invoke to complete?
        if (delegateMsg->GetInvokerWaiting()) {
            // Signals the source thread when this scope exits, including via an exception
            // propagating out of the target function invoke below. Without this, a target
            // function that throws would leave the source thread blocked until timeout.
            struct SemaSignalGuard {
                Semaphore& sema;
                ~SemaSignalGuard() { sema.Signal(); }
            } semaSignalGuard{ delegateMsg->GetSema() };

            // Keep the target alive for the call. A shared_ptr-bound target that died
            // while the message was queued isn't called, and the call isn't a success.
            const auto pin = this->PinTarget();
            if (!pin)
                return true;

            // Does target function have a void return value?
            if constexpr (std::is_void<RetType>::value == true) {
                // Call the target with the message's stored arguments: a qualified, non-virtual
                // call, so there is no copy of the argument tuple and no virtual hop back through
                // operator(). Each argument is forwarded as declared: by-value arguments are moved
                // out of the message (each message is invoked exactly once), references bind to
                // the stored copies.
                std::apply([this](auto&... args) { this->BaseType::operator()(std::forward<Args>(args)...); },
                    delegateMsg->GetArgs());
            } else {
                // As above, and keep the return value (in this clone's typed slot).
                m_retVal.emplace(std::apply(
                    [this](auto&... args) -> RetType { return this->BaseType::operator()(std::forward<Args>(args)...); },
                    delegateMsg->GetArgs()));
            }

            // Only reached if the std::apply() call above did not throw
            delegateMsg->SetInvokeSucceeded(true);
        }
        return true;
    }

    /// Returns `true` if the last asynchronous call on this delegate succeeded.
    /// @return `true` if the target asynchronous function call succeeded. `false` if
    /// the timeout expired before the target function could be invoked.
    /// @note If several threads call this delegate concurrently, this reports whichever
    /// call finished last. Use `AsyncInvoke()`'s return value to get each call's own result.
    bool IsSuccess() noexcept { return m_state.IsSuccess(); }

    /// Get the asynchronous function return value of the last call on this delegate.
    /// @return The destination thread target function return value
    /// A default value if there is none (the last call failed, or there was no call yet).
    /// @note Same caveat as `IsSuccess()` for concurrent callers.
    RetType GetRetVal() {
        if constexpr (std::is_void<RetType>::value == false) {
            std::optional<RetStorage> copy;
            {
                const dmq::LockGuard<RecursiveMutex> lock(detail::AsyncWaitResultLock());
                copy = m_retVal;
            }
            return TakeRet(copy);
        }
    }
    /// @brief Get the destination thread that the target function is invoked on.
    /// @return The target thread.
    IThread* GetThread() noexcept { return m_state.GetThread(); }

    /// @brief Get the delegate message priority
    /// @return Delegate message priority
    Priority GetPriority() const noexcept { return m_state.GetPriority(); }
    void SetPriority(Priority priority) noexcept { m_state.SetPriority(priority); }

private:
    /// Return value storage type (std::optional can't hold void).
    using RetStorage = std::conditional_t<std::is_void<RetType>::value, bool, std::decay_t<RetType>>;

    /// Dispatch to the destination thread and wait (up to the timeout) for the call.
    /// @param[out] retVal The target function's return value, set when this returns `true`.
    /// @param[in] args The arguments for the target function.
    /// @return `true` if the target function was invoked and completed.
    bool DispatchWait(std::optional<RetStorage>& retVal, Args&&... args) {
        if (this->Empty())
            return false;
        IThread* thread = m_state.GetThread();
        if (!detail::AsyncWaitTargetReady(thread))
            return false;

        // Create a clone instance of this delegate. Erase to the non-templated
        // IThreadInvoker interface BEFORE constructing the shared_ptr (rather than
        // xmake_shared<ClassType>) so the shared_ptr control block is not templated
        // on RetType/Args... -- one control-block type is then shared across every
        // DelegateAsyncWait kind and signature instead of duplicated per signature.
        // `rawClone` stays valid for the whole function (kept alive by `delegate`)
        // and is used below to read back the clone's own result state.
        ClassType* rawClone = this->Clone();
        if (!rawClone)
            BAD_ALLOC();
        IThreadInvoker* invokerBase = rawClone;
        std::shared_ptr<IThreadInvoker> delegate(invokerBase, std::default_delete<IThreadInvoker>(), dmq::stl_allocator<IThreadInvoker>());

        bool success = detail::DispatchAsyncWait(delegate, *thread, m_state.GetPriority(),
            m_state.GetTimeout(), std::forward<Args>(args)...);
        if (success) {
            // Invoke() (running as the clone, on the destination thread) wrote the
            // target function's return value into the clone's own m_retVal.
            retVal = std::move(rawClone->m_retVal);
        }
        return success;
    }

    /// Move the value out of `v`, or return a default value if it holds none.
    /// No fault when empty: another thread's failed call on this delegate can
    /// empty the last result between that thread's IsSuccess() and GetRetVal().
    static RetType TakeRet(std::optional<RetStorage>& v) {
        if (v) return std::move(*v);
        return RetType();
    }

    /// Record a call's result as this delegate's last result, for IsSuccess()/GetRetVal().
    void SetLastResult(bool success, const std::optional<RetStorage>& retVal) {
        const dmq::LockGuard<RecursiveMutex> lock(detail::AsyncWaitResultLock());
        m_state.SetSuccess(success);
        m_retVal = retVal;
    }

    /// Destination thread, message priority, timeout, and whether the last async call
    /// succeeded. Not templated on Sig/TClass — see `detail::AsyncWaitDispatchState`.
    detail::AsyncWaitDispatchState m_state;

    /// Return value, typed so a large return type needs no heap allocation (std::any
    /// put anything over its small buffer on the global heap). On the per-call clone:
    /// that call's result, written by Invoke() on the destination thread and read by
    /// the caller after the message lock. On the caller's delegate: the last call's
    /// result for GetRetVal(), guarded by detail::AsyncWaitResultLock().
    std::optional<RetStorage> m_retVal;

    // </common_code>

public:
    /// @brief Orders by the target function, then by the dispatch state that
    /// `operator==` also compares (thread, priority, timeout), so a `std::set` keeps two delegates
    /// that `==` says differ.
    bool operator<(const ClassType& rhs) const {
        if (BaseType::operator<(rhs))
            return true;
        if (rhs.BaseType::operator<(*this))
            return false;
        return m_state.Less(rhs.m_state);
    }
};

template <class C, class R>
class DelegateMemberAsyncWait; // Not defined

/// @brief `DelegateMemberAsyncWait<>` class asynchronously block invokes a class member target function.
/// @tparam TClass The class type that contains the member function.
/// @tparam RetType The return type of the bound delegate function.
/// @tparam Args The argument types of the bound delegate function.
/// @note The default timeout is dmq::WAIT_INFINITE (1000 hours): a call to a
/// thread that is stuck, has exited or is waiting on the caller blocks the caller
/// with no error. DMQ_HANG_TIMEOUT_MS doesn't cover it (it bounds the library's
/// own waits, not an application's call). Pass a timeout sized to the work and
/// check IsSuccess(), or AsyncInvoke()'s std::optional.
template <class TClass, class RetType, class... Args>
class DelegateMemberAsyncWait<TClass, RetType(Args...)> : public DelegateMember<TClass, RetType(Args...)>, public IThreadInvoker {
public:
    typedef TClass* ObjectPtr;
    typedef std::shared_ptr<TClass> SharedPtr;
    typedef RetType(TClass::* MemberFunc)(Args...);
    typedef RetType(TClass::* ConstMemberFunc)(Args...) const;
    using ClassType = DelegateMemberAsyncWait<TClass, RetType(Args...)>;
    using BaseType = DelegateMember<TClass, RetType(Args...)>;
    DMQ_DELEGATE_CAST_TO(ClassType, BaseType)

    static_assert(!(std::disjunction_v<trait::is_non_const_shared_ptr_reference<Args>...>),
        "Non-const std::shared_ptr reference/pointer arguments are not allowed");

    /// @brief Constructor to create a class instance.
    /// @param[in] object The target object pointer to store.
    /// @param[in] func The target member function to store.
    /// @param[in] thread The execution thread to invoke `func`.
    /// @param[in] timeout The calling thread timeout for destination thread to
    /// invoke the target function. 
    DelegateMemberAsyncWait(SharedPtr object, MemberFunc func, IThread& thread, Duration timeout = WAIT_INFINITE) :
        BaseType(object, func) {
        Bind(object, func, thread, timeout);
    }

    /// @brief Constructor to create a class instance.
    /// @param[in] object The target object pointer to store.
    /// @param[in] func The target const member function to store.
    /// @param[in] thread The execution thread to invoke `func`.
    /// @param[in] timeout The calling thread timeout for destination thread to
    /// invoke the target function. 
    DelegateMemberAsyncWait(SharedPtr object, ConstMemberFunc func, IThread& thread, Duration timeout = WAIT_INFINITE) :
        BaseType(object, func) {
        Bind(object, func, thread, timeout);
    }

    /// @brief Constructor to create a class instance.
    /// @param[in] object The target object pointer to store.
    /// @param[in] func The target member function to store.
    /// @param[in] thread The execution thread to invoke `func`.
    /// @param[in] timeout The calling thread timeout for destination thread to
    /// invoke the target function. 
    DelegateMemberAsyncWait(ObjectPtr object, MemberFunc func, IThread& thread, Duration timeout = WAIT_INFINITE) :
        BaseType(object, func) {
        Bind(object, func, thread, timeout);
    }

    /// @brief Constructor to create a class instance.
    /// @param[in] object The target object pointer to store.
    /// @param[in] func The target const member function to store.
    /// @param[in] thread The execution thread to invoke `func`.
    /// @param[in] timeout The calling thread timeout for destination thread to
    /// invoke the target function. 
    DelegateMemberAsyncWait(ObjectPtr object, ConstMemberFunc func, IThread& thread, Duration timeout = WAIT_INFINITE) :
        BaseType(object, func) {
        Bind(object, func, thread, timeout);
    }

    /// @brief Copy constructor that creates a copy of the given instance.
    /// @details This constructor initializes a new object as a copy of the 
    /// provided `rhs` (right-hand side) object. The `rhs` object is used to 
    /// set the state of the new instance.
    /// @param[in] rhs The object to copy from.
    DelegateMemberAsyncWait(const ClassType& rhs) :
        BaseType(rhs) {
        Assign(rhs);
    }

    /// @brief Move constructor that transfers ownership of resources.
    /// @param[in] rhs The object to move from.
    DelegateMemberAsyncWait(ClassType&& rhs) noexcept :
        BaseType(std::move(rhs)), m_state(rhs.m_state) {
        rhs.Clear();
    }

    DelegateMemberAsyncWait() = default;

    /// @brief Bind a member function to the delegate.
    /// @details This method associates a member function (`func`) with the delegate. 
    /// Once the function is bound, the delegate can be used to invoke the function.
    /// @param[in] object The target object instance.
    /// @param[in] func The function to bind to the delegate. This function must match 
    /// the signature of the delegate.
    /// @param[in] thread The execution thread to invoke `func`.
    /// @param[in] timeout The calling thread timeout for destination thread to
    /// invoke the target function. 
    void Bind(SharedPtr object, MemberFunc func, IThread& thread, Duration timeout = WAIT_INFINITE) {
        m_state.SetThread(&thread);
        m_state.SetTimeout(timeout);
        BaseType::Bind(object, func);
    }

    /// @brief Bind a const member function to the delegate.
    /// @details This method associates a member function (`func`) with the delegate. 
    /// Once the function is bound, the delegate can be used to invoke the function.
    /// @param[in] object The target object instance.
    /// @param[in] func The member function to bind to the delegate. This function must 
    /// match the signature of the delegate.
    /// @param[in] thread The execution thread to invoke `func`.
    /// @param[in] timeout The calling thread timeout for destination thread to
    /// invoke the target function. 
    void Bind(SharedPtr object, ConstMemberFunc func, IThread& thread, Duration timeout = WAIT_INFINITE) {
        m_state.SetThread(&thread);
        m_state.SetTimeout(timeout);
        BaseType::Bind(object, func);
    }

    /// @brief Bind a member function to the delegate.
    /// @details This method associates a member function (`func`) with the delegate. 
    /// Once the function is bound, the delegate can be used to invoke the function.
    /// @param[in] object The target object instance.
    /// @param[in] func The function to bind to the delegate. This function must match 
    /// the signature of the delegate.
    /// @param[in] thread The execution thread to invoke `func`.
    /// @param[in] timeout The calling thread timeout for destination thread to
    /// invoke the target function. 
    void Bind(ObjectPtr object, MemberFunc func, IThread& thread, Duration timeout = WAIT_INFINITE) {
        m_state.SetThread(&thread);
        m_state.SetTimeout(timeout);
        BaseType::Bind(object, func);
    }

    /// @brief Bind a const member function to the delegate.
    /// @details This method associates a member function (`func`) with the delegate. 
    /// Once the function is bound, the delegate can be used to invoke the function.
    /// @param[in] object The target object instance.
    /// @param[in] func The member function to bind to the delegate. This function must 
    /// match the signature of the delegate.
    /// @param[in] thread The execution thread to invoke `func`.
    /// @param[in] timeout The calling thread timeout for destination thread to
    /// invoke the target function. 
    void Bind(ObjectPtr object, ConstMemberFunc func, IThread& thread, Duration timeout = WAIT_INFINITE) {
        m_state.SetThread(&thread);
        m_state.SetTimeout(timeout);
        BaseType::Bind(object, func);
    }

    // <common_code>

    /// @brief Assigns the state of one object to another.
    /// @details Copy the state from the `rhs` (right-hand side) object to the
    /// current object.
    /// @param[in] rhs The object whose state is to be copied.
    void Assign(const ClassType& rhs) {
        m_state = rhs.m_state;
        m_retVal.reset();
        BaseType::Assign(rhs);
    }

    /// @brief Creates a copy of the current object.
    /// @details Clones the current instance of the class by creating a new object
    /// and copying the state of the current object to it. 
    /// @return A pointer to a new `ClassType` instance or nullptr if allocation fails.
    /// @post The caller is responsible for deleting the clone object and checking for 
    /// nullptr.
    virtual ClassType* Clone() const override {
        return new(std::nothrow) ClassType(*this);
    }

    /// @brief Assignment operator that assigns the state of one object to another.
    /// @param[in] rhs The object whose state is to be assigned to the current object.
    /// @return A reference to the current object.
    ClassType& operator=(const ClassType& rhs) {
        if (&rhs != this) {
            BaseType::operator=(rhs);
            Assign(rhs);
        }
        return *this;
    }

    /// @brief Move assignment operator that transfers ownership of resources.
    /// @param[in] rhs The object to move from.
    /// @return A reference to the current object.
    ClassType& operator=(ClassType&& rhs) noexcept {
        if (&rhs != this) {
            BaseType::operator=(std::move(rhs));
            m_state = rhs.m_state;    // Use the resource
            m_retVal.reset();
            rhs.Clear();
        }
        return *this;
    }

    /// @brief Clear the target function.
    virtual void operator=(std::nullptr_t) noexcept override {
        return this->Clear();
    }

    /// @brief Clear the target function and the last call's result, so
    /// `IsSuccess()` and `GetRetVal()` don't report a call made before.
    void Clear() noexcept {
        BaseType::Clear();
        const dmq::LockGuard<RecursiveMutex> lock(detail::AsyncWaitResultLock());
        m_state.SetSuccess(false);
        m_retVal.reset();
    }

    /// @brief Compares two delegate objects for equality.
    /// @param[in] rhs The `DelegateBase` object to compare with the current object.
    /// @return `true` if the two delegate objects are equal, `false` otherwise.
    virtual bool Equal(const DelegateBase& rhs) const override {
        auto derivedRhs = dmq::DelegateCast<ClassType>(rhs);
        return derivedRhs &&
            m_state.Equal(derivedRhs->m_state) &&
            BaseType::Equal(rhs);
    }

    /// Compares two delegate objects for equality.
    /// @return `true` if the objects are equal, `false` otherwise.
    bool operator==(const ClassType& rhs) const noexcept { return Equal(rhs); }

    /// Overload operator== to compare the delegate to nullptr
    /// @return `true` if delegate is null.
    virtual bool operator==(std::nullptr_t) const noexcept override {
        return this->Empty();
    }

    /// Overload operator!= to compare the delegate to nullptr
    /// @return `true` if delegate is not null.
    virtual bool operator!=(std::nullptr_t) const noexcept override {
        return !this->Empty();
    }

    /// Overload operator== to compare the delegate to nullptr
    /// @return `true` if delegate is null.
    friend bool operator==(std::nullptr_t, const ClassType& rhs) noexcept {
        return rhs.Empty();
    }

    /// Overload operator!= to compare the delegate to nullptr
    /// @return `true` if delegate is not null.
    friend bool operator!=(std::nullptr_t, const ClassType& rhs) noexcept {
        return !rhs.Empty();
    }

    /// @brief Invoke delegate function asynchronously and block for function return value.
    /// Called by the source thread.
    /// @details Invoke delegate function asynchronously and wait for the return value.
    /// This function is called by the source thread. Dispatches the delegate data into the 
    /// destination thread message queue. `Invoke()` must be called by the destination 
    /// thread to invoke the target function. Always safe to call.
    /// 
    /// If the destination thread invokes the function within `m_timeout`, the return 
    /// value is obtained from the destination thread function call. If `m_timeout` expires 
    /// before the destination thread starts the call, the target function is not invoked
    /// and a default return value is returned. If the call has already started when
    /// `m_timeout` expires, the caller waits for it to finish and gets its return value.
    /// Use `IsSuccess()` to check for success before using the return value. Alternatively, 
    /// use `AsyncInvoke()` and check the `std::optional` return value.
    /// 
    /// The `DelegateAsyncWaitMsg` does not duplicate and copy the function arguments into heap
    /// memory. The source thread waits on the destintation thread to complete, therefore argument
    /// data is shared between the source and destination threads and simultaneous access is prevented
    /// using a mutex.
    /// @param[in] args The function arguments, if any.
    /// @return The bound function return value, if any. Use `IsSuccess()` to determine if 
    /// the return value is valid before use.
    virtual RetType operator()(Args... args) override {
        // The result lives in locals, so concurrent callers sharing this instance
        // (e.g. one Signal emitted from two threads) each get their own return value.
        std::optional<RetStorage> retVal;
        bool success = DispatchWait(retVal, std::forward<Args>(args)...);
        SetLastResult(success, retVal);

        if constexpr (std::is_void<RetType>::value == false) {
            // Two returns, not success ? TakeRet() : RetType(): MSVC 2022 copies
            // a class-type ?: result (an extra temporary and destructor call)
            // instead of constructing it in place.
            if (success)
                return TakeRet(retVal);
            return RetType();
        }
    }

    /// @brief Invoke delegate function asynchronously and block for function return value.
    /// Called by the source thread. Always safe to call, including concurrently.
    /// @param[in] args The function arguments, if any.
    /// @return The bound function return value stored withing `std::optional`. Use
    /// `has_value()` to check if the the return value is valid. `value()` contains
    /// the target function return value.
    auto AsyncInvoke(Args... args) {
        std::optional<RetStorage> retVal;
        bool success = DispatchWait(retVal, std::forward<Args>(args)...);
        SetLastResult(success, retVal);

        if constexpr (std::is_void<RetType>::value == true) {
            return success ? std::optional<bool>(true) : std::optional<bool>();
        } else {
            return success ? std::optional<RetType>(TakeRet(retVal)) : std::optional<RetType>();
        }
    }

    /// @brief Invoke the delegate function on the destination thread. Called by the 
    /// destination thread.
    /// @details Each source thread call to `operator()` generate a call to `Invoke()` 
    /// on the destination thread. A lock is used to protect source and destination thread shared 
    /// data. A semaphore is used to signal the source thread when the destination thread 
    /// completes the target function call.
    /// 
    /// If source thread timeout expires and before the destination thread invokes the 
    /// target function, the target function is not called.
    /// @param[in] msg The delegate message created and sent within `operator()(Args... args)`.
    /// @return `true` if target function invoked or timeout expired; `false` if error. 
    virtual bool Invoke(std::shared_ptr<DelegateMsg> msg) override {
        static_assert(!(is_unique_ptr<RetType>::value), "std::unique_ptr return value not allowed");
        static_assert(!std::is_reference_v<RetType>,
            "Reference return values are not allowed on async-wait delegates (the caller would get a dangling reference)");
        static_assert(!(std::disjunction_v<std::is_rvalue_reference<Args>...>),
            "Rvalue reference (T&&) arguments are not allowed on async delegates");

        // Typecast the base pointer to back correct derived to instance
        auto delegateMsg = dmq::MsgCast<DelegateAsyncWaitMsg<Args...>>(msg);
        if (delegateMsg == nullptr)
            return false;

        // Protect data shared between source and destination threads
        const dmq::LockGuard<Mutex> lock(delegateMsg->GetLock());

        // Is the source thread waiting for the target function invoke to complete?
        if (delegateMsg->GetInvokerWaiting()) {
            // Signals the source thread when this scope exits, including via an exception
            // propagating out of the target function invoke below. Without this, a target
            // function that throws would leave the source thread blocked until timeout.
            struct SemaSignalGuard {
                Semaphore& sema;
                ~SemaSignalGuard() { sema.Signal(); }
            } semaSignalGuard{ delegateMsg->GetSema() };

            // Keep the target alive for the call. A shared_ptr-bound target that died
            // while the message was queued isn't called, and the call isn't a success.
            const auto pin = this->PinTarget();
            if (!pin)
                return true;

            // Does target function have a void return value?
            if constexpr (std::is_void<RetType>::value == true) {
                // Call the target with the message's stored arguments: a qualified, non-virtual
                // call, so there is no copy of the argument tuple and no virtual hop back through
                // operator(). Each argument is forwarded as declared: by-value arguments are moved
                // out of the message (each message is invoked exactly once), references bind to
                // the stored copies.
                std::apply([this](auto&... args) { this->BaseType::operator()(std::forward<Args>(args)...); },
                    delegateMsg->GetArgs());
            } else {
                // As above, and keep the return value (in this clone's typed slot).
                m_retVal.emplace(std::apply(
                    [this](auto&... args) -> RetType { return this->BaseType::operator()(std::forward<Args>(args)...); },
                    delegateMsg->GetArgs()));
            }

            // Only reached if the std::apply() call above did not throw
            delegateMsg->SetInvokeSucceeded(true);
        }
        return true;
    }

    /// Returns `true` if the last asynchronous call on this delegate succeeded.
    /// @return `true` if the target asynchronous function call succeeded. `false` if
    /// the timeout expired before the target function could be invoked.
    /// @note If several threads call this delegate concurrently, this reports whichever
    /// call finished last. Use `AsyncInvoke()`'s return value to get each call's own result.
    bool IsSuccess() noexcept { return m_state.IsSuccess(); }

    /// Get the asynchronous function return value of the last call on this delegate.
    /// @return The destination thread target function return value
    /// A default value if there is none (the last call failed, or there was no call yet).
    /// @note Same caveat as `IsSuccess()` for concurrent callers.
    RetType GetRetVal() {
        if constexpr (std::is_void<RetType>::value == false) {
            std::optional<RetStorage> copy;
            {
                const dmq::LockGuard<RecursiveMutex> lock(detail::AsyncWaitResultLock());
                copy = m_retVal;
            }
            return TakeRet(copy);
        }
    }
    /// @brief Get the destination thread that the target function is invoked on.
    /// @return The target thread.
    IThread* GetThread() noexcept { return m_state.GetThread(); }

    /// @brief Get the delegate message priority
    /// @return Delegate message priority
    Priority GetPriority() const noexcept { return m_state.GetPriority(); }
    void SetPriority(Priority priority) noexcept { m_state.SetPriority(priority); }

private:
    /// Return value storage type (std::optional can't hold void).
    using RetStorage = std::conditional_t<std::is_void<RetType>::value, bool, std::decay_t<RetType>>;

    /// Dispatch to the destination thread and wait (up to the timeout) for the call.
    /// @param[out] retVal The target function's return value, set when this returns `true`.
    /// @param[in] args The arguments for the target function.
    /// @return `true` if the target function was invoked and completed.
    bool DispatchWait(std::optional<RetStorage>& retVal, Args&&... args) {
        if (this->Empty())
            return false;
        IThread* thread = m_state.GetThread();
        if (!detail::AsyncWaitTargetReady(thread))
            return false;

        // Create a clone instance of this delegate. Erase to the non-templated
        // IThreadInvoker interface BEFORE constructing the shared_ptr (rather than
        // xmake_shared<ClassType>) so the shared_ptr control block is not templated
        // on RetType/Args... -- one control-block type is then shared across every
        // DelegateAsyncWait kind and signature instead of duplicated per signature.
        // `rawClone` stays valid for the whole function (kept alive by `delegate`)
        // and is used below to read back the clone's own result state.
        ClassType* rawClone = this->Clone();
        if (!rawClone)
            BAD_ALLOC();
        IThreadInvoker* invokerBase = rawClone;
        std::shared_ptr<IThreadInvoker> delegate(invokerBase, std::default_delete<IThreadInvoker>(), dmq::stl_allocator<IThreadInvoker>());

        bool success = detail::DispatchAsyncWait(delegate, *thread, m_state.GetPriority(),
            m_state.GetTimeout(), std::forward<Args>(args)...);
        if (success) {
            // Invoke() (running as the clone, on the destination thread) wrote the
            // target function's return value into the clone's own m_retVal.
            retVal = std::move(rawClone->m_retVal);
        }
        return success;
    }

    /// Move the value out of `v`, or return a default value if it holds none.
    /// No fault when empty: another thread's failed call on this delegate can
    /// empty the last result between that thread's IsSuccess() and GetRetVal().
    static RetType TakeRet(std::optional<RetStorage>& v) {
        if (v) return std::move(*v);
        return RetType();
    }

    /// Record a call's result as this delegate's last result, for IsSuccess()/GetRetVal().
    void SetLastResult(bool success, const std::optional<RetStorage>& retVal) {
        const dmq::LockGuard<RecursiveMutex> lock(detail::AsyncWaitResultLock());
        m_state.SetSuccess(success);
        m_retVal = retVal;
    }

    /// Destination thread, message priority, timeout, and whether the last async call
    /// succeeded. Not templated on Sig/TClass — see `detail::AsyncWaitDispatchState`.
    detail::AsyncWaitDispatchState m_state;

    /// Return value, typed so a large return type needs no heap allocation (std::any
    /// put anything over its small buffer on the global heap). On the per-call clone:
    /// that call's result, written by Invoke() on the destination thread and read by
    /// the caller after the message lock. On the caller's delegate: the last call's
    /// result for GetRetVal(), guarded by detail::AsyncWaitResultLock().
    std::optional<RetStorage> m_retVal;

    // </common_code>
};

template <class C, class R>
class DelegateMemberAsyncWaitSp; // Not defined

/// @brief `DelegateMemberAsyncWaitSp<>` class asynchronously block invokes a class member target function
/// using a weak/shared pointer semantics.
/// @tparam TClass The class type that contains the member function.
/// @tparam RetType The return type of the bound delegate function.
/// @tparam Args The argument types of the bound delegate function.
/// @note The default timeout is dmq::WAIT_INFINITE (1000 hours): a call to a
/// thread that is stuck, has exited or is waiting on the caller blocks the caller
/// with no error. DMQ_HANG_TIMEOUT_MS doesn't cover it (it bounds the library's
/// own waits, not an application's call). Pass a timeout sized to the work and
/// check IsSuccess(), or AsyncInvoke()'s std::optional.
template <class TClass, class RetType, class... Args>
class DelegateMemberAsyncWaitSp<TClass, RetType(Args...)> : public DelegateMemberSp<TClass, RetType(Args...)>, public IThreadInvoker {
public:
    using SharedPtr = std::shared_ptr<TClass>;
    using MemberFunc = RetType(TClass::*)(Args...);
    using ConstMemberFunc = RetType(TClass::*)(Args...) const;
    using ClassType = DelegateMemberAsyncWaitSp<TClass, RetType(Args...)>;
    using BaseType = DelegateMemberSp<TClass, RetType(Args...)>;
    DMQ_DELEGATE_CAST_TO(ClassType, BaseType)

    static_assert(!(std::disjunction_v<trait::is_non_const_shared_ptr_reference<Args>...>),
        "Non-const std::shared_ptr reference/pointer arguments are not allowed");

    /// @brief Constructor for non-const member function
    DelegateMemberAsyncWaitSp(SharedPtr object, MemberFunc func, IThread& thread, Duration timeout = WAIT_INFINITE) :
        BaseType(object, func) {
        Bind(object, func, thread, timeout);
    }

    /// @brief Constructor for const member function
    DelegateMemberAsyncWaitSp(SharedPtr object, ConstMemberFunc func, IThread& thread, Duration timeout = WAIT_INFINITE) :
        BaseType(object, func) {
        Bind(object, func, thread, timeout);
    }

    /// @brief Copy constructor
    DelegateMemberAsyncWaitSp(const ClassType& rhs) :
        BaseType(rhs) {
        Assign(rhs);
    }

    /// @brief Move constructor
    DelegateMemberAsyncWaitSp(ClassType&& rhs) noexcept :
        BaseType(std::move(rhs)), m_state(rhs.m_state) {
        rhs.Clear();
    }

    DelegateMemberAsyncWaitSp() = default;

    /// @brief Bind a non-const member function
    void Bind(SharedPtr object, MemberFunc func, IThread& thread, Duration timeout = WAIT_INFINITE) {
        m_state.SetThread(&thread);
        m_state.SetTimeout(timeout);
        BaseType::Bind(object, func);
    }

    /// @brief Bind a const member function
    void Bind(SharedPtr object, ConstMemberFunc func, IThread& thread, Duration timeout = WAIT_INFINITE) {
        m_state.SetThread(&thread);
        m_state.SetTimeout(timeout);
        BaseType::Bind(object, func);
    }

    // <common_code>

    /// @brief Assigns the state of one object to another.
    /// @details Copy the state from the `rhs` (right-hand side) object to the
    /// current object.
    /// @param[in] rhs The object whose state is to be copied.
    void Assign(const ClassType& rhs) {
        m_state = rhs.m_state;
        m_retVal.reset();
        BaseType::Assign(rhs);
    }

    /// @brief Creates a copy of the current object.
    /// @details Clones the current instance of the class by creating a new object
    /// and copying the state of the current object to it. 
    /// @return A pointer to a new `ClassType` instance or nullptr if allocation fails.
    /// @post The caller is responsible for deleting the clone object and checking for 
    /// nullptr.
    virtual ClassType* Clone() const override {
        return new(std::nothrow) ClassType(*this);
    }

    /// @brief Assignment operator that assigns the state of one object to another.
    /// @param[in] rhs The object whose state is to be assigned to the current object.
    /// @return A reference to the current object.
    ClassType& operator=(const ClassType& rhs) {
        if (&rhs != this) {
            BaseType::operator=(rhs);
            Assign(rhs);
        }
        return *this;
    }

    /// @brief Move assignment operator that transfers ownership of resources.
    /// @param[in] rhs The object to move from.
    /// @return A reference to the current object.
    ClassType& operator=(ClassType&& rhs) noexcept {
        if (&rhs != this) {
            BaseType::operator=(std::move(rhs));
            m_state = rhs.m_state;    // Use the resource
            m_retVal.reset();
            rhs.Clear();
        }
        return *this;
    }

    /// @brief Clear the target function.
    virtual void operator=(std::nullptr_t) noexcept override {
        return this->Clear();
    }

    /// @brief Clear the target function and the last call's result, so
    /// `IsSuccess()` and `GetRetVal()` don't report a call made before.
    void Clear() noexcept {
        BaseType::Clear();
        const dmq::LockGuard<RecursiveMutex> lock(detail::AsyncWaitResultLock());
        m_state.SetSuccess(false);
        m_retVal.reset();
    }

    /// @brief Compares two delegate objects for equality.
    /// @param[in] rhs The `DelegateBase` object to compare with the current object.
    /// @return `true` if the two delegate objects are equal, `false` otherwise.
    virtual bool Equal(const DelegateBase& rhs) const override {
        auto derivedRhs = dmq::DelegateCast<ClassType>(rhs);
        return derivedRhs &&
            m_state.Equal(derivedRhs->m_state) &&
            BaseType::Equal(rhs);
    }

    /// Compares two delegate objects for equality.
    /// @return `true` if the objects are equal, `false` otherwise.
    bool operator==(const ClassType& rhs) const noexcept { return Equal(rhs); }

    /// Overload operator== to compare the delegate to nullptr
    /// @return `true` if delegate is null.
    virtual bool operator==(std::nullptr_t) const noexcept override {
        return this->Empty();
    }

    /// Overload operator!= to compare the delegate to nullptr
    /// @return `true` if delegate is not null.
    virtual bool operator!=(std::nullptr_t) const noexcept override {
        return !this->Empty();
    }

    /// Overload operator== to compare the delegate to nullptr
    /// @return `true` if delegate is null.
    friend bool operator==(std::nullptr_t, const ClassType& rhs) noexcept {
        return rhs.Empty();
    }

    /// Overload operator!= to compare the delegate to nullptr
    /// @return `true` if delegate is not null.
    friend bool operator!=(std::nullptr_t, const ClassType& rhs) noexcept {
        return !rhs.Empty();
    }

    /// @brief Invoke delegate function asynchronously and block for function return value.
    /// Called by the source thread.
    /// @details Invoke delegate function asynchronously and wait for the return value.
    /// This function is called by the source thread. Dispatches the delegate data into the 
    /// destination thread message queue. `Invoke()` must be called by the destination 
    /// thread to invoke the target function. Always safe to call.
    /// 
    /// If the destination thread invokes the function within `m_timeout`, the return 
    /// value is obtained from the destination thread function call. If `m_timeout` expires 
    /// before the destination thread starts the call, the target function is not invoked
    /// and a default return value is returned. If the call has already started when
    /// `m_timeout` expires, the caller waits for it to finish and gets its return value.
    /// Use `IsSuccess()` to check for success before using the return value. Alternatively, 
    /// use `AsyncInvoke()` and check the `std::optional` return value.
    /// 
    /// The `DelegateAsyncWaitMsg` does not duplicate and copy the function arguments into heap
    /// memory. The source thread waits on the destintation thread to complete, therefore argument
    /// data is shared between the source and destination threads and simultaneous access is prevented
    /// using a mutex.
    /// @param[in] args The function arguments, if any.
    /// @return The bound function return value, if any. Use `IsSuccess()` to determine if 
    /// the return value is valid before use.
    virtual RetType operator()(Args... args) override {
        // The result lives in locals, so concurrent callers sharing this instance
        // (e.g. one Signal emitted from two threads) each get their own return value.
        std::optional<RetStorage> retVal;
        bool success = DispatchWait(retVal, std::forward<Args>(args)...);
        SetLastResult(success, retVal);

        if constexpr (std::is_void<RetType>::value == false) {
            // Two returns, not success ? TakeRet() : RetType(): MSVC 2022 copies
            // a class-type ?: result (an extra temporary and destructor call)
            // instead of constructing it in place.
            if (success)
                return TakeRet(retVal);
            return RetType();
        }
    }

    /// @brief Invoke delegate function asynchronously and block for function return value.
    /// Called by the source thread. Always safe to call, including concurrently.
    /// @param[in] args The function arguments, if any.
    /// @return The bound function return value stored withing `std::optional`. Use
    /// `has_value()` to check if the the return value is valid. `value()` contains
    /// the target function return value.
    auto AsyncInvoke(Args... args) {
        std::optional<RetStorage> retVal;
        bool success = DispatchWait(retVal, std::forward<Args>(args)...);
        SetLastResult(success, retVal);

        if constexpr (std::is_void<RetType>::value == true) {
            return success ? std::optional<bool>(true) : std::optional<bool>();
        } else {
            return success ? std::optional<RetType>(TakeRet(retVal)) : std::optional<RetType>();
        }
    }

    /// @brief Invoke the delegate function on the destination thread. Called by the 
    /// destination thread.
    /// @details Each source thread call to `operator()` generate a call to `Invoke()` 
    /// on the destination thread. A lock is used to protect source and destination thread shared 
    /// data. A semaphore is used to signal the source thread when the destination thread 
    /// completes the target function call.
    /// 
    /// If source thread timeout expires and before the destination thread invokes the 
    /// target function, the target function is not called.
    /// @param[in] msg The delegate message created and sent within `operator()(Args... args)`.
    /// @return `true` if target function invoked or timeout expired; `false` if error. 
    virtual bool Invoke(std::shared_ptr<DelegateMsg> msg) override {
        static_assert(!(is_unique_ptr<RetType>::value), "std::unique_ptr return value not allowed");
        static_assert(!std::is_reference_v<RetType>,
            "Reference return values are not allowed on async-wait delegates (the caller would get a dangling reference)");
        static_assert(!(std::disjunction_v<std::is_rvalue_reference<Args>...>),
            "Rvalue reference (T&&) arguments are not allowed on async delegates");

        // Typecast the base pointer to back correct derived to instance
        auto delegateMsg = dmq::MsgCast<DelegateAsyncWaitMsg<Args...>>(msg);
        if (delegateMsg == nullptr)
            return false;

        // Protect data shared between source and destination threads
        const dmq::LockGuard<Mutex> lock(delegateMsg->GetLock());

        // Is the source thread waiting for the target function invoke to complete?
        if (delegateMsg->GetInvokerWaiting()) {
            // Signals the source thread when this scope exits, including via an exception
            // propagating out of the target function invoke below. Without this, a target
            // function that throws would leave the source thread blocked until timeout.
            struct SemaSignalGuard {
                Semaphore& sema;
                ~SemaSignalGuard() { sema.Signal(); }
            } semaSignalGuard{ delegateMsg->GetSema() };

            // Keep the target alive for the call. A shared_ptr-bound target that died
            // while the message was queued isn't called, and the call isn't a success.
            const auto pin = this->PinTarget();
            if (!pin)
                return true;

            // Does target function have a void return value?
            if constexpr (std::is_void<RetType>::value == true) {
                // Call the target with the message's stored arguments: a qualified, non-virtual
                // call, so there is no copy of the argument tuple and no virtual hop back through
                // operator(). Each argument is forwarded as declared: by-value arguments are moved
                // out of the message (each message is invoked exactly once), references bind to
                // the stored copies.
                std::apply([this](auto&... args) { this->BaseType::operator()(std::forward<Args>(args)...); },
                    delegateMsg->GetArgs());
            } else {
                // As above, and keep the return value (in this clone's typed slot).
                m_retVal.emplace(std::apply(
                    [this](auto&... args) -> RetType { return this->BaseType::operator()(std::forward<Args>(args)...); },
                    delegateMsg->GetArgs()));
            }

            // Only reached if the std::apply() call above did not throw
            delegateMsg->SetInvokeSucceeded(true);
        }
        return true;
    }

    /// Returns `true` if the last asynchronous call on this delegate succeeded.
    /// @return `true` if the target asynchronous function call succeeded. `false` if
    /// the timeout expired before the target function could be invoked.
    /// @note If several threads call this delegate concurrently, this reports whichever
    /// call finished last. Use `AsyncInvoke()`'s return value to get each call's own result.
    bool IsSuccess() noexcept { return m_state.IsSuccess(); }

    /// Get the asynchronous function return value of the last call on this delegate.
    /// @return The destination thread target function return value
    /// A default value if there is none (the last call failed, or there was no call yet).
    /// @note Same caveat as `IsSuccess()` for concurrent callers.
    RetType GetRetVal() {
        if constexpr (std::is_void<RetType>::value == false) {
            std::optional<RetStorage> copy;
            {
                const dmq::LockGuard<RecursiveMutex> lock(detail::AsyncWaitResultLock());
                copy = m_retVal;
            }
            return TakeRet(copy);
        }
    }
    /// @brief Get the destination thread that the target function is invoked on.
    /// @return The target thread.
    IThread* GetThread() noexcept { return m_state.GetThread(); }

    /// @brief Get the delegate message priority
    /// @return Delegate message priority
    Priority GetPriority() const noexcept { return m_state.GetPriority(); }
    void SetPriority(Priority priority) noexcept { m_state.SetPriority(priority); }

private:
    /// Return value storage type (std::optional can't hold void).
    using RetStorage = std::conditional_t<std::is_void<RetType>::value, bool, std::decay_t<RetType>>;

    /// Dispatch to the destination thread and wait (up to the timeout) for the call.
    /// @param[out] retVal The target function's return value, set when this returns `true`.
    /// @param[in] args The arguments for the target function.
    /// @return `true` if the target function was invoked and completed.
    bool DispatchWait(std::optional<RetStorage>& retVal, Args&&... args) {
        if (this->Empty())
            return false;
        IThread* thread = m_state.GetThread();
        if (!detail::AsyncWaitTargetReady(thread))
            return false;

        // Create a clone instance of this delegate. Erase to the non-templated
        // IThreadInvoker interface BEFORE constructing the shared_ptr (rather than
        // xmake_shared<ClassType>) so the shared_ptr control block is not templated
        // on RetType/Args... -- one control-block type is then shared across every
        // DelegateAsyncWait kind and signature instead of duplicated per signature.
        // `rawClone` stays valid for the whole function (kept alive by `delegate`)
        // and is used below to read back the clone's own result state.
        ClassType* rawClone = this->Clone();
        if (!rawClone)
            BAD_ALLOC();
        IThreadInvoker* invokerBase = rawClone;
        std::shared_ptr<IThreadInvoker> delegate(invokerBase, std::default_delete<IThreadInvoker>(), dmq::stl_allocator<IThreadInvoker>());

        bool success = detail::DispatchAsyncWait(delegate, *thread, m_state.GetPriority(),
            m_state.GetTimeout(), std::forward<Args>(args)...);
        if (success) {
            // Invoke() (running as the clone, on the destination thread) wrote the
            // target function's return value into the clone's own m_retVal.
            retVal = std::move(rawClone->m_retVal);
        }
        return success;
    }

    /// Move the value out of `v`, or return a default value if it holds none.
    /// No fault when empty: another thread's failed call on this delegate can
    /// empty the last result between that thread's IsSuccess() and GetRetVal().
    static RetType TakeRet(std::optional<RetStorage>& v) {
        if (v) return std::move(*v);
        return RetType();
    }

    /// Record a call's result as this delegate's last result, for IsSuccess()/GetRetVal().
    void SetLastResult(bool success, const std::optional<RetStorage>& retVal) {
        const dmq::LockGuard<RecursiveMutex> lock(detail::AsyncWaitResultLock());
        m_state.SetSuccess(success);
        m_retVal = retVal;
    }

    /// Destination thread, message priority, timeout, and whether the last async call
    /// succeeded. Not templated on Sig/TClass — see `detail::AsyncWaitDispatchState`.
    detail::AsyncWaitDispatchState m_state;

    /// Return value, typed so a large return type needs no heap allocation (std::any
    /// put anything over its small buffer on the global heap). On the per-call clone:
    /// that call's result, written by Invoke() on the destination thread and read by
    /// the caller after the message lock. On the caller's delegate: the last call's
    /// result for GetRetVal(), guarded by detail::AsyncWaitResultLock().
    std::optional<RetStorage> m_retVal;

    // </common_code>
};

template <class R>
class DelegateFunctionAsyncWait; // Not defined

/// @brief `DelegateFunctionAsyncWait<>` class asynchronously block invokes a std::function target function.
/// 
/// See `DelegateFunction<>` base class for important usage limitations.
/// 
/// @tparam RetType The return type of the bound delegate function.
/// @tparam Args The argument types of the bound delegate function.
/// @note The default timeout is dmq::WAIT_INFINITE (1000 hours): a call to a
/// thread that is stuck, has exited or is waiting on the caller blocks the caller
/// with no error. DMQ_HANG_TIMEOUT_MS doesn't cover it (it bounds the library's
/// own waits, not an application's call). Pass a timeout sized to the work and
/// check IsSuccess(), or AsyncInvoke()'s std::optional.
template <class RetType, class... Args>
class DelegateFunctionAsyncWait<RetType(Args...)> : public DelegateFunction<RetType(Args...)>, public IThreadInvoker {
public:
    using FunctionType = std::function<RetType(Args...)>;
    using ClassType = DelegateFunctionAsyncWait<RetType(Args...)>;
    using BaseType = DelegateFunction<RetType(Args...)>;
    DMQ_DELEGATE_CAST_TO(ClassType, BaseType)

    static_assert(!(std::disjunction_v<trait::is_non_const_shared_ptr_reference<Args>...>),
        "Non-const std::shared_ptr reference/pointer arguments are not allowed");

    /// @brief Constructor to create a class instance.
    /// @param[in] func The target `std::function` to store.
    /// @param[in] thread The execution thread to invoke `func`.
    /// @param[in] timeout The calling thread timeout for destination thread to
    /// invoke the target function. 
    DelegateFunctionAsyncWait(FunctionType func, IThread& thread, Duration timeout = WAIT_INFINITE) :
        BaseType(func) {
        Bind(func, thread, timeout);
    }

    /// @brief Copy constructor that creates a copy of the given instance.
    /// @details This constructor initializes a new object as a copy of the 
    /// provided `rhs` (right-hand side) object. The `rhs` object is used to 
    /// set the state of the new instance.
    /// @param[in] rhs The object to copy from.
    DelegateFunctionAsyncWait(const ClassType& rhs) :
        BaseType(rhs) {
        Assign(rhs);
    }

    /// @brief Move constructor that transfers ownership of resources.
    /// @param[in] rhs The object to move from.
    DelegateFunctionAsyncWait(ClassType&& rhs) noexcept :
        BaseType(std::move(rhs)), m_state(rhs.m_state) {
        rhs.Clear();
    }

    DelegateFunctionAsyncWait() = default;

    /// @brief Bind a `std::function` to the delegate.
    /// @details This method associates a member function (`func`) with the delegate. 
    /// Once the function is bound, the delegate can be used to invoke the function.
    /// @param[in] func The `std::function` to bind to the delegate. This function must match 
    /// the signature of the delegate.
    /// @param[in] thread The execution thread to invoke `func`.
    /// @param[in] timeout The calling thread timeout for destination thread to
    /// invoke the target function. 
    void Bind(FunctionType func, IThread& thread, Duration timeout = WAIT_INFINITE) {
        m_state.SetThread(&thread);
        m_state.SetTimeout(timeout);
        BaseType::Bind(func);
    }

    // <common_code>

    /// @brief Assigns the state of one object to another.
    /// @details Copy the state from the `rhs` (right-hand side) object to the
    /// current object.
    /// @param[in] rhs The object whose state is to be copied.
    void Assign(const ClassType& rhs) {
        m_state = rhs.m_state;
        m_retVal.reset();
        BaseType::Assign(rhs);
    }

    /// @brief Creates a copy of the current object.
    /// @details Clones the current instance of the class by creating a new object
    /// and copying the state of the current object to it. 
    /// @return A pointer to a new `ClassType` instance or nullptr if allocation fails.
    /// @post The caller is responsible for deleting the clone object and checking for 
    /// nullptr.
    virtual ClassType* Clone() const override {
        return new(std::nothrow) ClassType(*this);
    }

    /// @brief Assignment operator that assigns the state of one object to another.
    /// @param[in] rhs The object whose state is to be assigned to the current object.
    /// @return A reference to the current object.
    ClassType& operator=(const ClassType& rhs) {
        if (&rhs != this) {
            BaseType::operator=(rhs);
            Assign(rhs);
        }
        return *this;
    }

    /// @brief Move assignment operator that transfers ownership of resources.
    /// @param[in] rhs The object to move from.
    /// @return A reference to the current object.
    ClassType& operator=(ClassType&& rhs) noexcept {
        if (&rhs != this) {
            BaseType::operator=(std::move(rhs));
            m_state = rhs.m_state;    // Use the resource
            m_retVal.reset();
            rhs.Clear();
        }
        return *this;
    }

    /// @brief Clear the target function.
    virtual void operator=(std::nullptr_t) noexcept override {
        return this->Clear();
    }

    /// @brief Clear the target function and the last call's result, so
    /// `IsSuccess()` and `GetRetVal()` don't report a call made before.
    void Clear() noexcept {
        BaseType::Clear();
        const dmq::LockGuard<RecursiveMutex> lock(detail::AsyncWaitResultLock());
        m_state.SetSuccess(false);
        m_retVal.reset();
    }

    /// @brief Compares two delegate objects for equality.
    /// @param[in] rhs The `DelegateBase` object to compare with the current object.
    /// @return `true` if the two delegate objects are equal, `false` otherwise.
    virtual bool Equal(const DelegateBase& rhs) const override {
        auto derivedRhs = dmq::DelegateCast<ClassType>(rhs);
        return derivedRhs &&
            m_state.Equal(derivedRhs->m_state) &&
            BaseType::Equal(rhs);
    }

    /// Compares two delegate objects for equality.
    /// @return `true` if the objects are equal, `false` otherwise.
    bool operator==(const ClassType& rhs) const noexcept { return Equal(rhs); }

    /// Overload operator== to compare the delegate to nullptr
    /// @return `true` if delegate is null.
    virtual bool operator==(std::nullptr_t) const noexcept override {
        return this->Empty();
    }

    /// Overload operator!= to compare the delegate to nullptr
    /// @return `true` if delegate is not null.
    virtual bool operator!=(std::nullptr_t) const noexcept override {
        return !this->Empty();
    }

    /// Overload operator== to compare the delegate to nullptr
    /// @return `true` if delegate is null.
    friend bool operator==(std::nullptr_t, const ClassType& rhs) noexcept {
        return rhs.Empty();
    }

    /// Overload operator!= to compare the delegate to nullptr
    /// @return `true` if delegate is not null.
    friend bool operator!=(std::nullptr_t, const ClassType& rhs) noexcept {
        return !rhs.Empty();
    }

    /// @brief Invoke delegate function asynchronously and block for function return value.
    /// Called by the source thread.
    /// @details Invoke delegate function asynchronously and wait for the return value.
    /// This function is called by the source thread. Dispatches the delegate data into the 
    /// destination thread message queue. `Invoke()` must be called by the destination 
    /// thread to invoke the target function. Always safe to call.
    /// 
    /// If the destination thread invokes the function within `m_timeout`, the return 
    /// value is obtained from the destination thread function call. If `m_timeout` expires 
    /// before the destination thread starts the call, the target function is not invoked
    /// and a default return value is returned. If the call has already started when
    /// `m_timeout` expires, the caller waits for it to finish and gets its return value.
    /// Use `IsSuccess()` to check for success before using the return value. Alternatively, 
    /// use `AsyncInvoke()` and check the `std::optional` return value.
    /// 
    /// The `DelegateAsyncWaitMsg` does not duplicate and copy the function arguments into heap
    /// memory. The source thread waits on the destintation thread to complete, therefore argument
    /// data is shared between the source and destination threads and simultaneous access is prevented
    /// using a mutex.
    /// @param[in] args The function arguments, if any.
    /// @return The bound function return value, if any. Use `IsSuccess()` to determine if 
    /// the return value is valid before use.
    virtual RetType operator()(Args... args) override {
        // The result lives in locals, so concurrent callers sharing this instance
        // (e.g. one Signal emitted from two threads) each get their own return value.
        std::optional<RetStorage> retVal;
        bool success = DispatchWait(retVal, std::forward<Args>(args)...);
        SetLastResult(success, retVal);

        if constexpr (std::is_void<RetType>::value == false) {
            // Two returns, not success ? TakeRet() : RetType(): MSVC 2022 copies
            // a class-type ?: result (an extra temporary and destructor call)
            // instead of constructing it in place.
            if (success)
                return TakeRet(retVal);
            return RetType();
        }
    }

    /// @brief Invoke delegate function asynchronously and block for function return value.
    /// Called by the source thread. Always safe to call, including concurrently.
    /// @param[in] args The function arguments, if any.
    /// @return The bound function return value stored withing `std::optional`. Use
    /// `has_value()` to check if the the return value is valid. `value()` contains
    /// the target function return value.
    auto AsyncInvoke(Args... args) {
        std::optional<RetStorage> retVal;
        bool success = DispatchWait(retVal, std::forward<Args>(args)...);
        SetLastResult(success, retVal);

        if constexpr (std::is_void<RetType>::value == true) {
            return success ? std::optional<bool>(true) : std::optional<bool>();
        } else {
            return success ? std::optional<RetType>(TakeRet(retVal)) : std::optional<RetType>();
        }
    }

    /// @brief Invoke the delegate function on the destination thread. Called by the 
    /// destination thread.
    /// @details Each source thread call to `operator()` generate a call to `Invoke()` 
    /// on the destination thread. A lock is used to protect source and destination thread shared 
    /// data. A semaphore is used to signal the source thread when the destination thread 
    /// completes the target function call.
    /// 
    /// If source thread timeout expires and before the destination thread invokes the 
    /// target function, the target function is not called.
    /// @param[in] msg The delegate message created and sent within `operator()(Args... args)`.
    /// @return `true` if target function invoked or timeout expired; `false` if error. 
    virtual bool Invoke(std::shared_ptr<DelegateMsg> msg) override {
        static_assert(!(is_unique_ptr<RetType>::value), "std::unique_ptr return value not allowed");
        static_assert(!std::is_reference_v<RetType>,
            "Reference return values are not allowed on async-wait delegates (the caller would get a dangling reference)");
        static_assert(!(std::disjunction_v<std::is_rvalue_reference<Args>...>),
            "Rvalue reference (T&&) arguments are not allowed on async delegates");

        // Typecast the base pointer to back correct derived to instance
        auto delegateMsg = dmq::MsgCast<DelegateAsyncWaitMsg<Args...>>(msg);
        if (delegateMsg == nullptr)
            return false;

        // Protect data shared between source and destination threads
        const dmq::LockGuard<Mutex> lock(delegateMsg->GetLock());

        // Is the source thread waiting for the target function invoke to complete?
        if (delegateMsg->GetInvokerWaiting()) {
            // Signals the source thread when this scope exits, including via an exception
            // propagating out of the target function invoke below. Without this, a target
            // function that throws would leave the source thread blocked until timeout.
            struct SemaSignalGuard {
                Semaphore& sema;
                ~SemaSignalGuard() { sema.Signal(); }
            } semaSignalGuard{ delegateMsg->GetSema() };

            // Keep the target alive for the call. A shared_ptr-bound target that died
            // while the message was queued isn't called, and the call isn't a success.
            const auto pin = this->PinTarget();
            if (!pin)
                return true;

            // Does target function have a void return value?
            if constexpr (std::is_void<RetType>::value == true) {
                // Call the target with the message's stored arguments: a qualified, non-virtual
                // call, so there is no copy of the argument tuple and no virtual hop back through
                // operator(). Each argument is forwarded as declared: by-value arguments are moved
                // out of the message (each message is invoked exactly once), references bind to
                // the stored copies.
                std::apply([this](auto&... args) { this->BaseType::operator()(std::forward<Args>(args)...); },
                    delegateMsg->GetArgs());
            } else {
                // As above, and keep the return value (in this clone's typed slot).
                m_retVal.emplace(std::apply(
                    [this](auto&... args) -> RetType { return this->BaseType::operator()(std::forward<Args>(args)...); },
                    delegateMsg->GetArgs()));
            }

            // Only reached if the std::apply() call above did not throw
            delegateMsg->SetInvokeSucceeded(true);
        }
        return true;
    }

    /// Returns `true` if the last asynchronous call on this delegate succeeded.
    /// @return `true` if the target asynchronous function call succeeded. `false` if
    /// the timeout expired before the target function could be invoked.
    /// @note If several threads call this delegate concurrently, this reports whichever
    /// call finished last. Use `AsyncInvoke()`'s return value to get each call's own result.
    bool IsSuccess() noexcept { return m_state.IsSuccess(); }

    /// Get the asynchronous function return value of the last call on this delegate.
    /// @return The destination thread target function return value
    /// A default value if there is none (the last call failed, or there was no call yet).
    /// @note Same caveat as `IsSuccess()` for concurrent callers.
    RetType GetRetVal() {
        if constexpr (std::is_void<RetType>::value == false) {
            std::optional<RetStorage> copy;
            {
                const dmq::LockGuard<RecursiveMutex> lock(detail::AsyncWaitResultLock());
                copy = m_retVal;
            }
            return TakeRet(copy);
        }
    }
    /// @brief Get the destination thread that the target function is invoked on.
    /// @return The target thread.
    IThread* GetThread() noexcept { return m_state.GetThread(); }

    /// @brief Get the delegate message priority
    /// @return Delegate message priority
    Priority GetPriority() const noexcept { return m_state.GetPriority(); }
    void SetPriority(Priority priority) noexcept { m_state.SetPriority(priority); }

private:
    /// Return value storage type (std::optional can't hold void).
    using RetStorage = std::conditional_t<std::is_void<RetType>::value, bool, std::decay_t<RetType>>;

    /// Dispatch to the destination thread and wait (up to the timeout) for the call.
    /// @param[out] retVal The target function's return value, set when this returns `true`.
    /// @param[in] args The arguments for the target function.
    /// @return `true` if the target function was invoked and completed.
    bool DispatchWait(std::optional<RetStorage>& retVal, Args&&... args) {
        if (this->Empty())
            return false;
        IThread* thread = m_state.GetThread();
        if (!detail::AsyncWaitTargetReady(thread))
            return false;

        // Create a clone instance of this delegate. Erase to the non-templated
        // IThreadInvoker interface BEFORE constructing the shared_ptr (rather than
        // xmake_shared<ClassType>) so the shared_ptr control block is not templated
        // on RetType/Args... -- one control-block type is then shared across every
        // DelegateAsyncWait kind and signature instead of duplicated per signature.
        // `rawClone` stays valid for the whole function (kept alive by `delegate`)
        // and is used below to read back the clone's own result state.
        ClassType* rawClone = this->Clone();
        if (!rawClone)
            BAD_ALLOC();
        IThreadInvoker* invokerBase = rawClone;
        std::shared_ptr<IThreadInvoker> delegate(invokerBase, std::default_delete<IThreadInvoker>(), dmq::stl_allocator<IThreadInvoker>());

        bool success = detail::DispatchAsyncWait(delegate, *thread, m_state.GetPriority(),
            m_state.GetTimeout(), std::forward<Args>(args)...);
        if (success) {
            // Invoke() (running as the clone, on the destination thread) wrote the
            // target function's return value into the clone's own m_retVal.
            retVal = std::move(rawClone->m_retVal);
        }
        return success;
    }

    /// Move the value out of `v`, or return a default value if it holds none.
    /// No fault when empty: another thread's failed call on this delegate can
    /// empty the last result between that thread's IsSuccess() and GetRetVal().
    static RetType TakeRet(std::optional<RetStorage>& v) {
        if (v) return std::move(*v);
        return RetType();
    }

    /// Record a call's result as this delegate's last result, for IsSuccess()/GetRetVal().
    void SetLastResult(bool success, const std::optional<RetStorage>& retVal) {
        const dmq::LockGuard<RecursiveMutex> lock(detail::AsyncWaitResultLock());
        m_state.SetSuccess(success);
        m_retVal = retVal;
    }

    /// Destination thread, message priority, timeout, and whether the last async call
    /// succeeded. Not templated on Sig/TClass — see `detail::AsyncWaitDispatchState`.
    detail::AsyncWaitDispatchState m_state;

    /// Return value, typed so a large return type needs no heap allocation (std::any
    /// put anything over its small buffer on the global heap). On the per-call clone:
    /// that call's result, written by Invoke() on the destination thread and read by
    /// the caller after the message lock. On the caller's delegate: the last call's
    /// result for GetRetVal(), guarded by detail::AsyncWaitResultLock().
    std::optional<RetStorage> m_retVal;

    // </common_code>
};

/// @brief Creates an asynchronous delegate that binds to a free function with a wait and timeout.
/// @tparam RetType The return type of the free function.
/// @tparam Args The types of the function arguments.
/// @param[in] func A pointer to the free function to bind to the delegate.
/// @param[in] thread The `IThread` on which the function will be invoked asynchronously.
/// @param[in] timeout The duration to wait for the function to complete before returning.
/// @return A `DelegateFreeAsyncWait` object bound to the specified free function, thread, and timeout.
template <class RetType, class... Args>
auto MakeDelegate(RetType(*func)(Args... args), IThread& thread, Duration timeout) {
    return DelegateFreeAsyncWait<RetType(Args...)>(func, thread, timeout);
}

/// @brief Creates an asynchronous delegate that binds to a non-const member function with a wait and timeout.
/// @tparam TClass The class type that contains the member function.
/// @tparam RetType The return type of the member function.
/// @tparam Args The types of the function arguments.
/// @param[in] object A pointer to the instance of `TClass` that will be used for the delegate.
/// @param[in] func A pointer to the non-const member function of `TClass` to bind to the delegate.
/// @param[in] thread The `IThread` on which the function will be invoked asynchronously.
/// @param[in] timeout The duration to wait for the function to complete before returning.
/// @return A `DelegateMemberAsyncWait` object bound to the specified non-const member function, thread, and timeout.
template <class TClass, class RetType, class... Args>
auto MakeDelegate(TClass* object, RetType(TClass::*func)(Args... args), IThread& thread, Duration timeout) {
    return DelegateMemberAsyncWait<TClass, RetType(Args...)>(object, func, thread, timeout);
}

/// @brief Creates an asynchronous delegate that binds to a const member function with a wait and timeout.
/// @tparam TClass The class type that contains the const member function.
/// @tparam RetType The return type of the member function.
/// @tparam Args The types of the function arguments.
/// @param[in] object A pointer to the instance of `TClass` that will be used for the delegate.
/// @param[in] func A pointer to the const member function of `TClass` to bind to the delegate.
/// @param[in] thread The `IThread` on which the function will be invoked asynchronously.
/// @param[in] timeout The duration to wait for the function to complete before returning.
/// @return A `DelegateMemberAsyncWait` object bound to the specified const member function, thread, and timeout.
template <class TClass, class RetType, class... Args>
auto MakeDelegate(TClass* object, RetType(TClass::*func)(Args... args) const, IThread& thread, Duration timeout) {
    return DelegateMemberAsyncWait<TClass, RetType(Args...)>(object, func, thread, timeout);
}

/// @brief Creates a delegate that binds to a const member function.
/// @tparam TClass The const class type that contains the const member function.
/// @tparam RetType The return type of the member function.
/// @tparam Args The types of the function arguments.
/// @param[in] object A pointer to the instance of `TClass` that will be used for the delegate.
/// @param[in] func A pointer to the non-const member function of `TClass` to bind to the delegate.
/// @param[in] thread The `IThread` on which the function will be invoked asynchronously.
/// @param[in] timeout The duration to wait for the function to complete before returning.
/// @return A `DelegateMemberAsyncWait` object bound to the specified non-const member function.
template <class TClass, class RetType, class... Args>
auto MakeDelegate(const TClass* object, RetType(TClass::* func)(Args... args) const, IThread& thread, Duration timeout) {
    return DelegateMemberAsyncWait<const TClass, RetType(Args...)>(object, func, thread, timeout);
}

/// @brief Creates an asynchronous delegate that binds to a non-const member function using a shared pointer, with a wait and timeout.
/// @tparam TClass The class type that contains the member function.
/// @tparam RetVal The return type of the member function.
/// @tparam Args The types of the function arguments.
/// @param[in] object A shared pointer to the instance of `TClass` that will be used for the delegate.
/// @param[in] func A pointer to the non-const member function of `TClass` to bind to the delegate.
/// @param[in] thread The `IThread` on which the function will be invoked asynchronously.
/// @param[in] timeout The duration to wait for the function to complete before returning.
/// @return A `DelegateMemberAsyncWait` shared pointer bound to the specified non-const member function, thread, and timeout.
template <class TClass, class RetVal, class... Args>
auto MakeDelegate(std::shared_ptr<TClass> object, RetVal(TClass::* func)(Args... args), IThread& thread, Duration timeout) {
    return DelegateMemberAsyncWaitSp<TClass, RetVal(Args...)>(object, func, thread, timeout);
}

/// @brief Creates an asynchronous delegate that binds to a const member function using a shared pointer, with a wait and timeout.
/// @tparam TClass The class type that contains the member function.
/// @tparam RetVal The return type of the member function.
/// @tparam Args The types of the function arguments.
/// @param[in] object A shared pointer to the instance of `TClass` that will be used for the delegate.
/// @param[in] func A pointer to the const member function of `TClass` to bind to the delegate.
/// @param[in] thread The `IThread` on which the function will be invoked asynchronously.
/// @param[in] timeout The duration to wait for the function to complete before returning.
/// @return A `DelegateMemberAsyncWait` shared pointer bound to the specified const member function, thread, and timeout.
template <class TClass, class RetVal, class... Args>
auto MakeDelegate(std::shared_ptr<TClass> object, RetVal(TClass::* func)(Args... args) const, IThread& thread, Duration timeout) {
    return DelegateMemberAsyncWaitSp<TClass, RetVal(Args...)>(object, func, thread, timeout);
}

/// @brief Creates an asynchronous delegate that binds to a `std::function` with a wait and timeout.
/// @tparam RetType The return type of the `std::function`.
/// @tparam Args The types of the function arguments.
/// @param[in] func The `std::function` to bind to the delegate.
/// @param[in] thread The `IThread` on which the function will be invoked asynchronously.
/// @param[in] timeout The duration to wait for the function to complete before returning.
/// @return A `DelegateFunctionAsyncWait` object bound to the specified `std::function`, thread, and timeout.
template <class RetType, class... Args>
auto MakeDelegate(std::function<RetType(Args...)> func, IThread& thread, Duration timeout) {
    return DelegateFunctionAsyncWait<RetType(Args...)>(func, thread, timeout);
}

/// @brief Creates an asynchronous delegate that binds to a raw lambda or functor with a wait and timeout.
/// @tparam F The lambda or functor type.
/// @param[in] func The lambda or functor to bind.
/// @param[in] thread The `IThread` on which the function will be invoked asynchronously.
/// @param[in] timeout The duration to wait for the function to complete before returning.
/// @return A `DelegateFunctionAsyncWait` object bound to the specified lambda or functor, thread, and timeout.
template <typename F, typename = std::enable_if_t<trait::is_callable<F>::value>>
auto MakeDelegate(F&& func, IThread& thread, Duration timeout) {
    using Sig = typename trait::function_traits<decltype(&std::remove_reference_t<F>::operator())>::function_type;
    DelegateFunctionAsyncWait<Sig> delegate(std::forward<F>(func), thread, timeout);
    DMQ_SET_CALLABLE_TYPE(delegate, F, Sig);
    return delegate;
}

}

DMQ_OPTIMIZE_OFF

#endif // DMQ_HAS_SEMAPHORE

#endif
