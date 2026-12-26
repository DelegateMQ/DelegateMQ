#ifndef DMQ_DELEGATE_REMOTE_H
#define DMQ_DELEGATE_REMOTE_H

/// @file DelegateRemote.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, Aug 2025.
///
/// @brief Delegate "`Remote`" series of classes used to invoke a function remotely 
/// (i.e. different CPU, different process, etc...). 
/// 
/// @details The classes are not thread safe. Invoking a function remotely requires serializing
/// all target function arguments and sending the argument data to the remote destination. All
/// argument data is serialized into a stream. The receiver calls `Invoke()` with the received
/// serialized stream arguments.
/// 
/// An `ISerializer` and `IDispatcher` implementations are required to serialize and dispatch a 
/// remote delegate. These interface implementations, relied upon by the remote delegate, might not 
/// be thread safe. Therefore, ensure each remote delegate instance is called from a single thread 
/// of control.
/// 
/// `RetType operator()(Args... args)` - called by the sender to initiate the remote function call. 
/// Use `SetErrorHandler()` to catch invoke errors. Clone() may throw `std::bad_alloc` unless 
/// `DMQ_ASSERTS`. All other delegate class functions do not throw exceptions.
/// 
/// `bool Invoke(ByteReader& is)` - called by the receiver to invoke the target function.
/// 
/// Limitations:
/// 
/// * The target function return value is not valid after invoke since the delegate does 
/// not wait for the target function to be called.
/// 
/// * Cannot use a `void*` as a target function argument.
/// 
/// * Cannot use rvalue reference (T&&) as a target function argument.
/// 
/// * Cannot insert `DelegateRemoteAsync` into an ordered container. e.g. `std::list` ok, 
/// `std::set` not ok.
/// 
/// * `std::function` compares the function signature type, not the underlying object instance.
/// See `DelegateFunction<>` class for more info.
/// 
/// Code within `<common_code>` and `</common_code>` is updated using src_dup.py. Manually update 
/// the code within the `DelegateFreeRemote` `common_code` tags, then run the script to 
/// propagate to the remaining delegate classes to simplify code maintenance.
/// 
/// `python src_dup.py DelegateRemote.h`  

#include "Delegate.h"
#include "UnicastDelegate.h"
#include "ISerializer.h"
#include "IDispatcher.h"
#include "IInvoker.h"
#include <tuple>
#include "DelegateOpt.h"
#include <stdexcept>

DMQ_OPTIMIZE_ON

namespace dmq {

namespace rpc { class RemoteDispatcher; }
template <class Sig> class RemoteChannel;

enum class DelegateError {
    SUCCESS = 0,
    ERR_BUFFER = 1,             // The ByteWriter / ByteReader failed (bad or truncated data)
    ERR_NO_SERIALIZER = 2,
    ERR_SERIALIZE = 3,
    ERR_DESERIALIZE = 4,
    ERR_DESERIALIZE_EXCEPTION = 5,
    ERR_NO_DISPATCHER = 6,
    ERR_DISPATCH = 7,
    ERR_TYPE_MISMATCH = 8,
    ERR_TRANSPORT_RECEIVE = 9,  // Transport-level receive failure (bad frame, socket error)
    ERR_CAPACITY_EXCEEDED = 10, // A fixed-size capacity limit was reached (e.g. MAX_PARTICIPANTS)
    ERR_MESSAGE_TOO_LARGE = 11, // The serialized arguments exceed MAX_MESSAGE_SIZE (DMQ_MAX_MESSAGE_SIZE)
    ERR_NO_TARGET = 12          // A message arrived for a remote delegate with no target bound (nothing invoked)
    // Keep every value below 16: DataBus and Participant latch errors as bits
    // of a uint16_t (static_assert in DataBus.h on the last one)
};

typedef int DelegateErrorAux;

// Get the type of the Nth position within a template parameter pack
template<size_t N, class... Args> using ArgTypeOf =
typename std::tuple_element<N, std::tuple<Args...>>::type;

// Get the value of the Nth position within a template parameter pack
template <size_t N, class... Args>
decltype(auto) ArgValueOf(Args&&... ts) {
    return std::get<N>(std::forward_as_tuple(ts...));
}

template <class Arg>
class RemoteArg
{
public:
    using NonConstArg = std::remove_const_t<Arg>;
    NonConstArg& Get() { return m_arg; }
private:
    NonConstArg m_arg{};
};

template <class Arg>
class RemoteArg<Arg*>
{
public:
    using NonConstArg = std::remove_const_t<Arg>;

    // Initialize the member pointer to point to the internal storage
    RemoteArg() : m_ptr(&m_arg) {}

    // Custom copy/move semantics to ensure m_ptr always points to the *local* m_arg
    RemoteArg(const RemoteArg& other) : m_arg(other.m_arg), m_ptr(&m_arg) {}
    RemoteArg& operator=(const RemoteArg& other) {
        if (this != &other) {
            m_arg = other.m_arg;
            m_ptr = &m_arg;
        }
        return *this;
    }

    RemoteArg(RemoteArg&& other) noexcept : m_arg(std::move(other.m_arg)), m_ptr(&m_arg) {}
    RemoteArg& operator=(RemoteArg&& other) noexcept {
        if (this != &other) {
            m_arg = std::move(other.m_arg);
            m_ptr = &m_arg;
        }
        return *this;
    }

    // Return a REFERENCE to the pointer (L-value), satisfying ISerializer::Read
    Arg*& Get() { return m_ptr; }

private:
    NonConstArg m_arg{};   // The actual object storage
    Arg* m_ptr;  // The persistent pointer variable
};

#if 0  // Arg** not supported on remote delegates
template <class Arg>
class RemoteArg<Arg**>
{
public:
    RemoteArg() : m_pArg(&m_arg), m_ppArg(&m_pArg) {}

    // Return reference to the pointer-to-pointer
    Arg**& Get() { return m_ppArg; }

private:
    Arg m_arg;
    Arg* m_pArg;
    Arg** m_ppArg;
};
#endif

template <class Arg>
class RemoteArg<Arg&>
{
public:
    using NonConstArg = std::remove_const_t<Arg>;
    NonConstArg& Get() { return m_arg; }
private:
    NonConstArg m_arg{};
};

namespace detail {

/// @brief The outcome of one send, recorded while the send lock is held and
/// reported after it is released (`RemoteDispatchState::Report()`).
struct RemoteSendResult {
    DelegateError error = DelegateError::SUCCESS;
    DelegateErrorAux aux = 0;
    uint16_t seqNum = 0;   ///< The sequence number the send was given (valid on SUCCESS)
};

/// @brief Fully non-template holder for a `DelegateXRemote<...>` instance's dispatch
/// state — remote id, dispatcher, output buffer, last error, last dispatched sequence
/// number, and error-handler delegate. None of this depends on the bound function's
/// signature or target class (the error handler's own signature is fixed, independent
/// of the owning delegate's), so every `DelegateFreeRemote`/`DelegateMemberRemote`/
/// `DelegateFunctionRemote` instantiation — for every signature and target class in the
/// program — composes this one definition instead of each generating its own copy.
/// @note `m_serializer` deliberately stays outside this class, on each owning delegate:
/// `ISerializer<RetType(Args...)>*` is the one piece of remote-dispatch state that
/// genuinely varies by signature.
/// @note `m_error` and `m_lastSeqNum` are per-instance, transient run-time observations
/// (the last error *this* object raised; the last sequence number *this* object's most
/// recent send was assigned) — never copied, assigned, or moved between instances,
/// only ever reset to their defaults on a fresh object. The special members below
/// deliberately leave them alone, mirroring the pre-refactor Assign()/copy-ctor/
/// move-ctor/move-assign, none of which touched them either.
/// @note Several threads may send through one delegate (a `RemoteChannel`) while
/// another receives on it, so both are atomics read and written with plain
/// loads and stores: each holds the result of the last call to finish, from
/// whichever thread, like `DelegateAsyncWait::IsSuccess()`.
class RemoteDispatchState {
public:
    RemoteDispatchState() = default;

    RemoteDispatchState(const RemoteDispatchState& rhs)
        : m_id(rhs.m_id), m_errorHandler(rhs.m_errorHandler),
          m_dispatcher(rhs.m_dispatcher), m_stream(rhs.m_stream),
          m_sendMutex(rhs.m_sendMutex) {
    }

    RemoteDispatchState(RemoteDispatchState&& rhs) noexcept
        : m_id(rhs.m_id), m_errorHandler(std::move(rhs.m_errorHandler)),
          m_dispatcher(rhs.m_dispatcher), m_stream(rhs.m_stream),
          m_sendMutex(rhs.m_sendMutex) {
        rhs.m_dispatcher = nullptr;
        rhs.m_stream = nullptr;
        rhs.m_sendMutex = nullptr;
    }

    RemoteDispatchState& operator=(const RemoteDispatchState& rhs) {
        if (this != &rhs) {
            m_id = rhs.m_id;
            m_errorHandler = rhs.m_errorHandler;
            m_dispatcher = rhs.m_dispatcher;
            m_stream = rhs.m_stream;
            m_sendMutex = rhs.m_sendMutex;
        }
        return *this;
    }

    RemoteDispatchState& operator=(RemoteDispatchState&& rhs) noexcept {
        if (this != &rhs) {
            m_id = rhs.m_id;
            m_errorHandler = std::move(rhs.m_errorHandler);
            m_dispatcher = rhs.m_dispatcher;
            m_stream = rhs.m_stream;
            m_sendMutex = rhs.m_sendMutex;
            rhs.m_dispatcher = nullptr;
            rhs.m_stream = nullptr;
            rhs.m_sendMutex = nullptr;
        }
        return *this;
    }

    DelegateRemoteId GetRemoteId() const noexcept { return m_id; }
    void SetRemoteId(DelegateRemoteId id) noexcept { m_id = id; }

    IDispatcher* GetDispatcher() const noexcept { return m_dispatcher; }
    void SetDispatcher(IDispatcher* dispatcher) noexcept { m_dispatcher = dispatcher; }

    dmq::ByteWriter* GetStream() const noexcept { return m_stream; }
    void SetStream(dmq::ByteWriter* stream) noexcept { m_stream = stream; }

    dmq::Mutex* GetSendMutex() const noexcept { return m_sendMutex; }
    void SetSendMutex(dmq::Mutex* mutex) noexcept { m_sendMutex = mutex; }

    uint16_t GetLastSeqNum() const noexcept { return static_cast<uint16_t>(m_lastSeqNum.load()); }

    void SetErrorHandler(const Delegate<void(DelegateRemoteId, DelegateError, DelegateErrorAux)>& errorHandler) {
        m_errorHandler = errorHandler;  // Copy
    }
    void SetErrorHandler(Delegate<void(DelegateRemoteId, DelegateError, DelegateErrorAux)>&& errorHandler) {
        m_errorHandler = std::move(errorHandler);  // Moving the temporary
    }
    void ClearErrorHandler() {
        m_errorHandler.Clear();
    }

    /// @brief Get the last error code.
    /// @return The last error detected.
    /// @post Error is reset to SUCCESS after call.
    DelegateError GetError() noexcept {
        return static_cast<DelegateError>(detail::LockedExchange<RemoteDispatchState>(
            m_error, static_cast<uint32_t>(DelegateError::SUCCESS)));
    }

    /// Raise an error and callback the registered error handler.
    /// @param[in] error Error code.
    /// @param[in] auxCode Optional auxiliary code.
    /// @param[in] throwIfUnhandled With no error handler: throw (true), or
    /// only record and report the error (false, for a caller that returns it).
    /// @throws std::runtime_error If no error handler is registered and
    /// `throwIfUnhandled` is true (builds with exceptions, no `DMQ_ASSERTS`).
    /// @note Call with no library lock held: the handler may send again.
    void RaiseError(DelegateError error, DelegateErrorAux auxCode = 0, bool throwIfUnhandled = true) {
        // Under the same lock as GetError()'s read-and-reset, so an error
        // raised between its read and its reset isn't lost
        (void)detail::LockedExchange<RemoteDispatchState>(m_error, static_cast<uint32_t>(error));
        dmq::ReportError(dmq::ErrorSource::REMOTE, static_cast<int>(error), auxCode, m_id);
        if (m_errorHandler) {
            m_errorHandler(m_id, error, auxCode);
        }
#if defined(__cpp_exceptions) && !defined(DMQ_ASSERTS)
        else if (throwIfUnhandled) {
            throw std::runtime_error("Delegate remote error " + std::to_string(static_cast<int>(error)) + " id " + std::to_string(m_id));
        }
#else
        (void)throwIfUnhandled;   // never throws here
#endif
    }

    /// Raise success and callback the registered error handler.
    void RaiseSuccess() {
        if (m_errorHandler)
            m_errorHandler(m_id, dmq::DelegateError::SUCCESS, 0);
    }

    /// @brief Check the byte buffer and dispatch it to the remote.
    /// @details Everything past the argument serialization step is identical
    /// regardless of the delegate's signature or target class, so it lives here once
    /// instead of being duplicated in every `DelegateXRemote<...>::operator()`.
    /// Called with the send lock held, so it reports nothing itself: the caller
    /// passes the result to `Report()` once the lock is released.
    /// @return The outcome of the send.
    RemoteSendResult SendSerialized() {
        if (!m_stream || !m_stream->good()) {
            return { m_stream && m_stream->overflowed() ? DelegateError::ERR_MESSAGE_TOO_LARGE
                                                        : DelegateError::ERR_BUFFER, 0 };
        }

        if (!m_dispatcher)
            return { DelegateError::ERR_NO_DISPATCHER, 0 };

        // Dispatch delegate invocation to the remote destination
        uint16_t seqNum = 0;
        int error = 0;
#if !defined(__cpp_exceptions) || defined(DMQ_ASSERTS)
        error = m_dispatcher->Dispatch(*m_stream, m_id, &seqNum);
#else
        try {
            error = m_dispatcher->Dispatch(*m_stream, m_id, &seqNum);
        }
        catch (std::exception&) {
            return { DelegateError::ERR_DISPATCH, 0 };
        }
#endif
        if (error)
            return { DelegateError::ERR_DISPATCH, error };
        m_lastSeqNum.store(seqNum);
        return { DelegateError::SUCCESS, 0, seqNum };
    }

    /// @brief Report a send's outcome: the error, or success, to the handlers.
    /// @details Called after the send lock is released: a handler may send again
    /// on the same delegate or channel.
    /// @param[in] result The outcome `SendSerialized()` (or the write step) recorded.
    /// @param[in] throwIfUnhandled See `RaiseError()`.
    void Report(const RemoteSendResult& result, bool throwIfUnhandled = true) {
        if (result.error == DelegateError::SUCCESS)
            RaiseSuccess();
        else
            RaiseError(result.error, result.aux, throwIfUnhandled);
    }

    bool Equal(const RemoteDispatchState& rhs) const noexcept {
        return m_id == rhs.m_id;
    }

    /// Strict weak order over the fields `Equal()` compares.
    bool Less(const RemoteDispatchState& rhs) const noexcept {
        return m_id < rhs.m_id;
    }

private:
    DelegateRemoteId m_id = INVALID_REMOTE_ID;
    // 32-bit, as on every port aligned 32-bit loads and stores are atomic (AtomicTraits.h)
    std::atomic<uint32_t> m_lastSeqNum{0};
    UnicastDelegate<void(DelegateRemoteId, DelegateError, DelegateErrorAux)> m_errorHandler;
    IDispatcher* m_dispatcher = nullptr;
    std::atomic<uint32_t> m_error{static_cast<uint32_t>(DelegateError::SUCCESS)};
    dmq::ByteWriter* m_stream = nullptr;
    dmq::Mutex* m_sendMutex = nullptr;
};

/// @brief Holds a remote delegate's send mutex, if it has one, for the whole
/// serialize-and-dispatch step of one call.
class RemoteSendLock {
public:
    explicit RemoteSendLock(dmq::Mutex* mutex) noexcept : m_mutex(mutex) {
        if (m_mutex)
            m_mutex->lock();
    }
    ~RemoteSendLock() noexcept {
        if (m_mutex)
            m_mutex->unlock();
    }
    RemoteSendLock(const RemoteSendLock&) = delete;
    RemoteSendLock& operator=(const RemoteSendLock&) = delete;

private:
    dmq::Mutex* m_mutex;
};

} // namespace detail

template <class R>
class DelegateFreeRemote; // Not defined

/// @brief `DelegateFreeRemote<>` class asynchronously invokes a free target function.
/// @tparam RetType The return type of the bound delegate function.
/// @tparam Args The argument types of the bound delegate function.
template <class RetType, class... Args>
class DelegateFreeRemote<RetType(Args...)> : public DelegateFree<RetType(Args...)>, public IRemoteInvoker {
public:
    typedef std::integral_constant<std::size_t, sizeof...(Args)> ArgCnt;
    typedef RetType(*FreeFunc)(Args...);
    using ClassType = DelegateFreeRemote<RetType(Args...)>;
    using BaseType = DelegateFree<RetType(Args...)>;
    DMQ_DELEGATE_CAST_TO(ClassType, BaseType)

    static_assert(!(std::disjunction_v<trait::is_shared_ptr_reference<Args>...>),
        "std::shared_ptr arguments must be passed by value on remote delegates; reference and pointer forms are not allowed");
    static_assert(!(std::disjunction_v<trait::is_double_pointer<Args>...>),
        "Double pointer arguments (Arg**) are not allowed on remote delegates");
    using BaseType::operator=;

    /// @brief Constructor to create a class instance. Typically called by sender. 
    /// @param[in] id The remote delegate identifier.
    DelegateFreeRemote(DelegateRemoteId id) { m_state.SetRemoteId(id); }

    /// @brief Constructor to create a class instance. Typically called by receiver.
    /// @param[in] func The target free function to store.
    /// @param[in] id The remote delegate identifier.
    DelegateFreeRemote(FreeFunc func, DelegateRemoteId id) :
        BaseType(func) { 
        Bind(func, id); 
    }

    /// @brief Copy constructor that creates a copy of the given instance.
    /// @details This constructor initializes a new object as a copy of the 
    /// provided `rhs` (right-hand side) object. The `rhs` object is used to 
    /// set the state of the new instance.
    /// @param[in] rhs The object to copy from.
    DelegateFreeRemote(const ClassType& rhs) :
        BaseType(rhs) {
        Assign(rhs);
    }

    /// @brief Move constructor that transfers ownership of resources.
    /// @param[in] rhs The object to move from.
    DelegateFreeRemote(ClassType&& rhs) noexcept :
        BaseType(std::move(rhs)), m_state(std::move(rhs.m_state)), m_serializer(rhs.m_serializer) {
        rhs.Clear();
        rhs.m_serializer = nullptr;
    }

    DelegateFreeRemote() = default;

    /// @brief Bind a free function to the delegate.
    /// @details This method associates a free function (`func`) with the delegate. 
    /// Once the function is bound, the delegate can be used to invoke the function.
    /// @param[in] func The free function to bind to the delegate. This function must 
    /// match the signature of the delegate.
    /// @param[in] id The remote delegate identifier.
    void Bind(FreeFunc func, DelegateRemoteId id) {
        m_state.SetRemoteId(id);
        BaseType::Bind(func);
    }

    // <common_code>

    /// @brief Assigns the state of one object to another.
    /// @details Copy the state from the `rhs` (right-hand side) object to the
    /// current object.
    /// @param[in] rhs The object whose state is to be copied.
    void Assign(const ClassType& rhs) {
        m_state = rhs.m_state;
        m_serializer = rhs.m_serializer;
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
            m_state = std::move(rhs.m_state);    // Use the resource
            m_serializer = rhs.m_serializer;
            rhs.m_serializer = nullptr;
        }
        return *this;
    }

    /// @brief Clear the target function.
    virtual void operator=(std::nullptr_t) noexcept override {
        return this->Clear();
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

    /// @brief Invoke the bound delegate function on the remote. Called by the sender.
    /// @details Invoke remote delegate function asynchronously and do not wait for the 
    /// return value. This function is called by the sender. Dispatches the delegate data to 
    /// the destination remote receiver. `Invoke()` must be called by the destination 
    /// remote receiver to invoke the target function. Always safe to call.
    /// 
    /// All argument data is serialized into a byte buffer (dmq::ByteWriter). The bytes are
    /// sent to the receiver. The receiver deserializes the arguments and invokes the remote
    /// target function. 
    /// 
    /// All user-defined argument data must inherit from ISerializer and implement the 
    /// `read()` and `write()` functions to serialize each data member. 
    /// 
    /// Does not throw exceptions. However, the platform-specific `ISerializer` implementation 
    /// might. Register for error callbacks using `SetErrorHandler()`.
    /// 
    /// @param[in] args The function arguments, if any.
    /// @return A default return value. The return value is *not* returned from the 
    /// target function. Do not use the return value.
    /// @post Do not use the return value as its not valid.
    virtual RetType operator()(Args... args) override {
        (void)SendWithResult(true, std::forward<Args>(args)...);   // reported to the error handler

        // Do not wait for remote to invoke function call
        return RetType();
    }

private:
    friend class dmq::rpc::RemoteDispatcher;
    template <class> friend class dmq::RemoteChannel;

    /// @brief `operator()` that also returns this call's own outcome and
    /// sequence number, which `GetError()` / `GetLastSeqNum()` can't give when
    /// several threads send through one delegate. Reports to the error handler
    /// as `operator()` does. Used by `dmq::rpc::RemoteDispatcher::RemoteInvokeWait()`.
    /// @param[in] throwIfUnhandled See `RemoteDispatchState::RaiseError()`:
    /// false returns an error instead of throwing it when no handler is set.
    detail::RemoteSendResult SendWithResult(bool throwIfUnhandled, Args... args) {
        // The send's outcome, recorded under the send lock and reported once
        // after it: exactly one success or error callback per call
        detail::RemoteSendResult result;
        if (!m_serializer) {
            result.error = DelegateError::ERR_NO_SERIALIZER;
            m_state.Report(result, throwIfUnhandled);
            return result;
        }
        if (!m_state.GetStream()) {
            result.error = DelegateError::ERR_BUFFER;
            m_state.Report(result, throwIfUnhandled);
            return result;
        }

        {
            // Remote delegates may share one stream (e.g. every delegate made from
            // one RemoteChannel); the send mutex keeps their sends from interleaving.
            detail::RemoteSendLock sendLock(m_state.GetSendMutex());
            // Start from an empty stream: a shorter message then carries no
            // tail of the previous one (no RTTI needed for the serializer to check)
            m_state.GetStream()->reset();
            bool writeFailed = false;
#if !defined(__cpp_exceptions) || defined(DMQ_ASSERTS)
            // Serialize all target function arguments into a stream
            m_serializer->Write(*m_state.GetStream(), std::forward<Args>(args)...);
#else
            try {
                // Serialize all target function arguments into a stream
                m_serializer->Write(*m_state.GetStream(), std::forward<Args>(args)...);
            }
            catch (std::exception&) {
                writeFailed = true;
                // A serializer that writes through a stream (Cereal) throws when
                // the ByteWriter refuses a write: report why
                result.error = m_state.GetStream()->overflowed() ? DelegateError::ERR_MESSAGE_TOO_LARGE
                                                                 : DelegateError::ERR_SERIALIZE;
            }
#endif
            // Stream-good check and dispatch are identical regardless of signature
            // or target class - see RemoteDispatchState::SendSerialized().
            if (!writeFailed)
                result = m_state.SendSerialized();
        }

        // Handlers run with the send lock released: one may send again on this
        // delegate or its channel without deadlocking
        m_state.Report(result, throwIfUnhandled);
        return result;
    }

public:
    /// @brief Invoke delegate function asynchronously. Do not wait for return value.
    /// Called by the remote sender. Always safe to call.
    /// @param[in] args The function arguments, if any.
    void AsyncInvoke(Args... args) {
        operator()(std::forward<Args>(args)...);
    }

    /// @brief Invoke the delegate function on the destination receiver. Called by the 
    /// remote destination. The sender serializes all target function arguments. This
    /// function unserializes the argument data and invokes the remote target function.
    /// @details Each source sender call to `operator()` generate a call to `Invoke()` 
    /// on the destination receiver. 
    /// @param[in] is The delegate argument stream created and sent within 
    /// `operator()(Args... args)`.
    /// @return `true` if target function invoked; `false` if error. 
    virtual bool Invoke(ByteReader& is) override {
        static_assert(!(std::disjunction_v<std::is_rvalue_reference<Args>...>),
            "Rvalue reference (T&&) arguments are not allowed on remote delegates");
        static_assert(!std::is_reference_v<RetType>,
            "Reference return values are not allowed on remote delegates (the caller would get a dangling reference)");

        if (!m_serializer) {
            m_state.RaiseError(DelegateError::ERR_NO_SERIALIZER);
            return false;
        }

        if (!is.good()) {
            m_state.RaiseError(DelegateError::ERR_BUFFER);
            return false;
        }

        // A receiver with nothing bound (e.g. a sender-side delegate registered
        // as an endpoint) would drop the message without a word
        if (this->Empty()) {
            m_state.RaiseError(DelegateError::ERR_NO_TARGET);
            return false;
        }

        bool invoked = true;
#if !defined(__cpp_exceptions) || defined(DMQ_ASSERTS)
        if constexpr (ArgCnt::value == 0) {
            BaseType::operator()();
        }
        else {
            // 1. Create a tuple of RemoteArg<T> to hold the temporary storage
            std::tuple<RemoteArg<Args>...> remoteArgs;

            // 2. Use std::apply to unpack the tuple elements
            std::apply([this, &is, &invoked](auto&... rArgs) {

                // 3. Deserialize: Expand the pack to call Read(is, arg1, arg2...)
                // rArgs.Get() returns the reference/pointer to the internal storage
                m_serializer->Read(is, rArgs.Get()...);

                if (!is.fail()) {
                    // 4. Invoke: Expand the pack to call operator()(arg1, arg2...)
                    this->BaseType::operator()(rArgs.Get()...);
                }
                else {
                    invoked = false;
                    this->m_state.RaiseError(DelegateError::ERR_DESERIALIZE);
                }

                }, remoteArgs);
        }
#else
        if constexpr (ArgCnt::value == 0) {
            // No arguments to deserialize, so nothing here can throw a
            // deserialization exception. Let any exception from the target
            // function itself propagate uncaught -- it is an application
            // fault, not a wire-format/serializer fault.
            BaseType::operator()();
        }
        else {
            // 1. Create a tuple of RemoteArg<T> to hold the temporary storage
            std::tuple<RemoteArg<Args>...> remoteArgs;

            // 2. Use std::apply to unpack the tuple elements
            std::apply([this, &is, &invoked](auto&... rArgs) {

                // 3. Deserialize: Expand the pack to call Read(is, arg1, arg2...)
                // rArgs.Get() returns the reference/pointer to the internal storage.
                // Only this step is wrapped in try/catch: an exception here reflects
                // a corrupt stream or serializer bug. The invocation below is
                // deliberately NOT wrapped -- if the bound target function throws,
                // that is an application exception and must propagate to the caller,
                // not be misreported as ERR_DESERIALIZE_EXCEPTION. The error is
                // raised after the catch, so a handler's own throw isn't caught here.
                bool deserializeOk = true;
                try {
                    m_serializer->Read(is, rArgs.Get()...);
                }
                catch (std::exception&) {
                    deserializeOk = false;
                }

                if (!deserializeOk) {
                    invoked = false;
                    this->m_state.RaiseError(DelegateError::ERR_DESERIALIZE_EXCEPTION);
                }
                else if (!is.fail()) {
                    // 4. Invoke: Expand the pack to call operator()(arg1, arg2...)
                    this->BaseType::operator()(rArgs.Get()...);
                }
                else {
                    invoked = false;
                    this->m_state.RaiseError(DelegateError::ERR_DESERIALIZE);
                }

                }, remoteArgs);
        }
#endif

        return invoked;
    }

    /// @brief Get the remote identifier.
    /// @return The remote identifier.
    DelegateRemoteId GetRemoteId() const noexcept { return m_state.GetRemoteId(); }

    /// @brief Set the remote identifier.
    /// @param[in] id The remote identifier.
    void SetRemoteId(DelegateRemoteId id) noexcept { m_state.SetRemoteId(id); }

    /// @brief Set the dispatcher instance used to send to remote
    /// @param[in] dispatcher A dispatcher instance
    void SetDispatcher(IDispatcher* dispatcher) {
        m_state.SetDispatcher(dispatcher);
    }

    /// @brief Set the serializer instance used to serialize/deserialize
    /// function arguments.
    /// @param[in] serializer A serializer instance
    void SetSerializer(ISerializer<RetType(Args...)>* serializer) {
        m_serializer = serializer;
    }

    /// @brief Set the byte buffer that serialized function argument data is
    /// written into.
    /// @param[in] stream The buffer (a dmq::ByteWriter); it must outlive the delegate.
    void SetStream(dmq::ByteWriter* stream) {
        m_state.SetStream(stream);
    }

    /// @brief Set the mutex held while serializing into and dispatching the
    /// stream. Required when several delegates share one stream across threads.
    /// @param[in] mutex The mutex, or nullptr for none. Caller owns it.
    void SetSendMutex(dmq::Mutex* mutex) {
        m_state.SetSendMutex(mutex);
    }

    /// @brief Set the error handler
    /// @param[in] errorHandler The delegate error handler called when
    /// an error is detected.
    void SetErrorHandler(const Delegate<void(DelegateRemoteId, DelegateError, DelegateErrorAux)>& errorHandler) {
        m_state.SetErrorHandler(errorHandler);  // Copy
    }

    /// @brief Set the error handler
    /// @param[in] errorHandler The delegate error handler called when
    /// an error is detected.
    void SetErrorHandler(Delegate<void(DelegateRemoteId, DelegateError, DelegateErrorAux)>&& errorHandler) {
        m_state.SetErrorHandler(std::move(errorHandler));  // Moving the temporary
    }

    /// @brief Clear the error handler
    void ClearErrorHandler() {
        m_state.ClearErrorHandler();
    }

    /// @brief Get the last error code
    /// @return The last error detected
    /// @post Error is reset to SUCCESS after call
    DelegateError GetError() {
        return m_state.GetError();
    }

    /// @brief Get the sequence number assigned by the dispatcher to the most
    /// recent successful dispatch.
    /// @return The last dispatched sequence number, or 0 if nothing has been
    /// dispatched yet.
    uint16_t GetLastSeqNum() const noexcept { return m_state.GetLastSeqNum(); }

private:
    /// Destination remote id, dispatcher, output buffer, last error, last sequence
    /// number, and error handler. Not templated on Sig/TClass — see
    /// `detail::RemoteDispatchState`.
    detail::RemoteDispatchState m_state;

    /// A pointer to the function argument serializer. Kept outside `m_state` since,
    /// unlike everything else there, its pointee type genuinely varies by signature.
    ISerializer<RetType(Args...)>* m_serializer = nullptr;

    // </common_code>

public:
    /// @brief Orders by the target function, then by the dispatch state that
    /// `operator==` also compares (remote ID), so a `std::set` keeps two delegates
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
class DelegateMemberRemote; // Not defined

/// @brief `DelegateMemberRemote<>` class asynchronously invokes a class member target function.
/// @tparam TClass The class type that contains the member function.
/// @tparam RetType The return type of the bound delegate function.
/// @tparam Args The argument types of the bound delegate function.
template <class TClass, class RetType, class... Args>
class DelegateMemberRemote<TClass, RetType(Args...)> : public DelegateMember<TClass, RetType(Args...)>, public IRemoteInvoker {
public:
    typedef std::integral_constant<std::size_t, sizeof...(Args)> ArgCnt;
    typedef TClass* ObjectPtr;
    typedef std::shared_ptr<TClass> SharedPtr;
    typedef RetType(TClass::* MemberFunc)(Args...);
    typedef RetType(TClass::* ConstMemberFunc)(Args...) const;
    using ClassType = DelegateMemberRemote<TClass, RetType(Args...)>;
    using BaseType = DelegateMember<TClass, RetType(Args...)>;
    DMQ_DELEGATE_CAST_TO(ClassType, BaseType)

    static_assert(!(std::disjunction_v<trait::is_shared_ptr_reference<Args>...>),
        "std::shared_ptr arguments must be passed by value on remote delegates; reference and pointer forms are not allowed");
    static_assert(!(std::disjunction_v<trait::is_double_pointer<Args>...>),
        "Double pointer arguments (Arg**) are not allowed on remote delegates");
    using BaseType::operator=;

    /// @brief Constructor to create a class instance. Typically called by sender. 
    /// @param[in] id The remote delegate identifier.
    DelegateMemberRemote(DelegateRemoteId id) { m_state.SetRemoteId(id); }

    /// @brief Constructor to create a class instance. Typically called by receiver. 
    /// @param[in] object The target object pointer to store.
    /// @param[in] func The target member function to store.
    /// @param[in] id The delegate remote identifier.
    DelegateMemberRemote(SharedPtr object, MemberFunc func, DelegateRemoteId id) : BaseType(object, func) {
        Bind(object, func, id);
    }

    /// @brief Constructor to create a class instance. Typically called by receiver. 
    /// @param[in] object The target object pointer to store.
    /// @param[in] func The target const member function to store.
    /// @param[in] id The delegate remote identifier.
    DelegateMemberRemote(SharedPtr object, ConstMemberFunc func, DelegateRemoteId id) : BaseType(object, func) {
        Bind(object, func, id);
    }

    /// @brief Constructor to create a class instance. Typically called by receiver. 
    /// @param[in] object The target object pointer to store.
    /// @param[in] func The target member function to store.
    /// @param[in] id The delegate remote identifier.
    DelegateMemberRemote(ObjectPtr object, MemberFunc func, DelegateRemoteId id) : BaseType(object, func) {
        Bind(object, func, id);
    }

    /// @brief Constructor to create a class instance. Typically called by receiver. 
    /// @param[in] object The target object pointer to store.
    /// @param[in] func The target const member function to store.
    /// @param[in] id The delegate remote identifier.
    DelegateMemberRemote(ObjectPtr object, ConstMemberFunc func, DelegateRemoteId id) : BaseType(object, func) {
        Bind(object, func, id);
    }

    /// @brief Copy constructor that creates a copy of the given instance.
    /// @details This constructor initializes a new object as a copy of the 
    /// provided `rhs` (right-hand side) object. The `rhs` object is used to 
    /// set the state of the new instance.
    /// @param[in] rhs The object to copy from.
    DelegateMemberRemote(const ClassType& rhs) :
        BaseType(rhs) {
        Assign(rhs);
    }

    /// @brief Move constructor that transfers ownership of resources.
    /// @param[in] rhs The object to move from.
    DelegateMemberRemote(ClassType&& rhs) noexcept :
        BaseType(std::move(rhs)), m_state(std::move(rhs.m_state)), m_serializer(rhs.m_serializer) {
        rhs.Clear();
        rhs.m_serializer = nullptr;
    }

    DelegateMemberRemote() = default;

    /// @brief Bind a member function to the delegate.
    /// @details This method associates a member function (`func`) with the delegate. 
    /// Once the function is bound, the delegate can be used to invoke the function.
    /// @param[in] object The target object instance.
    /// @param[in] func The function to bind to the delegate. This function must match 
    /// the signature of the delegate.
    /// @param[in] id The delegate remote identifier.
    void Bind(SharedPtr object, MemberFunc func, DelegateRemoteId id) {
        m_state.SetRemoteId(id);
        BaseType::Bind(object, func);
    }

    /// @brief Bind a const member function to the delegate.
    /// @details This method associates a member function (`func`) with the delegate. 
    /// Once the function is bound, the delegate can be used to invoke the function.
    /// @param[in] object The target object instance.
    /// @param[in] func The member function to bind to the delegate. This function must 
    /// match the signature of the delegate.
    /// @param[in] id The delegate remote identifier.
    void Bind(SharedPtr object, ConstMemberFunc func, DelegateRemoteId id) {
        m_state.SetRemoteId(id);
        BaseType::Bind(object, func);
    }

    /// @brief Bind a member function to the delegate.
    /// @details This method associates a member function (`func`) with the delegate. 
    /// Once the function is bound, the delegate can be used to invoke the function.
    /// @param[in] object The target object instance.
    /// @param[in] func The function to bind to the delegate. This function must match 
    /// the signature of the delegate.
    /// @param[in] id The delegate remote identifier.
    void Bind(ObjectPtr object, MemberFunc func, DelegateRemoteId id) {
        m_state.SetRemoteId(id);
        BaseType::Bind(object, func);
    }

    /// @brief Bind a const member function to the delegate.
    /// @details This method associates a member function (`func`) with the delegate. 
    /// Once the function is bound, the delegate can be used to invoke the function.
    /// @param[in] object The target object instance.
    /// @param[in] func The member function to bind to the delegate. This function must 
    /// match the signature of the delegate.
    /// @param[in] id The delegate remote identifier.
    void Bind(ObjectPtr object, ConstMemberFunc func, DelegateRemoteId id) {
        m_state.SetRemoteId(id);
        BaseType::Bind(object, func);
    }

    // <common_code>

    /// @brief Assigns the state of one object to another.
    /// @details Copy the state from the `rhs` (right-hand side) object to the
    /// current object.
    /// @param[in] rhs The object whose state is to be copied.
    void Assign(const ClassType& rhs) {
        m_state = rhs.m_state;
        m_serializer = rhs.m_serializer;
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
            m_state = std::move(rhs.m_state);    // Use the resource
            m_serializer = rhs.m_serializer;
            rhs.m_serializer = nullptr;
        }
        return *this;
    }

    /// @brief Clear the target function.
    virtual void operator=(std::nullptr_t) noexcept override {
        return this->Clear();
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

    /// @brief Invoke the bound delegate function on the remote. Called by the sender.
    /// @details Invoke remote delegate function asynchronously and do not wait for the 
    /// return value. This function is called by the sender. Dispatches the delegate data to 
    /// the destination remote receiver. `Invoke()` must be called by the destination 
    /// remote receiver to invoke the target function. Always safe to call.
    /// 
    /// All argument data is serialized into a byte buffer (dmq::ByteWriter). The bytes are
    /// sent to the receiver. The receiver deserializes the arguments and invokes the remote
    /// target function. 
    /// 
    /// All user-defined argument data must inherit from ISerializer and implement the 
    /// `read()` and `write()` functions to serialize each data member. 
    /// 
    /// Does not throw exceptions. However, the platform-specific `ISerializer` implementation 
    /// might. Register for error callbacks using `SetErrorHandler()`.
    /// 
    /// @param[in] args The function arguments, if any.
    /// @return A default return value. The return value is *not* returned from the 
    /// target function. Do not use the return value.
    /// @post Do not use the return value as its not valid.
    virtual RetType operator()(Args... args) override {
        (void)SendWithResult(true, std::forward<Args>(args)...);   // reported to the error handler

        // Do not wait for remote to invoke function call
        return RetType();
    }

private:
    friend class dmq::rpc::RemoteDispatcher;
    template <class> friend class dmq::RemoteChannel;

    /// @brief `operator()` that also returns this call's own outcome and
    /// sequence number, which `GetError()` / `GetLastSeqNum()` can't give when
    /// several threads send through one delegate. Reports to the error handler
    /// as `operator()` does. Used by `dmq::rpc::RemoteDispatcher::RemoteInvokeWait()`.
    /// @param[in] throwIfUnhandled See `RemoteDispatchState::RaiseError()`:
    /// false returns an error instead of throwing it when no handler is set.
    detail::RemoteSendResult SendWithResult(bool throwIfUnhandled, Args... args) {
        // The send's outcome, recorded under the send lock and reported once
        // after it: exactly one success or error callback per call
        detail::RemoteSendResult result;
        if (!m_serializer) {
            result.error = DelegateError::ERR_NO_SERIALIZER;
            m_state.Report(result, throwIfUnhandled);
            return result;
        }
        if (!m_state.GetStream()) {
            result.error = DelegateError::ERR_BUFFER;
            m_state.Report(result, throwIfUnhandled);
            return result;
        }

        {
            // Remote delegates may share one stream (e.g. every delegate made from
            // one RemoteChannel); the send mutex keeps their sends from interleaving.
            detail::RemoteSendLock sendLock(m_state.GetSendMutex());
            // Start from an empty stream: a shorter message then carries no
            // tail of the previous one (no RTTI needed for the serializer to check)
            m_state.GetStream()->reset();
            bool writeFailed = false;
#if !defined(__cpp_exceptions) || defined(DMQ_ASSERTS)
            // Serialize all target function arguments into a stream
            m_serializer->Write(*m_state.GetStream(), std::forward<Args>(args)...);
#else
            try {
                // Serialize all target function arguments into a stream
                m_serializer->Write(*m_state.GetStream(), std::forward<Args>(args)...);
            }
            catch (std::exception&) {
                writeFailed = true;
                // A serializer that writes through a stream (Cereal) throws when
                // the ByteWriter refuses a write: report why
                result.error = m_state.GetStream()->overflowed() ? DelegateError::ERR_MESSAGE_TOO_LARGE
                                                                 : DelegateError::ERR_SERIALIZE;
            }
#endif
            // Stream-good check and dispatch are identical regardless of signature
            // or target class - see RemoteDispatchState::SendSerialized().
            if (!writeFailed)
                result = m_state.SendSerialized();
        }

        // Handlers run with the send lock released: one may send again on this
        // delegate or its channel without deadlocking
        m_state.Report(result, throwIfUnhandled);
        return result;
    }

public:
    /// @brief Invoke delegate function asynchronously. Do not wait for return value.
    /// Called by the remote sender. Always safe to call.
    /// @param[in] args The function arguments, if any.
    void AsyncInvoke(Args... args) {
        operator()(std::forward<Args>(args)...);
    }

    /// @brief Invoke the delegate function on the destination receiver. Called by the 
    /// remote destination. The sender serializes all target function arguments. This
    /// function unserializes the argument data and invokes the remote target function.
    /// @details Each source sender call to `operator()` generate a call to `Invoke()` 
    /// on the destination receiver. 
    /// @param[in] is The delegate argument stream created and sent within 
    /// `operator()(Args... args)`.
    /// @return `true` if target function invoked; `false` if error. 
    virtual bool Invoke(ByteReader& is) override {
        static_assert(!(std::disjunction_v<std::is_rvalue_reference<Args>...>),
            "Rvalue reference (T&&) arguments are not allowed on remote delegates");
        static_assert(!std::is_reference_v<RetType>,
            "Reference return values are not allowed on remote delegates (the caller would get a dangling reference)");

        if (!m_serializer) {
            m_state.RaiseError(DelegateError::ERR_NO_SERIALIZER);
            return false;
        }

        if (!is.good()) {
            m_state.RaiseError(DelegateError::ERR_BUFFER);
            return false;
        }

        // A receiver with nothing bound (e.g. a sender-side delegate registered
        // as an endpoint) would drop the message without a word
        if (this->Empty()) {
            m_state.RaiseError(DelegateError::ERR_NO_TARGET);
            return false;
        }

        bool invoked = true;
#if !defined(__cpp_exceptions) || defined(DMQ_ASSERTS)
        if constexpr (ArgCnt::value == 0) {
            BaseType::operator()();
        }
        else {
            // 1. Create a tuple of RemoteArg<T> to hold the temporary storage
            std::tuple<RemoteArg<Args>...> remoteArgs;

            // 2. Use std::apply to unpack the tuple elements
            std::apply([this, &is, &invoked](auto&... rArgs) {

                // 3. Deserialize: Expand the pack to call Read(is, arg1, arg2...)
                // rArgs.Get() returns the reference/pointer to the internal storage
                m_serializer->Read(is, rArgs.Get()...);

                if (!is.fail()) {
                    // 4. Invoke: Expand the pack to call operator()(arg1, arg2...)
                    this->BaseType::operator()(rArgs.Get()...);
                }
                else {
                    invoked = false;
                    this->m_state.RaiseError(DelegateError::ERR_DESERIALIZE);
                }

                }, remoteArgs);
        }
#else
        if constexpr (ArgCnt::value == 0) {
            // No arguments to deserialize, so nothing here can throw a
            // deserialization exception. Let any exception from the target
            // function itself propagate uncaught -- it is an application
            // fault, not a wire-format/serializer fault.
            BaseType::operator()();
        }
        else {
            // 1. Create a tuple of RemoteArg<T> to hold the temporary storage
            std::tuple<RemoteArg<Args>...> remoteArgs;

            // 2. Use std::apply to unpack the tuple elements
            std::apply([this, &is, &invoked](auto&... rArgs) {

                // 3. Deserialize: Expand the pack to call Read(is, arg1, arg2...)
                // rArgs.Get() returns the reference/pointer to the internal storage.
                // Only this step is wrapped in try/catch: an exception here reflects
                // a corrupt stream or serializer bug. The invocation below is
                // deliberately NOT wrapped -- if the bound target function throws,
                // that is an application exception and must propagate to the caller,
                // not be misreported as ERR_DESERIALIZE_EXCEPTION. The error is
                // raised after the catch, so a handler's own throw isn't caught here.
                bool deserializeOk = true;
                try {
                    m_serializer->Read(is, rArgs.Get()...);
                }
                catch (std::exception&) {
                    deserializeOk = false;
                }

                if (!deserializeOk) {
                    invoked = false;
                    this->m_state.RaiseError(DelegateError::ERR_DESERIALIZE_EXCEPTION);
                }
                else if (!is.fail()) {
                    // 4. Invoke: Expand the pack to call operator()(arg1, arg2...)
                    this->BaseType::operator()(rArgs.Get()...);
                }
                else {
                    invoked = false;
                    this->m_state.RaiseError(DelegateError::ERR_DESERIALIZE);
                }

                }, remoteArgs);
        }
#endif

        return invoked;
    }

    /// @brief Get the remote identifier.
    /// @return The remote identifier.
    DelegateRemoteId GetRemoteId() const noexcept { return m_state.GetRemoteId(); }

    /// @brief Set the remote identifier.
    /// @param[in] id The remote identifier.
    void SetRemoteId(DelegateRemoteId id) noexcept { m_state.SetRemoteId(id); }

    /// @brief Set the dispatcher instance used to send to remote
    /// @param[in] dispatcher A dispatcher instance
    void SetDispatcher(IDispatcher* dispatcher) {
        m_state.SetDispatcher(dispatcher);
    }

    /// @brief Set the serializer instance used to serialize/deserialize
    /// function arguments.
    /// @param[in] serializer A serializer instance
    void SetSerializer(ISerializer<RetType(Args...)>* serializer) {
        m_serializer = serializer;
    }

    /// @brief Set the byte buffer that serialized function argument data is
    /// written into.
    /// @param[in] stream The buffer (a dmq::ByteWriter); it must outlive the delegate.
    void SetStream(dmq::ByteWriter* stream) {
        m_state.SetStream(stream);
    }

    /// @brief Set the mutex held while serializing into and dispatching the
    /// stream. Required when several delegates share one stream across threads.
    /// @param[in] mutex The mutex, or nullptr for none. Caller owns it.
    void SetSendMutex(dmq::Mutex* mutex) {
        m_state.SetSendMutex(mutex);
    }

    /// @brief Set the error handler
    /// @param[in] errorHandler The delegate error handler called when
    /// an error is detected.
    void SetErrorHandler(const Delegate<void(DelegateRemoteId, DelegateError, DelegateErrorAux)>& errorHandler) {
        m_state.SetErrorHandler(errorHandler);  // Copy
    }

    /// @brief Set the error handler
    /// @param[in] errorHandler The delegate error handler called when
    /// an error is detected.
    void SetErrorHandler(Delegate<void(DelegateRemoteId, DelegateError, DelegateErrorAux)>&& errorHandler) {
        m_state.SetErrorHandler(std::move(errorHandler));  // Moving the temporary
    }

    /// @brief Clear the error handler
    void ClearErrorHandler() {
        m_state.ClearErrorHandler();
    }

    /// @brief Get the last error code
    /// @return The last error detected
    /// @post Error is reset to SUCCESS after call
    DelegateError GetError() {
        return m_state.GetError();
    }

    /// @brief Get the sequence number assigned by the dispatcher to the most
    /// recent successful dispatch.
    /// @return The last dispatched sequence number, or 0 if nothing has been
    /// dispatched yet.
    uint16_t GetLastSeqNum() const noexcept { return m_state.GetLastSeqNum(); }

private:
    /// Destination remote id, dispatcher, output buffer, last error, last sequence
    /// number, and error handler. Not templated on Sig/TClass — see
    /// `detail::RemoteDispatchState`.
    detail::RemoteDispatchState m_state;

    /// A pointer to the function argument serializer. Kept outside `m_state` since,
    /// unlike everything else there, its pointee type genuinely varies by signature.
    ISerializer<RetType(Args...)>* m_serializer = nullptr;

    // </common_code>
};

template <class R>
class DelegateFunctionRemote; // Not defined

/// @brief `DelegateFunctionRemote<>` class asynchronously invokes a `std::function` target function.
/// @details Caution when binding to a `std::function` using this class. `std::function` cannot be 
/// compared for equality directly in a meaningful way using `operator==`.  
/// 
/// See `DelegateFunction<>` base class for important usage limitations.
/// 
/// @tparam RetType The return type of the bound delegate function.
/// @tparam Args The argument types of the bound delegate function.
template <class RetType, class... Args>
class DelegateFunctionRemote<RetType(Args...)> : public DelegateFunction<RetType(Args...)>, public IRemoteInvoker {
public:
    typedef std::integral_constant<std::size_t, sizeof...(Args)> ArgCnt;
    using FunctionType = std::function<RetType(Args...)>;
    using ClassType = DelegateFunctionRemote<RetType(Args...)>;
    using BaseType = DelegateFunction<RetType(Args...)>;
    DMQ_DELEGATE_CAST_TO(ClassType, BaseType)

    static_assert(!(std::disjunction_v<trait::is_shared_ptr_reference<Args>...>),
        "std::shared_ptr arguments must be passed by value on remote delegates; reference and pointer forms are not allowed");
    static_assert(!(std::disjunction_v<trait::is_double_pointer<Args>...>),
        "Double pointer arguments (Arg**) are not allowed on remote delegates");
    using BaseType::operator=;

    /// @brief Constructor to create a class instance. Typically called by sender. 
    /// @param[in] id The remote delegate identifier.
    DelegateFunctionRemote(DelegateRemoteId id) { m_state.SetRemoteId(id); }

    /// @brief Constructor to create a class instance. Typically called by receiver.
    /// @param[in] func The target `std::function` to store.
    /// @param[in] id The unique remote delegate identifier.
    DelegateFunctionRemote(FunctionType func, DelegateRemoteId id) :
        BaseType(func) {
        Bind(func, id);
    }

    /// @brief Copy constructor that creates a copy of the given instance.
    /// @details This constructor initializes a new object as a copy of the 
    /// provided `rhs` (right-hand side) object. The `rhs` object is used to 
    /// set the state of the new instance.
    /// @param[in] rhs The object to copy from.
    DelegateFunctionRemote(const ClassType& rhs) :
        BaseType(rhs) {
        Assign(rhs);
    }

    /// @brief Move constructor that transfers ownership of resources.
    /// @param[in] rhs The object to move from.
    DelegateFunctionRemote(ClassType&& rhs) noexcept :
        BaseType(std::move(rhs)), m_state(std::move(rhs.m_state)), m_serializer(rhs.m_serializer) {
        rhs.Clear();
        rhs.m_serializer = nullptr;
    }

    DelegateFunctionRemote() = default;

    /// @brief Bind a `std::function` to the delegate.
    /// @details This method associates a member function (`func`) with the delegate. 
    /// Once the function is bound, the delegate can be used to invoke the function.
    /// @param[in] func The `std::function` to bind to the delegate. This function must match 
    /// the signature of the delegate.
    /// @param[in] id The delegate remote identifier.
    void Bind(FunctionType func, DelegateRemoteId id) {
        m_state.SetRemoteId(id);
        BaseType::Bind(func);
    }

    // <common_code>

    /// @brief Assigns the state of one object to another.
    /// @details Copy the state from the `rhs` (right-hand side) object to the
    /// current object.
    /// @param[in] rhs The object whose state is to be copied.
    void Assign(const ClassType& rhs) {
        m_state = rhs.m_state;
        m_serializer = rhs.m_serializer;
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
            m_state = std::move(rhs.m_state);    // Use the resource
            m_serializer = rhs.m_serializer;
            rhs.m_serializer = nullptr;
        }
        return *this;
    }

    /// @brief Clear the target function.
    virtual void operator=(std::nullptr_t) noexcept override {
        return this->Clear();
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

    /// @brief Invoke the bound delegate function on the remote. Called by the sender.
    /// @details Invoke remote delegate function asynchronously and do not wait for the 
    /// return value. This function is called by the sender. Dispatches the delegate data to 
    /// the destination remote receiver. `Invoke()` must be called by the destination 
    /// remote receiver to invoke the target function. Always safe to call.
    /// 
    /// All argument data is serialized into a byte buffer (dmq::ByteWriter). The bytes are
    /// sent to the receiver. The receiver deserializes the arguments and invokes the remote
    /// target function. 
    /// 
    /// All user-defined argument data must inherit from ISerializer and implement the 
    /// `read()` and `write()` functions to serialize each data member. 
    /// 
    /// Does not throw exceptions. However, the platform-specific `ISerializer` implementation 
    /// might. Register for error callbacks using `SetErrorHandler()`.
    /// 
    /// @param[in] args The function arguments, if any.
    /// @return A default return value. The return value is *not* returned from the 
    /// target function. Do not use the return value.
    /// @post Do not use the return value as its not valid.
    virtual RetType operator()(Args... args) override {
        (void)SendWithResult(true, std::forward<Args>(args)...);   // reported to the error handler

        // Do not wait for remote to invoke function call
        return RetType();
    }

private:
    friend class dmq::rpc::RemoteDispatcher;
    template <class> friend class dmq::RemoteChannel;

    /// @brief `operator()` that also returns this call's own outcome and
    /// sequence number, which `GetError()` / `GetLastSeqNum()` can't give when
    /// several threads send through one delegate. Reports to the error handler
    /// as `operator()` does. Used by `dmq::rpc::RemoteDispatcher::RemoteInvokeWait()`.
    /// @param[in] throwIfUnhandled See `RemoteDispatchState::RaiseError()`:
    /// false returns an error instead of throwing it when no handler is set.
    detail::RemoteSendResult SendWithResult(bool throwIfUnhandled, Args... args) {
        // The send's outcome, recorded under the send lock and reported once
        // after it: exactly one success or error callback per call
        detail::RemoteSendResult result;
        if (!m_serializer) {
            result.error = DelegateError::ERR_NO_SERIALIZER;
            m_state.Report(result, throwIfUnhandled);
            return result;
        }
        if (!m_state.GetStream()) {
            result.error = DelegateError::ERR_BUFFER;
            m_state.Report(result, throwIfUnhandled);
            return result;
        }

        {
            // Remote delegates may share one stream (e.g. every delegate made from
            // one RemoteChannel); the send mutex keeps their sends from interleaving.
            detail::RemoteSendLock sendLock(m_state.GetSendMutex());
            // Start from an empty stream: a shorter message then carries no
            // tail of the previous one (no RTTI needed for the serializer to check)
            m_state.GetStream()->reset();
            bool writeFailed = false;
#if !defined(__cpp_exceptions) || defined(DMQ_ASSERTS)
            // Serialize all target function arguments into a stream
            m_serializer->Write(*m_state.GetStream(), std::forward<Args>(args)...);
#else
            try {
                // Serialize all target function arguments into a stream
                m_serializer->Write(*m_state.GetStream(), std::forward<Args>(args)...);
            }
            catch (std::exception&) {
                writeFailed = true;
                // A serializer that writes through a stream (Cereal) throws when
                // the ByteWriter refuses a write: report why
                result.error = m_state.GetStream()->overflowed() ? DelegateError::ERR_MESSAGE_TOO_LARGE
                                                                 : DelegateError::ERR_SERIALIZE;
            }
#endif
            // Stream-good check and dispatch are identical regardless of signature
            // or target class - see RemoteDispatchState::SendSerialized().
            if (!writeFailed)
                result = m_state.SendSerialized();
        }

        // Handlers run with the send lock released: one may send again on this
        // delegate or its channel without deadlocking
        m_state.Report(result, throwIfUnhandled);
        return result;
    }

public:
    /// @brief Invoke delegate function asynchronously. Do not wait for return value.
    /// Called by the remote sender. Always safe to call.
    /// @param[in] args The function arguments, if any.
    void AsyncInvoke(Args... args) {
        operator()(std::forward<Args>(args)...);
    }

    /// @brief Invoke the delegate function on the destination receiver. Called by the 
    /// remote destination. The sender serializes all target function arguments. This
    /// function unserializes the argument data and invokes the remote target function.
    /// @details Each source sender call to `operator()` generate a call to `Invoke()` 
    /// on the destination receiver. 
    /// @param[in] is The delegate argument stream created and sent within 
    /// `operator()(Args... args)`.
    /// @return `true` if target function invoked; `false` if error. 
    virtual bool Invoke(ByteReader& is) override {
        static_assert(!(std::disjunction_v<std::is_rvalue_reference<Args>...>),
            "Rvalue reference (T&&) arguments are not allowed on remote delegates");
        static_assert(!std::is_reference_v<RetType>,
            "Reference return values are not allowed on remote delegates (the caller would get a dangling reference)");

        if (!m_serializer) {
            m_state.RaiseError(DelegateError::ERR_NO_SERIALIZER);
            return false;
        }

        if (!is.good()) {
            m_state.RaiseError(DelegateError::ERR_BUFFER);
            return false;
        }

        // A receiver with nothing bound (e.g. a sender-side delegate registered
        // as an endpoint) would drop the message without a word
        if (this->Empty()) {
            m_state.RaiseError(DelegateError::ERR_NO_TARGET);
            return false;
        }

        bool invoked = true;
#if !defined(__cpp_exceptions) || defined(DMQ_ASSERTS)
        if constexpr (ArgCnt::value == 0) {
            BaseType::operator()();
        }
        else {
            // 1. Create a tuple of RemoteArg<T> to hold the temporary storage
            std::tuple<RemoteArg<Args>...> remoteArgs;

            // 2. Use std::apply to unpack the tuple elements
            std::apply([this, &is, &invoked](auto&... rArgs) {

                // 3. Deserialize: Expand the pack to call Read(is, arg1, arg2...)
                // rArgs.Get() returns the reference/pointer to the internal storage
                m_serializer->Read(is, rArgs.Get()...);

                if (!is.fail()) {
                    // 4. Invoke: Expand the pack to call operator()(arg1, arg2...)
                    this->BaseType::operator()(rArgs.Get()...);
                }
                else {
                    invoked = false;
                    this->m_state.RaiseError(DelegateError::ERR_DESERIALIZE);
                }

                }, remoteArgs);
        }
#else
        if constexpr (ArgCnt::value == 0) {
            // No arguments to deserialize, so nothing here can throw a
            // deserialization exception. Let any exception from the target
            // function itself propagate uncaught -- it is an application
            // fault, not a wire-format/serializer fault.
            BaseType::operator()();
        }
        else {
            // 1. Create a tuple of RemoteArg<T> to hold the temporary storage
            std::tuple<RemoteArg<Args>...> remoteArgs;

            // 2. Use std::apply to unpack the tuple elements
            std::apply([this, &is, &invoked](auto&... rArgs) {

                // 3. Deserialize: Expand the pack to call Read(is, arg1, arg2...)
                // rArgs.Get() returns the reference/pointer to the internal storage.
                // Only this step is wrapped in try/catch: an exception here reflects
                // a corrupt stream or serializer bug. The invocation below is
                // deliberately NOT wrapped -- if the bound target function throws,
                // that is an application exception and must propagate to the caller,
                // not be misreported as ERR_DESERIALIZE_EXCEPTION. The error is
                // raised after the catch, so a handler's own throw isn't caught here.
                bool deserializeOk = true;
                try {
                    m_serializer->Read(is, rArgs.Get()...);
                }
                catch (std::exception&) {
                    deserializeOk = false;
                }

                if (!deserializeOk) {
                    invoked = false;
                    this->m_state.RaiseError(DelegateError::ERR_DESERIALIZE_EXCEPTION);
                }
                else if (!is.fail()) {
                    // 4. Invoke: Expand the pack to call operator()(arg1, arg2...)
                    this->BaseType::operator()(rArgs.Get()...);
                }
                else {
                    invoked = false;
                    this->m_state.RaiseError(DelegateError::ERR_DESERIALIZE);
                }

                }, remoteArgs);
        }
#endif

        return invoked;
    }

    /// @brief Get the remote identifier.
    /// @return The remote identifier.
    DelegateRemoteId GetRemoteId() const noexcept { return m_state.GetRemoteId(); }

    /// @brief Set the remote identifier.
    /// @param[in] id The remote identifier.
    void SetRemoteId(DelegateRemoteId id) noexcept { m_state.SetRemoteId(id); }

    /// @brief Set the dispatcher instance used to send to remote
    /// @param[in] dispatcher A dispatcher instance
    void SetDispatcher(IDispatcher* dispatcher) {
        m_state.SetDispatcher(dispatcher);
    }

    /// @brief Set the serializer instance used to serialize/deserialize
    /// function arguments.
    /// @param[in] serializer A serializer instance
    void SetSerializer(ISerializer<RetType(Args...)>* serializer) {
        m_serializer = serializer;
    }

    /// @brief Set the byte buffer that serialized function argument data is
    /// written into.
    /// @param[in] stream The buffer (a dmq::ByteWriter); it must outlive the delegate.
    void SetStream(dmq::ByteWriter* stream) {
        m_state.SetStream(stream);
    }

    /// @brief Set the mutex held while serializing into and dispatching the
    /// stream. Required when several delegates share one stream across threads.
    /// @param[in] mutex The mutex, or nullptr for none. Caller owns it.
    void SetSendMutex(dmq::Mutex* mutex) {
        m_state.SetSendMutex(mutex);
    }

    /// @brief Set the error handler
    /// @param[in] errorHandler The delegate error handler called when
    /// an error is detected.
    void SetErrorHandler(const Delegate<void(DelegateRemoteId, DelegateError, DelegateErrorAux)>& errorHandler) {
        m_state.SetErrorHandler(errorHandler);  // Copy
    }

    /// @brief Set the error handler
    /// @param[in] errorHandler The delegate error handler called when
    /// an error is detected.
    void SetErrorHandler(Delegate<void(DelegateRemoteId, DelegateError, DelegateErrorAux)>&& errorHandler) {
        m_state.SetErrorHandler(std::move(errorHandler));  // Moving the temporary
    }

    /// @brief Clear the error handler
    void ClearErrorHandler() {
        m_state.ClearErrorHandler();
    }

    /// @brief Get the last error code
    /// @return The last error detected
    /// @post Error is reset to SUCCESS after call
    DelegateError GetError() {
        return m_state.GetError();
    }

    /// @brief Get the sequence number assigned by the dispatcher to the most
    /// recent successful dispatch.
    /// @return The last dispatched sequence number, or 0 if nothing has been
    /// dispatched yet.
    uint16_t GetLastSeqNum() const noexcept { return m_state.GetLastSeqNum(); }

private:
    /// Destination remote id, dispatcher, output buffer, last error, last sequence
    /// number, and error handler. Not templated on Sig/TClass — see
    /// `detail::RemoteDispatchState`.
    detail::RemoteDispatchState m_state;

    /// A pointer to the function argument serializer. Kept outside `m_state` since,
    /// unlike everything else there, its pointee type genuinely varies by signature.
    ISerializer<RetType(Args...)>* m_serializer = nullptr;

    // </common_code>
};

/// @brief Creates an asynchronous delegate that binds to a free function.
/// @tparam RetType The return type of the free function.
/// @tparam Args The types of the function arguments.
/// @param[in] func A pointer to the free function to bind to the delegate.
/// @param[in] id The delegate remote identifier.
/// @return A `DelegateFreeRemote` object bound to the specified free function and id.
template <class RetType, class... Args>
auto MakeDelegate(RetType(*func)(Args... args), DelegateRemoteId id) {
    return DelegateFreeRemote<RetType(Args...)>(func, id);
}

/// @brief Creates an asynchronous delegate that binds to a non-const member function.
/// @tparam TClass The class type that contains the member function.
/// @tparam RetType The return type of the member function.
/// @tparam Args The types of the function arguments.
/// @param[in] object A pointer to the instance of `TClass` that will be used for the delegate.
/// @param[in] func A pointer to the non-const member function of `TClass` to bind to the delegate.
/// @param[in] id The delegate remote identifier.
/// @return A `DelegateMemberRemote` object bound to the specified non-const member function and id.
template <class TClass, class RetType, class... Args>
auto MakeDelegate(TClass* object, RetType(TClass::* func)(Args... args), DelegateRemoteId id) {
    return DelegateMemberRemote<TClass, RetType(Args...)>(object, func, id);
}

/// @brief Creates an asynchronous delegate that binds to a const member function.
/// @tparam TClass The class type that contains the const member function.
/// @tparam RetType The return type of the member function.
/// @tparam Args The types of the function arguments.
/// @param[in] object A pointer to the instance of `TClass` that will be used for the delegate.
/// @param[in] func A pointer to the const member function of `TClass` to bind to the delegate.
/// @param[in] id The delegate remote identifier.
/// @return A `DelegateMemberRemote` object bound to the specified const member function and id.
template <class TClass, class RetType, class... Args>
auto MakeDelegate(TClass* object, RetType(TClass::* func)(Args... args) const, DelegateRemoteId id) {
    return DelegateMemberRemote<TClass, RetType(Args...)>(object, func, id);
}

/// @brief Creates a delegate that binds to a const member function.
/// @tparam TClass The const class type that contains the const member function.
/// @tparam RetType The return type of the member function.
/// @tparam Args The types of the function arguments.
/// @param[in] object A pointer to the instance of `TClass` that will be used for the delegate.
/// @param[in] func A pointer to the non-const member function of `TClass` to bind to the delegate.
/// @param[in] id The delegate remote identifier.
/// @return A `DelegateMemberRemote` object bound to the specified non-const member function.
template <class TClass, class RetType, class... Args>
auto MakeDelegate(const TClass* object, RetType(TClass::* func)(Args... args) const, DelegateRemoteId id) {
    return DelegateMemberRemote<const TClass, RetType(Args...)>(object, func, id);
}

/// @brief Creates an asynchronous delegate that binds to a non-const member function using a shared pointer.
/// @tparam TClass The class type that contains the member function.
/// @tparam RetType The return type of the member function.
/// @tparam Args The types of the function arguments.
/// @param[in] object A shared pointer to the instance of `TClass` that will be used for the delegate.
/// @param[in] func A pointer to the non-const member function of `TClass` to bind to the delegate.
/// @param[in] id The delegate remote identifier.
/// @return A `DelegateMemberRemote` shared pointer bound to the specified non-const member function and id.
template <class TClass, class RetVal, class... Args>
auto MakeDelegate(std::shared_ptr<TClass> object, RetVal(TClass::* func)(Args... args), DelegateRemoteId id) {
    return DelegateMemberRemote<TClass, RetVal(Args...)>(object, func, id);
}

/// @brief Creates an asynchronous delegate that binds to a const member function using a shared pointer.
/// @tparam TClass The class type that contains the member function.
/// @tparam RetVal The return type of the member function.
/// @tparam Args The types of the function arguments.
/// @param[in] object A shared pointer to the instance of `TClass` that will be used for the delegate.
/// @param[in] func A pointer to the const member function of `TClass` to bind to the delegate.
/// @param[in] id The delegate remote identifier.
/// @return A `DelegateMemberRemote` shared pointer bound to the specified const member function and id.
template <class TClass, class RetVal, class... Args>
auto MakeDelegate(std::shared_ptr<TClass> object, RetVal(TClass::* func)(Args... args) const, DelegateRemoteId id) {
    return DelegateMemberRemote<TClass, RetVal(Args...)>(object, func, id);
}

/// @brief Creates an asynchronous delegate that binds to a `std::function`.
/// @tparam RetType The return type of the `std::function`.
/// @tparam Args The types of the function arguments.
/// @param[in] func The `std::function` to bind to the delegate.
/// @param[in] id The delegate remote identifier.
/// @return A `DelegateFunctionRemote` object bound to the specified `std::function` and id.
template <class RetType, class... Args>
auto MakeDelegate(std::function<RetType(Args...)> func, DelegateRemoteId id) {
    return DelegateFunctionRemote<RetType(Args...)>(func, id);
}

/// @brief Creates an asynchronous delegate that binds to a raw lambda or functor.
/// @tparam F The lambda or functor type.
/// @param[in] func The lambda or functor to bind.
/// @param[in] id The delegate remote identifier.
/// @return A `DelegateFunctionRemote` object bound to the specified lambda or functor and id.
template <typename F, typename = std::enable_if_t<trait::is_callable<F>::value>>
auto MakeDelegate(F&& func, DelegateRemoteId id) {
    using Sig = typename trait::function_traits<decltype(&std::remove_reference_t<F>::operator())>::function_type;
    DelegateFunctionRemote<Sig> delegate(std::forward<F>(func), id);
    DMQ_SET_CALLABLE_TYPE(delegate, F, Sig);
    return delegate;
}

}

DMQ_OPTIMIZE_OFF

#endif
