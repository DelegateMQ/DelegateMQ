#ifndef DMQ_SERVICE_LINK_H
#define DMQ_SERVICE_LINK_H

/// @file ServiceLink.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Request/reply over a DataBus link: a remote call that returns a value.
///
/// Publish/subscribe is one-way, and RemoteDispatcher::RemoteInvokeWait() only
/// says a message arrived (its ACK), not what the far side did. ServiceLink adds
/// the confirmed command: send a request to a peer, get its handler's reply, or
/// a status saying why not. It shares the link (and its Participant) with the
/// link's published topics, so telemetry and commands use one serial line or
/// one UDP port.
///
/// @code
/// // Both sides, at startup: the service's remote ID and serializers
/// ServiceLink link(participant, transport);        // point-to-point link
/// link.AddService<ReadParamReq, ReadParamRep>(READ_PARAM_ID, reqSer, repSer);
///
/// // Server (e.g. the I/O MCU): the handler's result is sent back
/// link.Serve<ReadParamReq, ReadParamRep>(READ_PARAM_ID, MakeDelegate(this, &Io::ReadParam), &ioThread);
/// RequestResult<ReadParamRep> Io::ReadParam(const ReadParamReq& req) {
///     if (!Valid(req)) return RequestStatus::REJECTED;
///     return ReadParamRep{ ... };                  // OK
/// }
///
/// // Client: blocking, with a deadline ...
/// auto r = link.Request<ReadParamReq, ReadParamRep>(READ_PARAM_ID, req, 200ms);
/// if (r) Use(*r.value); else Report(r.status);
///
/// // ... or asynchronous: the result arrives through the delegate (an async
/// // delegate puts it on that thread). Call ProcessTimeouts() periodically.
/// link.RequestAsync<ReadParamReq, ReadParamRep>(READ_PARAM_ID, req, 200ms,
///     MakeDelegate(this, &Process::OnReadParam, processThread));
/// @endcode
///
/// **On the wire:** a request and its reply both travel on the service's remote
/// ID, through the link's Participant: the payload from the service's own
/// serializers, then an 8-byte envelope (request ID, requester node ID, request
/// or reply, status, version). The envelope is a trailer, not a header, because
/// every serializer starts its Write() with os.reset(); any ISerializer works,
/// and the DmqHeader is unchanged.
///
/// **Routes:** each peer is a route (AddRoute(nodeId, transport)) on which
/// requests to it and replies to it are sent. A reply goes back to the route of
/// the requester's node ID (DmqHeader::SetLocalNodeId(), carried in the
/// envelope). A route added with node ID 0 takes any node (a point-to-point
/// link); with several requesters, give each its own node ID and route.
///
/// **Threads:** the link's Participant::ProcessIncoming() thread receives
/// requests and replies. A blocking Request() on that thread would wait for a
/// reply it can never receive: it returns WOULD_DEADLOCK instead (the thread is
/// recorded as messages arrive, or with SetReceiveThread()). A server handler
/// runs on that thread too unless Serve() is given a handler thread; a slow
/// handler needs one, or it delays everything else the link receives.
///
/// **Memory:** fixed tables (dmq::SERVICE_MAX_PENDING requests in flight,
/// SERVICE_MAX_SERVICES services, SERVICE_MAX_ROUTES routes), and one
/// dmq::Semaphore per pending slot, created on that slot's first blocking
/// request and kept. A blocking request allocates nothing after that; an async
/// one allocates its completion (pool).
///
/// **Retries:** send requests and replies through a reliable transport. A
/// retried request is dropped as a duplicate by the server's Participant, so a
/// transport retry never runs a handler twice. A request the application sends
/// again after a timeout does: make commands set a state ("set valve open"),
/// not toggle one.
///
/// Thread ports only (it waits on a semaphore and dispatches to threads).

#include "Participant.h"
#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/delegate/UnicastDelegate.h"
#include "delegate-mq/delegate/DelegateAsync.h"
#include "delegate-mq/delegate/Signal.h"
#include "delegate-mq/delegate/Semaphore.h"     // dmq::Semaphore on the desktop ports
#include "delegate-mq/extras/dispatcher/Dispatcher.h"
#include "delegate-mq/port/transport/common/ITransport.h"
#include "delegate-mq/port/transport/common/DmqHeader.h"
#include "delegate-mq/port/os/common/HangGuard.h"
#include <array>
#include <chrono>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>

#if !defined(DMQ_HAS_THREADING)
    #error "ServiceLink waits on semaphores and dispatches to threads: it needs a thread port (DMQ_THREAD_*)"
#endif

namespace dmq::databus {

/// @brief Why a request didn't return a value (OK when it did).
enum class RequestStatus : uint8_t {
    OK = 0,
    TIMEOUT,          ///< No reply before the deadline (the request or the reply was lost, or is late)
    CANCELLED,        ///< Cancel(), CancelAll(), or the ServiceLink was destroyed
    TABLE_FULL,       ///< dmq::SERVICE_MAX_PENDING requests already in flight on this link
    NO_SERVER,        ///< The peer has the service, but no handler (Serve())
    UNKNOWN_SERVICE,  ///< The service isn't registered on this link (AddService())
    REJECTED,         ///< The server's handler refused the request
    HANDLER_FAILED,   ///< The server's handler couldn't produce a reply
    WOULD_DEADLOCK,   ///< Blocking Request() on the thread that receives this link's messages
    SEND_FAILED,      ///< The transport didn't send the request
    BAD_MESSAGE,      ///< A request or reply that couldn't be written or read
    NO_ROUTE,         ///< No route to the peer (AddRoute()), or for the requester's node ID
};

/// @brief RequestStatus as text, for logs.
inline const char* ToString(RequestStatus s)
{
    switch (s) {
    case RequestStatus::OK:              return "OK";
    case RequestStatus::TIMEOUT:         return "TIMEOUT";
    case RequestStatus::CANCELLED:       return "CANCELLED";
    case RequestStatus::TABLE_FULL:      return "TABLE_FULL";
    case RequestStatus::NO_SERVER:       return "NO_SERVER";
    case RequestStatus::UNKNOWN_SERVICE: return "UNKNOWN_SERVICE";
    case RequestStatus::REJECTED:        return "REJECTED";
    case RequestStatus::HANDLER_FAILED:  return "HANDLER_FAILED";
    case RequestStatus::WOULD_DEADLOCK:  return "WOULD_DEADLOCK";
    case RequestStatus::SEND_FAILED:     return "SEND_FAILED";
    case RequestStatus::BAD_MESSAGE:     return "BAD_MESSAGE";
    case RequestStatus::NO_ROUTE:        return "NO_ROUTE";
    }
    return "?";
}

/// @brief A request's outcome: the reply's value, or the status saying why
/// there is none. A server handler returns one too: `return rep;` is OK,
/// `return RequestStatus::REJECTED;` an error.
template <class Rep>
struct RequestResult
{
    RequestStatus status = RequestStatus::TIMEOUT;
    std::optional<Rep> value;           ///< Set when status is OK

    RequestResult() = default;
    RequestResult(const Rep& v) : status(RequestStatus::OK), value(v) {}
    RequestResult(Rep&& v) : status(RequestStatus::OK), value(std::move(v)) {}
    RequestResult(RequestStatus s) : status(s) {}

    explicit operator bool() const { return status == RequestStatus::OK && value.has_value(); }
};

/// @brief Identifies an async request, for Cancel(). 0: none (it failed at once).
using RequestId = uint32_t;

namespace detail {

class ServiceLinkState;

/// The 8-byte envelope after each request's and reply's payload (a trailer)
enum class ServiceKind : uint8_t { REQUEST = 1, REPLY = 2 };
inline constexpr uint8_t SERVICE_ENVELOPE_VERSION = 1;
inline constexpr size_t SERVICE_ENVELOPE_SIZE = 8;

struct ServiceEnvelope
{
    RequestId requestId = 0;
    uint8_t node = 0;                   // the requester's node ID (in a reply too)
    ServiceKind kind = ServiceKind::REQUEST;
    RequestStatus status = RequestStatus::OK;
};

inline void WriteEnvelope(dmq::ByteWriter& os, const ServiceEnvelope& e)
{
    const char b[SERVICE_ENVELOPE_SIZE] = {
        static_cast<char>((e.requestId >> 24) & 0xFF), static_cast<char>((e.requestId >> 16) & 0xFF),
        static_cast<char>((e.requestId >> 8) & 0xFF),  static_cast<char>(e.requestId & 0xFF),
        static_cast<char>(e.node), static_cast<char>(e.kind), static_cast<char>(e.status),
        static_cast<char>(SERVICE_ENVELOPE_VERSION) };
    os.write(b, sizeof(b));
}

inline bool ReadEnvelope(dmq::ByteReader& is, ServiceEnvelope& e)
{
    char b[SERVICE_ENVELOPE_SIZE] = {};
    is.read(b, sizeof(b));
    if (is.fail() || static_cast<uint8_t>(b[7]) != SERVICE_ENVELOPE_VERSION)
        return false;
    const auto u = [&b](int i) { return static_cast<uint32_t>(static_cast<uint8_t>(b[i])); };
    e.requestId = (u(0) << 24) | (u(1) << 16) | (u(2) << 8) | u(3);
    e.node = static_cast<uint8_t>(b[4]);
    e.kind = static_cast<ServiceKind>(b[5]);
    e.status = static_cast<RequestStatus>(b[6]);
    // 0 means "no request"; a status past the last one is corrupt; a request
    // carries no status
    if (e.requestId == 0 || static_cast<uint8_t>(b[6]) > static_cast<uint8_t>(RequestStatus::NO_ROUTE))
        return false;
    if (e.kind == ServiceKind::REQUEST)
        return e.status == RequestStatus::OK;
    return e.kind == ServiceKind::REPLY;
}

// Typed serializer calls behind plain function pointers, so the link's core
// isn't a template (one instantiation per message type, not per call site)
using WriteFn = void (*)(void* serializer, dmq::ByteWriter& os, const void* value);
using ReadFn = bool (*)(void* serializer, dmq::ByteReader& is, void* out);   // out: std::optional<T>*

// A serializer that throws (msgpack, cereal: bad input, a full ByteWriter)
// fails the buffer instead, as DelegateRemote does, so no exception skips the
// link's counters or leaks a request slot
template <class T>
void WriteValue(void* serializer, dmq::ByteWriter& os, const void* value)
{
#if !defined(__cpp_exceptions) || defined(DMQ_ASSERTS)
    static_cast<dmq::ISerializer<void(T)>*>(serializer)->Write(os, *static_cast<const T*>(value));
#else
    try {
        static_cast<dmq::ISerializer<void(T)>*>(serializer)->Write(os, *static_cast<const T*>(value));
    }
    catch (std::exception&) {
        os.setfail();
    }
#endif
}

/// Read a T from is; false (is failed) if it can't be read
template <class T>
bool ReadInto(void* serializer, dmq::ByteReader& is, T& value)
{
#if !defined(__cpp_exceptions) || defined(DMQ_ASSERTS)
    static_cast<dmq::ISerializer<void(T)>*>(serializer)->Read(is, value);
#else
    try {
        static_cast<dmq::ISerializer<void(T)>*>(serializer)->Read(is, value);
    }
    catch (std::exception&) {
        is.setfail();
    }
#endif
    return !is.fail();
}

template <class T>
bool ReadValue(void* serializer, dmq::ByteReader& is, void* out)
{
    T value{};
    if (!ReadInto<T>(serializer, is, value))
        return false;
    static_cast<std::optional<T>*>(out)->emplace(std::move(value));
    return true;
}

/// A server's typed handler (ServiceHandler<Req, Rep>)
class ServiceHandlerBase
{
public:
    XALLOCATOR
    virtual ~ServiceHandlerBase() = default;
    /// On the receive thread; the request's payload is next in is
    virtual void OnRequest(const std::shared_ptr<ServiceLinkState>& state, dmq::DelegateRemoteId id,
                           const ServiceEnvelope& env, dmq::ByteReader& is) = 0;

    // The service's serializers (AddService()), set by ServiceLinkState::Serve()
    void* reqSer = nullptr;             // ISerializer<void(Req)>*
    void* repSer = nullptr;             // ISerializer<void(Rep)>*
};

/// An async request's typed completion (AsyncCompletion<Rep>)
class AsyncCompletionBase
{
public:
    XALLOCATOR
    virtual ~AsyncCompletionBase() = default;
    /// The reply's payload is next in is when status is OK (else is is
    /// nullptr), read with repSer (the service's ISerializer<void(Rep)>*)
    virtual void Complete(RequestStatus status, dmq::ByteReader* is, void* repSer) = 0;
};

/// Registered on the Participant for a service's remote ID: hands each
/// request and reply to the link. Holds the link weakly, so a link destroyed
/// while a message is being delivered only drops it.
class ServiceInvoker : public dmq::IRemoteInvoker
{
public:
    XALLOCATOR
    ServiceInvoker(std::weak_ptr<ServiceLinkState> state, dmq::DelegateRemoteId id)
        : m_state(std::move(state)), m_id(id) {}
    bool Invoke(dmq::ByteReader& is) override;
private:
    std::weak_ptr<ServiceLinkState> m_state;
    dmq::DelegateRemoteId m_id;
};

/// A ServiceLink's state, shared with its ServiceInvokers and with server
/// handlers running on their own thread. Not a template: the typed parts are
/// the function pointers and handler objects above.
class ServiceLinkState : public std::enable_shared_from_this<ServiceLinkState>
{
public:
    XALLOCATOR

    ServiceLinkState() = default;

    ServiceLinkState(const ServiceLinkState&) = delete;
    ServiceLinkState& operator=(const ServiceLinkState&) = delete;

    dmq::Signal<void(dmq::DelegateRemoteId, RequestId, RequestStatus)> OnDropped;

    /// false: the table is full (DMQ_SERVICE_MAX_ROUTES), or faults with faultWhenFull
    bool AddRoute(uint8_t nodeId, dmq::transport::ITransport& out, bool faultWhenFull)
    {
        bool genChanged = false;
        bool ok = false;
        RouteGens gens;
        {
            dmq::LockGuard<dmq::Mutex> lock(m_lock);
            ok = AddRouteLocked(nodeId, out, faultWhenFull, genChanged);
            if (genChanged)
                SnapshotGensLocked(gens);
        }
        if (genChanged)
            ApplySendGens(gens);
        return ok;
    }

    /// A route to keep, for RemoveRouteKeeping()
    struct RouteSpec
    {
        uint8_t node = 0;
        dmq::transport::ITransport* transport = nullptr;
    };

    /// RemoveRoute(out), then add the remaining peers' routes again, under
    /// one lock: a peer that got no route (a 3rd node-0 peer, or a full
    /// table) may get one now, so the table always matches the peer set.
    bool RemoveRouteKeeping(dmq::transport::ITransport& out, const RouteSpec* keep, size_t keepCount)
    {
        return RemoveRoutes(&out, 0, /*clearAll=*/false, keep, keepCount);
    }

    /// True while this thread is inside Send() (a send failure callback,
    /// e.g. NetworkNode::OnDeliveryFailed, runs there). m_sendLock is held.
    bool IsSendingOnThisThread() const
    {
        return m_sending.load() && m_sendOwner.load() == dmq::ThisThread::CurrentKey();
    }

    void SetName(const char* name) { m_name.Set(name); }

    /// Wait for a Send() in progress on another thread to finish.
    void WaitSendIdle()
    {
        if (IsSendingOnThisThread())
            return;
        dmq::LockGuard<dmq::Mutex> sendLock(m_sendLock);
    }

private:
    bool AddRouteLocked(uint8_t nodeId, dmq::transport::ITransport& out, bool faultWhenFull, bool& genChanged)
    {
        Route* free = nullptr;
        size_t noIdCount = 0;
        for (size_t i = 0; i < m_routes.size(); ++i) {
            auto& r = m_routes[i];
            // A node's route is replaced; node-0 routes (no ID) accumulate,
            // one per transport
            if (r.used && r.node == nodeId && (nodeId != 0 || r.transport == &out)) {
                if (r.transport != &out) {
                    r.transport = &out;
                    ++r.gen;
                    genChanged = true;
                }
                return true;
            }
            if (r.used && r.node == 0) noIdCount++;
            if (!r.used && free == nullptr) free = &r;
        }
        // Two routes without an ID already make node 0 ambiguous (never used,
        // see FindRouteLocked()): a third adds nothing, and takes no slot
        if (nodeId == 0 && noIdCount >= 2)
            return true;
        if (free == nullptr) {
            // More peers than DMQ_SERVICE_MAX_ROUTES
            DMQ_ASSERT_TRUE(!faultWhenFull);
            return false;
        }
        free->used = true;
        free->node = nodeId;
        free->transport = &out;
        return true;
    }

    /// Every route's gen after a change, numbered so ApplySendGens() never
    /// replaces a newer copy with an older one
    struct RouteGens
    {
        uint32_t version = 0;
        std::array<uint32_t, dmq::SERVICE_MAX_ROUTES> gen{};
    };

    /// Copy every route's gen, for ApplySendGens(). Caller holds m_lock.
    void SnapshotGensLocked(RouteGens& out)
    {
        out.version = ++m_routesVersion;
        for (size_t i = 0; i < m_routes.size(); ++i)
            out.gen[i] = m_routes[i].gen;
    }

    /// Mirror the gens into m_sendRouteGen, with m_lock NOT held: m_sendLock is
    /// held across a send, whose failure callbacks may take m_lock (removing
    /// a peer), so it is never taken under m_lock. Waits for a send in
    /// progress, so a changed route's transport may close once this returns.
    /// Not on the sending thread itself (a failure callback inside Send()
    /// removing a peer): it already holds m_sendLock, a non-recursive mutex.
    /// Between m_lock's release and this, a request that finds a replaced
    /// route (same slot, new transport) sees a newer gen than the copy and
    /// completes with NO_ROUTE, reported like any other.
    void ApplySendGens(const RouteGens& gens)
    {
        if (IsSendingOnThisThread()) {
            ApplySendGensSendLocked(gens);
            return;
        }
        dmq::LockGuard<dmq::Mutex> sendLock(m_sendLock);
        ApplySendGensSendLocked(gens);
    }

    void ApplySendGensSendLocked(const RouteGens& gens)
    {
        // Another change applied a newer copy first: keep it (the difference
        // is signed so the counter may wrap)
        if (static_cast<int32_t>(gens.version - m_sendVersion) <= 0)
            return;
        m_sendVersion = gens.version;
        m_sendRouteGen = gens.gen;
    }

public:
    void AddService(dmq::DelegateRemoteId id, dmq::TypeId reqType, dmq::TypeId repType, void* reqSer, void* repSer)
    {
        // The library's own IDs (the ACK, heartbeats, diagnostics) never
        // reach a service
        DMQ_ASSERT_TRUE(!Participant::IsReservedRemoteId(id));
        dmq::LockGuard<dmq::Mutex> lock(m_lock);
        Service* free = nullptr;
        for (auto& s : m_services) {
            DMQ_ASSERT_TRUE(!(s.used && s.id == id));     // added twice
            if (!s.used && free == nullptr) free = &s;
        }
        // More services than DMQ_SERVICE_MAX_SERVICES
        DMQ_ASSERT_TRUE(free != nullptr);
        auto invoker = dmq::xmake_shared<ServiceInvoker>(weak_from_this(), id);
        if (m_in != nullptr)
            AttachInvokerLocked(id, invoker);
        free->used = true;
        free->id = id;
        free->reqType = reqType;
        free->repType = repType;
        free->reqSer = reqSer;
        free->repSer = repSer;
        free->invoker = std::move(invoker);
    }

    void Serve(dmq::DelegateRemoteId id, dmq::TypeId reqType, dmq::TypeId repType,
               std::shared_ptr<ServiceHandlerBase> handler)
    {
        dmq::LockGuard<dmq::Mutex> lock(m_lock);
        Service* s = FindServiceLocked(id);
        // Serve() before AddService(), or with other types than it registered
        DMQ_ASSERT_TRUE(s != nullptr && s->reqType == reqType && s->repType == repType);
        handler->reqSer = s->reqSer;
        handler->repSer = s->repSer;
        s->handler = std::move(handler);
    }

    /// The caller is the thread that receives this link's messages: by its
    /// IThread, or by its key for a thread without one (Detach() or a blocking
    /// Request() from inside a handler there must not wait for that handler)
    bool OnReceiveThreadLocked() const
    {
        dmq::IThread* current = dmq::ThisThread::GetCurrent();
        if (current != nullptr && current == m_recvThread)
            return true;
        return m_recvKey != 0 && m_recvKey == dmq::ThisThread::CurrentKey();
    }

    void SetReceiveThread(dmq::IThread* thread)
    {
        dmq::LockGuard<dmq::Mutex> lock(m_lock);
        m_recvThread = thread;
        m_clearRecvThread = false;      // a handler's Detach() no longer clears this one
    }

    /// Blocking request: the reply's value goes to *out (a std::optional<Rep>)
    RequestStatus Call(dmq::DelegateRemoteId id, uint8_t peer, dmq::TypeId reqType, dmq::TypeId repType,
                       WriteFn write, const void* req, ReadFn read, void* out, dmq::Duration timeout)
    {
        Pending* slot = nullptr;
        Begun b;
        {
            dmq::LockGuard<dmq::Mutex> lock(m_lock);
            const RequestStatus st = BeginLocked(id, peer, reqType, repType, /*blocking=*/true, slot, b);
            if (st != RequestStatus::OK)
                return st;
            slot->blocking = true;
            slot->read = read;
            slot->readSer = b.repSer;
            slot->out = out;
            m_blocked++;
        }
        // Frees the slot and leaves m_blocked on every way out (Detach() and
        // Shutdown() wait for m_blocked), a throw included
        struct Leave {
            ServiceLinkState& s;
            Pending* slot;
            ~Leave() {
                dmq::LockGuard<dmq::Mutex> lock(s.m_lock);
                slot->Free();
                s.m_blocked--;
            }
        };
        const Leave leave{ *this, slot };

        RequestStatus st = SendRequest(id, b, write, req);
        if (st == RequestStatus::OK)
            (void)slot->sem->Wait(timeout);

        dmq::LockGuard<dmq::Mutex> lock(m_lock);
        if (st == RequestStatus::OK)
            st = slot->done ? slot->status : RequestStatus::TIMEOUT;
        return st;
    }

    /// Async request: the completion is called once, with the reply or a status
    RequestId CallAsync(dmq::DelegateRemoteId id, uint8_t peer, dmq::TypeId reqType, dmq::TypeId repType,
                        WriteFn write, const void* req, std::shared_ptr<AsyncCompletionBase> completion,
                        dmq::Duration timeout)
    {
        Pending* slot = nullptr;
        Begun b;
        RequestStatus st;
        {
            dmq::LockGuard<dmq::Mutex> lock(m_lock);
            st = BeginLocked(id, peer, reqType, repType, /*blocking=*/false, slot, b);
            if (st == RequestStatus::OK) {
                slot->completion = completion;
                slot->readSer = b.repSer;
                const dmq::TimePoint now = dmq::Clock::now();
                // No deadline for "forever" (now + max would overflow); a
                // timeout of zero or less times out at the next ProcessTimeouts()
                if (timeout <= dmq::Duration::zero())
                    slot->deadline = now;
                else
                    slot->deadline = (timeout >= (dmq::TimePoint::max)() - now) ? (dmq::TimePoint::max)() : now + timeout;
            }
        }
        // A failure is reported through the callback, as any other outcome
        if (st != RequestStatus::OK) {
            completion->Complete(st, nullptr, nullptr);
            return 0;
        }

        st = SendRequest(id, b, write, req);
        if (st == RequestStatus::OK)
            return b.requestId;

        // Not sent: complete it now, unless a cancel already did
        std::shared_ptr<AsyncCompletionBase> unsent;
        {
            dmq::LockGuard<dmq::Mutex> lock(m_lock);
            if (Pending* p = FindPendingLocked(b.requestId)) {
                unsent = std::move(p->completion);
                p->Free();
            }
        }
        if (unsent)
            unsent->Complete(st, nullptr, nullptr);
        return 0;
    }

    /// Async requests past their deadline complete with TIMEOUT. Blocking ones
    /// time out by themselves.
    void ProcessTimeouts()
    {
        std::array<std::shared_ptr<AsyncCompletionBase>, dmq::SERVICE_MAX_PENDING> expired;
        size_t count = 0;
        {
            dmq::LockGuard<dmq::Mutex> lock(m_lock);
            const dmq::TimePoint now = dmq::Clock::now();
            for (auto& p : m_pending) {
                if (p.id != 0 && !p.blocking && p.deadline <= now) {
                    expired[count++] = std::move(p.completion);
                    p.Free();
                }
            }
        }
        for (size_t i = 0; i < count; ++i)
            expired[i]->Complete(RequestStatus::TIMEOUT, nullptr, nullptr);
    }

    /// Complete a request with CANCELLED. False: no such request in flight.
    bool Cancel(RequestId requestId)
    {
        std::shared_ptr<AsyncCompletionBase> completion;
        {
            dmq::LockGuard<dmq::Mutex> lock(m_lock);
            Pending* p = FindPendingLocked(requestId);
            if (p == nullptr)
                return false;
            if (!CancelLocked(*p, completion))
                return true;            // a blocking one: its caller returns CANCELLED
        }
        if (completion)
            completion->Complete(RequestStatus::CANCELLED, nullptr, nullptr);
        return true;
    }

    void CancelAll()
    {
        std::array<std::shared_ptr<AsyncCompletionBase>, dmq::SERVICE_MAX_PENDING> cancelled;
        size_t count = 0;
        {
            dmq::LockGuard<dmq::Mutex> lock(m_lock);
            for (auto& p : m_pending) {
                if (p.id == 0)
                    continue;
                std::shared_ptr<AsyncCompletionBase> completion;
                CancelLocked(p, completion);
                if (completion)
                    cancelled[count++] = std::move(completion);
            }
        }
        for (size_t i = 0; i < count; ++i)
            cancelled[i]->Complete(RequestStatus::CANCELLED, nullptr, nullptr);
    }

    /// Start receiving on in: every service registered so far, and later ones
    void Attach(Participant& in)
    {
        bool alive = false;
        {
            dmq::LockGuard<dmq::Mutex> lock(m_lock);
            // Attached already: Detach() first
            DMQ_ASSERT_TRUE(m_in == nullptr);
            m_in = &in;
            // Attached again before the handler that detached it returned: the
            // end of its message no longer clears the receive thread
            m_clearRecvThread = false;
            for (auto& s : m_services)
                if (s.used)
                    AttachInvokerLocked(s.id, s.invoker);
            alive = m_alive;
        }
        // Sends again (not after Shutdown(), which doesn't run concurrently with
        // Attach(): it is the link's destruction). m_sendLock is never taken
        // under m_lock (see ApplySendGens()).
        dmq::LockGuard<dmq::Mutex> sendLock(m_sendLock);
        m_sendAlive = alive;
    }

    /// Stop receiving (the link stops): cancel every request, wait for a
    /// message being handled. Services, handlers and routes stay registered.
    void Detach()
    {
        bool onReceiveThread = false;
        {
            dmq::LockGuard<dmq::Mutex> lock(m_lock);
            DetachInvokersLocked();
            onReceiveThread = OnReceiveThreadLocked();
            // The next Attach() may receive on another thread. From a handler
            // on the receive thread, the end of its OnMessage() clears it: a
            // second Detach() or Shutdown() there must still know it is the
            // message it would otherwise wait for.
            if (onReceiveThread && m_inMessage != 0) {
                m_clearRecvThread = true;
            } else {
                m_recvThread = nullptr;
                m_recvKey = 0;
            }
        }
        {
            // No send in progress once this is set, and none starts until
            // Attach(): the routes' transports may close after this returns
            dmq::LockGuard<dmq::Mutex> sendLock(m_sendLock);
            m_sendAlive = false;
        }
        CancelAll();
        WaitIdle(onReceiveThread, /*blockedToo=*/true);
    }

    /// Forget every route (the peers' transports are going away) and complete
    /// any pending requests on those routes with NO_ROUTE.
    void ClearRoutes()
    {
        (void)RemoveRoutes(nullptr, 0, /*clearAll=*/true);
    }

    /// Remove any route targeting `out`, wait for any in-flight Send() on it
    /// to finish so `out` can be safely closed or reused, and complete any
    /// pending requests waiting on that route with NO_ROUTE.
    bool RemoveRoute(dmq::transport::ITransport& out)
    {
        return RemoveRoutes(&out, 0, /*clearAll=*/false);
    }

    /// Remove any route for `nodeId` (non-zero node IDs; for node 0 use RemoveRoute(ITransport&)),
    /// completing any pending requests waiting on that route with NO_ROUTE.
    bool RemoveRoute(uint8_t nodeId)
    {
        return RemoveRoutes(nullptr, nodeId, /*clearAll=*/false);
    }

    /// The link is being destroyed: stop receiving and sending, cancel every
    /// request, and wait for blocked callers to leave
    void Shutdown()
    {
        bool onReceiveThread = false;
        {
            dmq::LockGuard<dmq::Mutex> lock(m_lock);
            DetachInvokersLocked();
            for (auto& s : m_services)
                s.handler.reset();
            m_alive = false;            // no new message handled, nothing more reported
            onReceiveThread = OnReceiveThreadLocked();
        }
        {
            // No send in progress once this is set, and none starts after
            dmq::LockGuard<dmq::Mutex> sendLock(m_sendLock);
            m_sendAlive = false;
        }
        CancelAll();
        WaitIdle(onReceiveThread, /*blockedToo=*/true);
    }

    size_t GetPendingCount()
    {
        dmq::LockGuard<dmq::Mutex> lock(m_lock);
        size_t n = 0;
        for (auto& p : m_pending)
            if (p.id != 0) n++;
        return n;
    }

    uint32_t GetDroppedCount()
    {
        dmq::LockGuard<dmq::Mutex> lock(m_lock);
        return m_dropped;
    }

    /// From ServiceInvoker, on the receive thread: a request or a reply
    void OnMessage(dmq::DelegateRemoteId id, dmq::ByteReader& is)
    {
        {
            dmq::LockGuard<dmq::Mutex> lock(m_lock);
            if (!m_alive)
                return;                 // the link is shutting down
            m_inMessage++;              // Shutdown() waits for it
            // The thread that receives: a blocking Request() on it would deadlock
            if (dmq::IThread* current = dmq::ThisThread::GetCurrent())
                m_recvThread = current;
            // Also a thread the library didn't create (an application task
            // driving Poll()/ProcessIncoming()), which has no IThread
            m_recvKey = dmq::ThisThread::CurrentKey();
        }
        // Leaves m_inMessage on every way out, a handler's throw included:
        // Detach() and Shutdown() wait for it
        struct Leave {
            ServiceLinkState& s;
            ~Leave() {
                dmq::LockGuard<dmq::Mutex> lock(s.m_lock);
                if (--s.m_inMessage == 0 && s.m_clearRecvThread) {
                    s.m_clearRecvThread = false;
                    s.m_recvThread = nullptr;
                    s.m_recvKey = 0;
                }
            }
        };
        const Leave leave{ *this };
        HandleMessage(id, is);
    }

    void HandleMessage(dmq::DelegateRemoteId id, dmq::ByteReader& is)
    {
        // The envelope is the last SERVICE_ENVELOPE_SIZE bytes; the payload,
        // for the service's serializer, is everything before it
        const char* data = is.data() + is.tellg();
        const size_t size = is.remaining();
        ServiceEnvelope env;
        if (size < SERVICE_ENVELOPE_SIZE) {
            Drop(id, 0, RequestStatus::BAD_MESSAGE);
            return;
        }
        dmq::ByteReader trailer(data + size - SERVICE_ENVELOPE_SIZE, SERVICE_ENVELOPE_SIZE);
        if (!ReadEnvelope(trailer, env)) {
            Drop(id, env.requestId, RequestStatus::BAD_MESSAGE);
            return;
        }
        dmq::ByteReader payload(data, size - SERVICE_ENVELOPE_SIZE);
        if (env.kind == ServiceKind::REQUEST)
            OnRequest(id, env, payload);
        else
            OnReply(id, env, payload);
    }

    /// Send a reply to the requester of env, with status, and the value when OK
    void SendReply(dmq::DelegateRemoteId id, const ServiceEnvelope& requestEnv, RequestStatus status,
                   WriteFn write, void* serializer, const void* value)
    {
        dmq::transport::ITransport* route = nullptr;
        size_t routeIdx = 0;
        uint32_t routeGen = 0;
        {
            dmq::LockGuard<dmq::Mutex> lock(m_lock);
            // Detached or shutting down (a handler thread finishing late):
            // nothing to send, nothing to report
            if (m_in == nullptr || !m_alive)
                return;
            if (Route* r = FindRouteLocked(requestEnv.node, /*forRequest=*/false)) {
                route = r->transport;
                routeIdx = static_cast<size_t>(r - m_routes.data());
                routeGen = r->gen;
            }
        }
        if (route == nullptr) {
            Drop(id, requestEnv.requestId, RequestStatus::NO_ROUTE);
            return;
        }
        ServiceEnvelope env;
        env.requestId = requestEnv.requestId;
        env.node = requestEnv.node;
        env.kind = ServiceKind::REPLY;
        env.status = status;
        const RequestStatus st = Send(route, routeIdx, routeGen, id, env, write, serializer, value);
        // CANCELLED: the link is shutting down, nothing to report
        if (st != RequestStatus::OK && st != RequestStatus::CANCELLED)
            Drop(id, requestEnv.requestId, st);
    }

private:
    struct Route
    {
        bool used = false;
        uint8_t node = 0;                       // 0: any node
        dmq::transport::ITransport* transport = nullptr;
        uint32_t gen = 0;                       // bumped when this slot is cleared or replaced
    };

    struct Service
    {
        bool used = false;
        dmq::DelegateRemoteId id = 0;
        dmq::TypeId reqType = nullptr;
        dmq::TypeId repType = nullptr;
        void* reqSer = nullptr;                 // ISerializer<void(Req)>*
        void* repSer = nullptr;                 // ISerializer<void(Rep)>*
        std::shared_ptr<ServiceHandlerBase> handler;    // nullptr: no Serve()
        std::shared_ptr<ServiceInvoker> invoker;
    };

    struct Pending
    {
        RequestId id = 0;                       // 0: free
        dmq::DelegateRemoteId service = 0;
        dmq::transport::ITransport* route = nullptr; // route transport this request was sent on
        bool blocking = false;
        // Blocking: the caller waits on sem; the reply is read into out
        bool done = false;
        RequestStatus status = RequestStatus::OK;
        ReadFn read = nullptr;
        void* readSer = nullptr;
        void* out = nullptr;
        std::optional<dmq::Semaphore> sem;     // a blocking request's; created on first use
        // Async: completed once, by the reply, the sweep, or a cancel
        std::shared_ptr<AsyncCompletionBase> completion;
        dmq::TimePoint deadline{};

        void Free()
        {
            id = 0;
            service = 0;
            route = nullptr;
            blocking = false;
            done = false;
            status = RequestStatus::OK;
            read = nullptr;
            readSer = nullptr;
            out = nullptr;
            completion.reset();
        }
    };

    /// What BeginLocked() found, for the send outside the lock
    struct Begun
    {
        RequestId requestId = 0;
        dmq::transport::ITransport* route = nullptr;
        size_t routeIdx = 0;
        uint32_t routeGen = 0;
        void* reqSer = nullptr;
        void* repSer = nullptr;
    };

    bool RemoveRoutes(dmq::transport::ITransport* byTransport, uint8_t byNode, bool clearAll,
                      const RouteSpec* keep = nullptr, size_t keepCount = 0)
    {
        std::array<std::shared_ptr<AsyncCompletionBase>, dmq::SERVICE_MAX_PENDING> cancelled;
        size_t cancelCount = 0;
        bool removed = false;
        RouteGens gens;
        {
            dmq::LockGuard<dmq::Mutex> lock(m_lock);
            std::array<dmq::transport::ITransport*, dmq::SERVICE_MAX_ROUTES> removedTransports{};
            size_t removedCount = 0;
            for (size_t i = 0; i < m_routes.size(); ++i) {
                auto& r = m_routes[i];
                if (!r.used) continue;
                const bool match = clearAll ||
                    (byTransport != nullptr ? (r.transport == byTransport) : (r.node == byNode));
                if (match) {
                    removedTransports[removedCount++] = r.transport;
                    r.used = false;
                    r.node = 0;
                    r.transport = nullptr;
                    ++r.gen;
                    removed = true;
                }
            }
            if (removed) {
                // The remaining peers' routes again: one that had none (a 3rd
                // node-0 peer, or a full table) takes the freed slot, and node
                // 0 stays ambiguous while two or more node-0 peers remain.
                for (size_t k = 0; k < keepCount; ++k) {
                    bool genChanged = false;
                    if (keep[k].transport != nullptr)
                        // Still no slot: that peer stays without a route, as before; its requests fail with NO_ROUTE (reported)
                        (void)AddRouteLocked(keep[k].node, *keep[k].transport, /*faultWhenFull=*/false, genChanged);
                }
                // Invalidates only the changed slot(s), applied below with
                // m_lock released
                SnapshotGensLocked(gens);
                for (auto& p : m_pending) {
                    if (p.id == 0) continue;
                    bool matchPending = clearAll;
                    if (!matchPending) {
                        for (size_t i = 0; i < removedCount; ++i) {
                            if (p.route == removedTransports[i]) {
                                matchPending = true;
                                break;
                            }
                        }
                    }
                    if (matchPending) {
                        std::shared_ptr<AsyncCompletionBase> completion;
                        CancelLocked(p, completion, RequestStatus::NO_ROUTE);
                        if (completion)
                            cancelled[cancelCount++] = std::move(completion);
                    }
                }
            }
        }
        // Waits for any active Send() on a removed route to finish, so the
        // caller may close its transport once this returns
        if (removed)
            ApplySendGens(gens);
        for (size_t i = 0; i < cancelCount; ++i)
            cancelled[i]->Complete(RequestStatus::NO_ROUTE, nullptr, nullptr);
        return removed;
    }

    Service* FindServiceLocked(dmq::DelegateRemoteId id)
    {
        for (auto& s : m_services)
            if (s.used && s.id == id) return &s;
        return nullptr;
    }

    Pending* FindPendingLocked(RequestId requestId)
    {
        if (requestId == 0)
            return nullptr;
        for (auto& p : m_pending)
            if (p.id == requestId) return &p;
        return nullptr;
    }

    /// The route to node: its own (node != 0); else the one route without an
    /// ID, if there's exactly one; else, for node 0, the only route there is.
    /// Ambiguous (several candidates): none, so nothing is ever misrouted.
    Route* FindRouteLocked(uint8_t node, bool forRequest)
    {
        Route* noId = nullptr;
        size_t noIdCount = 0;
        Route* only = nullptr;
        size_t used = 0;
        for (auto& r : m_routes) {
            if (!r.used) continue;
            used++;
            only = &r;
            if (node != 0 && r.node == node) return &r;
            if (r.node == 0) { noId = &r; noIdCount++; }
        }
        if (noIdCount == 1) return noId;
        // A request to "the peer" goes to the only route; a reply to an
        // unidentified requester never goes to a known node's route
        if (forRequest && node == 0 && used == 1) return only;
        return nullptr;
    }

    void AttachInvokerLocked(dmq::DelegateRemoteId id, const std::shared_ptr<ServiceInvoker>& invoker)
    {
        // The remote ID is already a topic or another service on this Participant
        const bool attached = m_in->AttachInvoker(id, invoker, invoker.get(), dmq::TypeKeyOf<ServiceInvoker>());
        DMQ_ASSERT_TRUE(attached);
    }

    void DetachInvokersLocked()
    {
        if (m_in == nullptr)
            return;
        for (auto& s : m_services)
            if (s.used)
                m_in->DetachInvoker(s.id);
        m_in = nullptr;
    }

    /// Wait for a message being handled on the receive thread (it reads with
    /// the serializers, which may go right after) and, with blockedToo, for
    /// blocked callers to leave. On the receive thread itself, that message is
    /// the caller: ProcessIncoming() is never concurrent, so no other is.
    /// Bounded: faults after dmq::HANG_TIMEOUT with no caller leaving and the
    /// message not finished (HangWait::IDLE_WAIT, see HangGuard.h).
    void WaitIdle(bool onReceiveThread, bool blockedToo)
    {
        dmq::detail::HangDeadline deadline;
        for (;;) {
            uint32_t progress;
            {
                dmq::LockGuard<dmq::Mutex> lock(m_lock);
                if ((!blockedToo || m_blocked == 0) && (onReceiveThread || m_inMessage == 0))
                    break;
                progress = static_cast<uint32_t>(m_blocked + m_inMessage);
            }
            // Outside m_lock: the error and log handlers may send through this link
            if (deadline.Expired(progress))
                DMQ_HUNG_WAIT("ServiceLink", dmq::HangWait::IDLE_WAIT);
            dmq::ThisThread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    /// Checks a request can be sent, then takes a slot and a request ID
    RequestStatus BeginLocked(dmq::DelegateRemoteId id, uint8_t peer, dmq::TypeId reqType, dmq::TypeId repType,
                              bool blocking, Pending*& slot, Begun& b)
    {
        Service* s = FindServiceLocked(id);
        if (s == nullptr)
            return RequestStatus::UNKNOWN_SERVICE;
        // Not attached (the link isn't started): no reply could arrive
        if (m_in == nullptr)
            return RequestStatus::NO_ROUTE;
        // Request() with other types than AddService() registered for this ID
        DMQ_ASSERT_TRUE(s->reqType == reqType && s->repType == repType);
        if (blocking) {
            if (OnReceiveThreadLocked())
                return RequestStatus::WOULD_DEADLOCK;
        }
        Route* r = FindRouteLocked(peer, /*forRequest=*/true);
        if (r == nullptr)
            return RequestStatus::NO_ROUTE;
        b.route = r->transport;
        b.routeIdx = static_cast<size_t>(r - m_routes.data());
        b.routeGen = r->gen;
        for (auto& p : m_pending) {
            if (p.id == 0) { slot = &p; break; }
        }
        if (slot == nullptr)
            return RequestStatus::TABLE_FULL;

        // A signal left from an earlier request (its reply landed as it timed out)
        if (blocking) {
            // Created by the first blocking request to use this slot: a link
            // that's never called creates no kernel objects
            if (!slot->sem)
                slot->sem.emplace();
            while (slot->sem->Wait(dmq::Duration::zero())) {}
        }

        if (++m_nextId == 0)
            ++m_nextId;                         // 0 means none
        b.requestId = m_nextId;
        b.reqSer = s->reqSer;
        b.repSer = s->repSer;
        slot->id = b.requestId;
        slot->service = id;
        slot->route = b.route;
        return RequestStatus::OK;
    }

    RequestStatus SendRequest(dmq::DelegateRemoteId id, const Begun& b, WriteFn write, const void* req)
    {
        ServiceEnvelope env;
        env.requestId = b.requestId;
        env.node = dmq::transport::DmqHeader::GetLocalNodeId();
        env.kind = ServiceKind::REQUEST;
        env.status = RequestStatus::OK;
        return Send(b.route, b.routeIdx, b.routeGen, id, env, write, b.reqSer, req);
    }

    /// The value (when write is set), then the envelope after it, then the
    /// transport. The envelope is a trailer because serializers start their
    /// Write() with os.reset(). Under m_sendLock: one ByteWriter for the link,
    /// and no send after Shutdown() or after a route removal invalidated that slot's routeGen.
    RequestStatus Send(dmq::transport::ITransport* route, size_t routeIdx, uint32_t routeGen,
                       dmq::DelegateRemoteId id, const ServiceEnvelope& env,
                       WriteFn write, void* serializer, const void* value)
    {
        dmq::LockGuard<dmq::Mutex> sendLock(m_sendLock);
        // Marks this thread as the sender while m_sendLock is held, so a send
        // failure callback that removes a route (IsSendingOnThisThread())
        // doesn't take m_sendLock again. Declared after sendLock: cleared first.
        struct SendingMark {
            ServiceLinkState& s;
            explicit SendingMark(ServiceLinkState& st) : s(st) {
                s.m_sendOwner.store(dmq::ThisThread::CurrentKey());
                s.m_sending.store(true);
            }
            ~SendingMark() { s.m_sending.store(false); }
        } mark(*this);
        if (!m_sendAlive)
            return RequestStatus::CANCELLED;
        if (routeIdx >= m_sendRouteGen.size() || routeGen != m_sendRouteGen[routeIdx])
            return RequestStatus::NO_ROUTE;
        m_writer.reset();
        if (write != nullptr)
            write(serializer, m_writer, value);
        if (!m_writer.fail()) {
            m_writer.seekp(m_writer.size());    // after all of it, wherever the serializer left off
            WriteEnvelope(m_writer, env);
        }
        if (m_writer.fail()) {
            m_writer.reset();
            return RequestStatus::BAD_MESSAGE;
        }
        m_dispatcher.SetTransport(route);
#if !defined(__cpp_exceptions) || defined(DMQ_ASSERTS)
        return (m_dispatcher.Dispatch(m_writer, id) == 0) ? RequestStatus::OK : RequestStatus::SEND_FAILED;
#else
        // A transport that throws is a failed send, as in DelegateRemote
        try {
            return (m_dispatcher.Dispatch(m_writer, id) == 0) ? RequestStatus::OK : RequestStatus::SEND_FAILED;
        }
        catch (std::exception&) {
            return RequestStatus::SEND_FAILED;
        }
#endif
    }

    /// Cancel p with `status`. A blocking request is woken (its caller frees the slot); an
    /// async one is freed here, and its completion handed back to be called
    /// outside the lock. Returns false for a blocking one.
    bool CancelLocked(Pending& p, std::shared_ptr<AsyncCompletionBase>& completion,
                      RequestStatus status = RequestStatus::CANCELLED)
    {
        if (p.blocking) {
            if (!p.done) {
                p.done = true;
                p.status = status;
                p.sem->Signal();
            }
            return false;
        }
        completion = std::move(p.completion);
        p.Free();
        return true;
    }

    void OnRequest(dmq::DelegateRemoteId id, const ServiceEnvelope& env, dmq::ByteReader& is)
    {
        std::shared_ptr<ServiceHandlerBase> handler;
        {
            dmq::LockGuard<dmq::Mutex> lock(m_lock);
            if (Service* s = FindServiceLocked(id))
                handler = s->handler;
        }
        if (!handler) {
            SendReply(id, env, RequestStatus::NO_SERVER, nullptr, nullptr, nullptr);
            return;
        }
        handler->OnRequest(shared_from_this(), id, env, is);
    }

    void OnReply(dmq::DelegateRemoteId id, const ServiceEnvelope& env, dmq::ByteReader& is)
    {
        // Another node's reply (several requesters on one channel): not ours,
        // and not an error
        if (env.node != dmq::transport::DmqHeader::GetLocalNodeId())
            return;

        std::shared_ptr<AsyncCompletionBase> completion;
        void* repSer = nullptr;
        bool alive = true;
        {
            dmq::LockGuard<dmq::Mutex> lock(m_lock);
            // A reply handled while Shutdown() runs (it waits for this
            // message): nothing more is reported (as Drop())
            alive = m_alive;
            Pending* p = FindPendingLocked(env.requestId);
            if (p == nullptr || p->service != id) {
                // Its request timed out or was cancelled: dropped, counted, reported
                m_dropped++;
            } else if (p->blocking) {
                if (!p->done) {
                    if (env.status == RequestStatus::OK)
                        p->status = p->read(p->readSer, is, p->out) ? RequestStatus::OK : RequestStatus::BAD_MESSAGE;
                    else
                        p->status = env.status;
                    p->done = true;
                    p->sem->Signal();
                    return;
                }
                // A second reply, or one after a cancel: its caller has its
                // result already. Dropped, counted and reported below.
                m_dropped++;
            } else {
                completion = std::move(p->completion);
                repSer = p->readSer;
                p->Free();
            }
        }
        if (completion)
            completion->Complete(env.status, env.status == RequestStatus::OK ? &is : nullptr, repSer);
        else if (alive) {
            dmq::ReportError(dmq::ErrorSource::SERVICE, static_cast<int>(RequestStatus::TIMEOUT), static_cast<int>(env.requestId), id, 0, m_name.Get());
            OnDropped(id, env.requestId, RequestStatus::TIMEOUT);
        }
    }

    /// A message dropped on the receive side: counted and reported, never silently
    void Drop(dmq::DelegateRemoteId id, RequestId requestId, RequestStatus reason)
    {
        {
            dmq::LockGuard<dmq::Mutex> lock(m_lock);
            if (!m_alive)
                return;                 // after Shutdown(): the link's owner may be gone
            m_dropped++;
        }
        dmq::ReportError(dmq::ErrorSource::SERVICE, static_cast<int>(reason), static_cast<int>(requestId), id, 0, m_name.Get());
        OnDropped(id, requestId, reason);
    }

    Participant* m_in = nullptr;                // Attach(); nullptr: not receiving
    dmq::Mutex m_lock;                          // tables, counters
    dmq::Mutex m_sendLock;                      // m_writer, m_dispatcher, m_sendAlive
    dmq::ByteWriter m_writer;
    dmq::Dispatcher m_dispatcher;
    bool m_alive = true;                        // under m_lock: messages handled, drops reported
    bool m_sendAlive = true;                    // under m_sendLock: sends allowed
    dmq::ErrorName m_name;                      // SetName(): ErrorEvent::name of drop reports
    std::array<uint32_t, dmq::SERVICE_MAX_ROUTES> m_sendRouteGen{}; // under m_sendLock: mirrored from m_routes[i].gen
    uint32_t m_sendVersion = 0;                 // under m_sendLock: RouteGens::version of m_sendRouteGen
    uint32_t m_routesVersion = 0;               // under m_lock: last RouteGens::version handed out
    std::atomic<bool> m_sending{ false };       // Send() in progress (set under m_sendLock)
    std::atomic<uintptr_t> m_sendOwner{ 0 };    // its thread (ThisThread::CurrentKey())
    size_t m_inMessage = 0;                     // OnMessage() calls in progress
    std::array<Route, dmq::SERVICE_MAX_ROUTES> m_routes{};
    std::array<Service, dmq::SERVICE_MAX_SERVICES> m_services{};
    std::array<Pending, dmq::SERVICE_MAX_PENDING> m_pending{};
    RequestId m_nextId = 0;
    size_t m_blocked = 0;                       // callers inside Call()
    dmq::IThread* m_recvThread = nullptr;
    bool m_clearRecvThread = false;             // Detach() from a handler: OnMessage() clears m_recvThread
    uintptr_t m_recvKey = 0;                    // under m_lock: ThisThread::CurrentKey() of the last OnMessage()
    uint32_t m_dropped = 0;
};

inline bool ServiceInvoker::Invoke(dmq::ByteReader& is)
{
    if (auto state = m_state.lock())
        state->OnMessage(m_id, is);
    return true;
}

/// A server's handler for Req -> Rep, on the receive thread or its own
template <class Req, class Rep>
class ServiceHandler : public ServiceHandlerBase,
                       public std::enable_shared_from_this<ServiceHandler<Req, Rep>>
{
public:
    using Handler = dmq::UnicastDelegate<RequestResult<Rep>(const Req&)>;

    ServiceHandler(Handler handler, dmq::IThread* thread)
        : m_handler(std::move(handler)), m_thread(thread) {}

    void OnRequest(const std::shared_ptr<ServiceLinkState>& state, dmq::DelegateRemoteId id,
                   const ServiceEnvelope& env, dmq::ByteReader& is) override
    {
        Req req{};
        if (!ReadInto<Req>(reqSer, is, req)) {
            state->SendReply(id, env, RequestStatus::BAD_MESSAGE, nullptr, nullptr, nullptr);
            return;
        }
        if (m_thread == nullptr) {
            Run(*state, id, env, req);
            return;
        }
        // Static function: the queued call holds the handler and the link by
        // shared_ptr and weak_ptr, never a raw this
        dmq::MakeDelegate(&ServiceHandler::RunOnThread, *m_thread)
            .AsyncInvoke(this->shared_from_this(), std::weak_ptr<ServiceLinkState>(state), id, env, req);
    }

private:
    static void RunOnThread(std::shared_ptr<ServiceHandler> self, std::weak_ptr<ServiceLinkState> weakState,
                            dmq::DelegateRemoteId id, ServiceEnvelope env, Req req)
    {
        if (auto state = weakState.lock())
            self->Run(*state, id, env, req);
    }

    void Run(ServiceLinkState& state, dmq::DelegateRemoteId id, const ServiceEnvelope& env, const Req& req)
    {
        RequestResult<Rep> result = m_handler ? m_handler(req) : RequestResult<Rep>(RequestStatus::HANDLER_FAILED);
        if (result.status == RequestStatus::OK && !result.value)
            result.status = RequestStatus::HANDLER_FAILED;
        if (result.status == RequestStatus::OK)
            state.SendReply(id, env, RequestStatus::OK, &WriteValue<Rep>, repSer, &*result.value);
        else
            state.SendReply(id, env, result.status, nullptr, nullptr, nullptr);
    }

    Handler m_handler;
    dmq::IThread* m_thread;
};

/// An async request's completion: reads the reply and calls the callback
template <class Rep>
class AsyncCompletion : public AsyncCompletionBase
{
public:
    using Callback = dmq::UnicastDelegate<void(RequestResult<Rep>)>;

    explicit AsyncCompletion(Callback callback) : m_callback(std::move(callback)) {}

    void Complete(RequestStatus status, dmq::ByteReader* is, void* repSer) override
    {
        RequestResult<Rep> result(status);
        if (status == RequestStatus::OK && (is == nullptr || !ReadValue<Rep>(repSer, *is, &result.value)))
            result.status = RequestStatus::BAD_MESSAGE;
        if (m_callback)
            m_callback(result);         // an async delegate puts it on its thread
    }

private:
    Callback m_callback;
};

} // namespace detail

/// @brief Request/reply on one DataBus link: the requests this node sends to
/// its peers, and the services it serves to them. See the file comment.
class ServiceLink
{
public:
    /// @param in the link's Participant: it receives requests and replies. Its
    ///        ProcessIncoming() must be called, as for any received topic.
    /// @note The Participant, and every route's transport (AddRoute()), must
    /// outlive the link: destroy the link (or Detach() it) first.
    explicit ServiceLink(Participant& in) : ServiceLink() { Attach(in); }

    /// @brief A point-to-point link: out sends to the one peer (a route for any node).
    ServiceLink(Participant& in, dmq::transport::ITransport& out) : ServiceLink(in) { AddRoute(0, out); }

    /// @brief A link to attach later (Attach()), when its Participant exists:
    /// services, handlers and routes can be registered before. NetworkNode
    /// works this way, so its Services() can be set up before Start().
    ServiceLink() : m_state(dmq::xmake_shared<detail::ServiceLinkState>()) {}

    /// @brief Start receiving requests and replies on in (the link's started).
    void Attach(Participant& in) { m_state->Attach(in); }

    /// @brief Stop receiving (the link's stopping): every request in flight
    /// completes with CANCELLED. Services, handlers and routes stay
    /// registered, for the next Attach(). Requests meanwhile fail with NO_ROUTE.
    void Detach() { m_state->Detach(); }

    /// @brief Forget every route, e.g. when the peers' transports close.
    /// Pending requests on those routes complete immediately with NO_ROUTE.
    void ClearRoutes() { m_state->ClearRoutes(); }

    /// @brief Remove any route using transport `out`, waiting for any in-flight
    ///        send on it to finish so `out` may be closed safely, and completing
    ///        any pending requests waiting on that route with NO_ROUTE.
    /// @return true if a matching route was removed.
    bool RemoveRoute(dmq::transport::ITransport& out) { return m_state->RemoveRoute(out); }

    /// @brief Remove any route registered for `nodeId`, completing any pending
    ///        requests waiting on that route with NO_ROUTE.
    /// @return true if a matching route was removed.
    bool RemoveRoute(uint8_t nodeId) { return m_state->RemoveRoute(nodeId); }

    /// @brief RemoveRoute(out), then add the given remaining routes again in
    ///        the same step. A route that was skipped (a third node-0 peer,
    ///        or a full table) takes a freed slot, and node 0 stays ambiguous
    ///        while two or more node-0 routes remain. For a link whose peer
    ///        set shrinks (NetworkNode::RemovePeer()).
    using RouteSpec = detail::ServiceLinkState::RouteSpec;
    bool RemoveRouteKeeping(dmq::transport::ITransport& out, const RouteSpec* keep, size_t keepCount)
    {
        return m_state->RemoveRouteKeeping(out, keep, keepCount);
    }

    /// @brief True while the calling thread is inside this link's send (a
    ///        transport's failure callback, e.g. OnDeliveryFailed, runs there).
    bool IsSendingOnThisThread() const { return m_state->IsSendingOnThisThread(); }

    /// @brief Wait for a send in progress on another thread to finish.
    void WaitSendIdle() { m_state->WaitSendIdle(); }

    /// @brief Name sent as ErrorEvent::name with this link's drop reports
    ///        (LinkNode sets its peer name). Call before use.
    void SetName(const char* name) { m_state->SetName(name); }

    /// @brief Cancels every request (blocked callers return CANCELLED) and
    /// stops serving. Waits for blocked callers to leave.
    ~ServiceLink() { m_state->Shutdown(); }

    ServiceLink(const ServiceLink&) = delete;
    ServiceLink& operator=(const ServiceLink&) = delete;

    /// @brief Send requests to, and replies to, node nodeId through out.
    /// Adding a node's route again replaces it. nodeId 0: a peer without a node
    /// ID, used for any node that has no route of its own, but only while it's
    /// the only one; with several, each needs its node ID (an ambiguous route
    /// fails with NO_ROUTE rather than reach the wrong peer). Up to
    /// dmq::SERVICE_MAX_ROUTES.
    void AddRoute(uint8_t nodeId, dmq::transport::ITransport& out) { (void)m_state->AddRoute(nodeId, out, /*faultWhenFull=*/true); }

    /// @brief As AddRoute(), but returns false instead of faulting when the
    /// table is full (requests to that node then fail with NO_ROUTE). For a
    /// link that adds a route per peer whether or not services are used.
    bool TryAddRoute(uint8_t nodeId, dmq::transport::ITransport& out) { return m_state->AddRoute(nodeId, out, /*faultWhenFull=*/false); }

    /// @brief Register a service, on both client and server, before use: its
    /// remote ID (unique on this link's Participant, not also a topic) and the
    /// serializers of its request and reply. They must outlive the link.
    template <class Req, class Rep>
    void AddService(dmq::DelegateRemoteId id, dmq::ISerializer<void(Req)>& reqSer, dmq::ISerializer<void(Rep)>& repSer)
    {
        m_state->AddService(id, dmq::TypeIdOf<Req>(), dmq::TypeIdOf<Rep>(), &reqSer, &repSer);
    }

    /// @brief Serve a registered service: each request's handler result goes
    /// back to the requester. Replaces an earlier handler.
    /// @param id the service's remote ID, as given to AddService()
    /// @param handler returns the reply (OK) or a status, e.g. REJECTED
    /// @param handlerThread where the handler runs; nullptr: on the receive thread
    /// @note With a handler thread whose queue drops when full
    /// (FullPolicy::DROP or TIMEOUT), a request that doesn't fit is dropped
    /// there (its dropped handler reports it), and the requester gets TIMEOUT.
    /// Size its queue for the requests in flight, or keep FullPolicy::FAULT.
    template <class Req, class Rep>
    void Serve(dmq::DelegateRemoteId id, dmq::UnicastDelegate<RequestResult<Rep>(const Req&)> handler,
               dmq::IThread* handlerThread = nullptr)
    {
        m_state->Serve(id, dmq::TypeIdOf<Req>(), dmq::TypeIdOf<Rep>(),
                       dmq::xmake_shared<detail::ServiceHandler<Req, Rep>>(std::move(handler), handlerThread));
    }

    /// @brief Send a request to the link's one peer and wait for the reply,
    /// up to timeout. Not on the thread that receives this link's messages
    /// (WOULD_DEADLOCK).
    template <class Req, class Rep>
    RequestResult<Rep> Request(dmq::DelegateRemoteId id, const Req& req, dmq::Duration timeout)
    {
        return Request<Req, Rep>(0, id, req, timeout);
    }

    /// @brief As Request(), to peer node peerNodeId (its route, AddRoute()).
    template <class Req, class Rep>
    RequestResult<Rep> Request(uint8_t peerNodeId, dmq::DelegateRemoteId id, const Req& req, dmq::Duration timeout)
    {
        RequestResult<Rep> result;
        result.status = m_state->Call(id, peerNodeId, dmq::TypeIdOf<Req>(), dmq::TypeIdOf<Rep>(),
                                      &detail::WriteValue<Req>, &req, &detail::ReadValue<Rep>, &result.value, timeout);
        if (result.status != RequestStatus::OK)
            result.value.reset();
        return result;
    }

    /// @brief Send a request to the link's one peer without waiting: callback
    /// gets the result once (the reply, TIMEOUT, CANCELLED, ...). Pass an
    /// async delegate (MakeDelegate(obj, &F, thread)) to get it on a thread of
    /// yours. Timeouts need ProcessTimeouts() called periodically.
    /// @return the request's ID, for Cancel(); 0 if it failed at once (the
    /// callback has the status)
    template <class Req, class Rep>
    RequestId RequestAsync(dmq::DelegateRemoteId id, const Req& req, dmq::Duration timeout,
                           dmq::UnicastDelegate<void(RequestResult<Rep>)> callback)
    {
        return RequestAsync<Req, Rep>(0, id, req, timeout, std::move(callback));
    }

    /// @brief As RequestAsync(), to peer node peerNodeId (its route, AddRoute()).
    template <class Req, class Rep>
    RequestId RequestAsync(uint8_t peerNodeId, dmq::DelegateRemoteId id, const Req& req, dmq::Duration timeout,
                           dmq::UnicastDelegate<void(RequestResult<Rep>)> callback)
    {
        auto completion = dmq::xmake_shared<detail::AsyncCompletion<Rep>>(std::move(callback));
        return m_state->CallAsync(id, peerNodeId, dmq::TypeIdOf<Req>(), dmq::TypeIdOf<Rep>(),
                                  &detail::WriteValue<Req>, &req, completion, timeout);
    }

    /// @brief Complete a request now with CANCELLED: a blocked Request()
    /// returns, an async one's callback runs. False: not in flight.
    bool Cancel(RequestId requestId) { return m_state->Cancel(requestId); }

    /// @brief Cancel every request in flight (e.g. on an E-stop).
    void CancelAll() { m_state->CancelAll(); }

    /// @brief Complete async requests past their deadline with TIMEOUT. Call it
    /// periodically, e.g. where ProcessIncoming() is called.
    void ProcessTimeouts() { m_state->ProcessTimeouts(); }

    /// @brief The thread that calls the Participant's ProcessIncoming(), if
    /// known before the first message arrives (it's recorded as they do).
    /// @note The WOULD_DEADLOCK check knows a dmq::os::Thread (NetworkNode's
    /// thread, for one) through dmq::ThisThread::GetCurrent(), from this call
    /// or from the first request or reply it receives. A receive loop on a
    /// thread the library didn't create (a raw std::thread, main(), an RTOS
    /// task driving LinkNode::Poll()) is known only once a request or reply has
    /// arrived on it: before that, a blocking Request() from one of its topic
    /// handlers waits out its timeout. If the receive loop moves to another
    /// such thread, the old one counts until a service message arrives on the
    /// new one.
    void SetReceiveThread(dmq::IThread* thread) { m_state->SetReceiveThread(thread); }

    /// @brief Requests in flight.
    size_t GetPendingCount() { return m_state->GetPendingCount(); }

    /// @brief Received messages dropped: late replies, replies that couldn't be
    /// routed or sent, and requests or replies that couldn't be read.
    uint32_t GetDroppedCount() { return m_state->GetDroppedCount(); }

    /// @brief Fired for each dropped message, on the receive thread (or the
    /// handler thread, for a reply it couldn't send): (service ID, request ID,
    /// reason). Reasons: TIMEOUT (a reply after its request timed out or was
    /// cancelled), NO_ROUTE, SEND_FAILED, BAD_MESSAGE.
    dmq::Signal<void(dmq::DelegateRemoteId, RequestId, RequestStatus)>& OnDropped() { return m_state->OnDropped; }

private:
    std::shared_ptr<detail::ServiceLinkState> m_state;
};

} // namespace dmq::databus

#endif // DMQ_SERVICE_LINK_H
