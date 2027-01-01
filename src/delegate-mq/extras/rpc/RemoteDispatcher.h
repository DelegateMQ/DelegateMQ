#ifndef REMOTE_DISPATCHER_H
#define REMOTE_DISPATCHER_H

/// @file RemoteDispatcher.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2025.
///
/// @brief Point-to-point RPC engine over any dmq::transport::ITransport: the
/// network and receive threads, routing by remote id, and ACK/timeout tracking.

#include "delegate-mq/delegate/DelegateAsync.h"
#include "delegate-mq/delegate/DelegateAsyncWait.h"
#include "delegate-mq/delegate/Semaphore.h"
#include "delegate-mq/delegate/Signal.h"
#include "delegate-mq/delegate/UnicastDelegate.h"
#include "delegate-mq/extras/util/TransportMonitor.h"
#include "delegate-mq/extras/util/RetryMonitor.h"
#include "delegate-mq/extras/util/DuplicateFilter.h"
#include "delegate-mq/extras/util/Timer.h"
#include "delegate-mq/extras/dispatcher/RemoteChannel.h"
#include "delegate-mq/port/transport/common/ITransport.h"
#include <atomic>
#include <utility>

#include "delegate-mq/port/os/OsThread.h"

namespace dmq::rpc {

// TransportMonitor/RetryMonitor/Timer live in dmq::util (shared reliability
// plumbing with extras/databus, not duplicated here) -- pulled in by name
// rather than `using namespace dmq::util;` so this header doesn't leak all of
// dmq::util into anyone who later reopens namespace dmq::rpc themselves.
using dmq::util::TransportMonitor;
using dmq::util::RetryMonitor;
using dmq::util::Timer;

/// @brief Point-to-point RPC engine: transport, threading, routing and
/// synchronization for remote delegates.
///
/// @details RemoteDispatcher encapsulates the "plumbing" of point-to-point remote
/// calls -- transport dispatch, the receive thread, ACK/timeout bookkeeping --
/// entirely behind `dmq::transport::ITransport`. It never constructs or knows
/// the concrete transport type: an owning class constructs its own transport
/// (Win32UdpTransport, ZeroMqTransport, ...), optionally wraps it in
/// ReliableTransport for ACK/retry reliability, and hands the result to
/// Attach(). This works with any transport that implements ITransport, not a
/// fixed list, and keeps this class itself free of per-transport branching.
///
/// **Key Responsibilities:**
/// * **Lifecycle Management:** Controls the startup and shutdown of the
///   receiver thread.
/// * **Thread Synchronization:** Marshals all outgoing network calls to a
///   dedicated network thread to ensure thread safety and prevent blocking
///   the caller's UI or logic threads.
/// * **Message Routing:** Maps incoming data (by ID) to the endpoints
///   registered with `RegisterEndpoint()`.
/// * **Reliability:** Integrates with `TransportMonitor` to handle
///   Acknowledgments (ACKs) and retransmissions/timeouts.
///
/// **Lifecycle:** construct, `Attach()` (creates the network thread), register
/// endpoints, `Start()` (creates the receive thread), ..., `Stop()`. Single use:
/// `Start()` after `Stop()` faults. On an MCU, give the threads their stacks
/// before they are created: `GetThread().SetStackMem()` before `Attach()`,
/// `GetRecvThread().SetStackMem()` before `Start()`.
///
/// **Threads:** two, both owned here. The network thread (`GetThread()`) runs
/// received messages' handlers, `RemoteInvokeWait()`'s sends, ACK timeouts and
/// whatever the application marshals to it. Its queue holds
/// dmq::REMOTE_DISPATCHER_QUEUE_SIZE (DMQ_REMOTE_DISPATCHER_QUEUE_SIZE) calls,
/// and a full queue faults. The receive thread (`GetRecvThread()`) blocks in the
/// receive transport's `Receive()`.
///
/// @note Designed to be held as a member (composition), not inherited from --
/// matching `extras/databus`'s Participant/NetworkNode shape. Status is
/// reported via public Signal members (OnError/OnStatus/OnDeliveryFailed
/// below); transport lifecycle (constructing/closing the concrete transport)
/// is wired through Attach()/SetCloseHandler(). An owning class never needs
/// to subclass RemoteDispatcher just to plug into it.
///
/// @note Call `Stop()` before the transports, channels and objects its
/// handlers use are destroyed: in the owning class's destructor, or declare the
/// RemoteDispatcher member after them, so it is destroyed (and stopped) first.
/// Its destructor calls `Stop()`, which calls the close handler and ends both
/// threads: after `Stop()` returns nothing runs on them.
class RemoteDispatcher
{
public:
    /// @param ackTimeout How long a sent message waits for its ACK before
    /// TIMEOUT (the internal TransportMonitor's timeout). Defaults to
    /// dmq::TRANSPORT_MONITOR_TIMEOUT (DMQ_TRANSPORT_MONITOR_TIMEOUT_SEC).
    /// Creates no thread: see Attach() and Start().
    explicit RemoteDispatcher(dmq::Duration ackTimeout = dmq::TRANSPORT_MONITOR_TIMEOUT);
    ~RemoteDispatcher();

    RemoteDispatcher(const RemoteDispatcher&) = delete;
    RemoteDispatcher& operator=(const RemoteDispatcher&) = delete;

    /// @brief Fires when a channel or endpoint reports an error (serialization,
    /// dispatch, an unknown remote id, a receive failure). Never with SUCCESS.
    /// @details Runs on the thread that hit the error, with no library lock
    /// held: the sending thread for a send error (channels registered with the
    /// RemoteChannel overload of RegisterEndpoint()), the network thread for a
    /// received message, the receive thread for a receive or dispatch failure.
    /// A message for an id with no endpoint is ERR_NO_DISPATCHER.
    dmq::Signal<void(dmq::DelegateRemoteId id, dmq::DelegateError error, dmq::DelegateErrorAux aux)> OnError;

    /// @brief Fires on every send-status update from the internal
    /// TransportMonitor (e.g. TIMEOUT while a RELIABLE message is still
    /// being retried, or SUCCESS on ACK). Not the same as OnDeliveryFailed:
    /// a message can report TIMEOUT several times while still retrying
    /// before either succeeding or finally exhausting its retry budget.
    /// @details SUCCESS fires on the thread that receives the ACK (usually the
    /// receive thread, inside `Receive()`), TIMEOUT on the network thread. A
    /// handler must not block: on the receive thread it holds up every ACK.
    dmq::Signal<void(dmq::DelegateRemoteId id, uint16_t seq, TransportMonitor::Status status)> OnStatus;

    /// @brief Fires when a RELIABLE message exhausts its retry budget
    /// without being ACKed (RetryMonitor::OnDeliveryFailed), on the network
    /// thread. Only fires if the owning class called AttachRetryMonitor().
    dmq::Signal<void(dmq::DelegateRemoteId id, uint16_t seqNum)> OnDeliveryFailed;

    /// @brief Fires when a received message is dropped as a duplicate: a retry
    /// of one already delivered (its ACK was lost), or a restarted sender
    /// reusing a sequence number within the history window (see
    /// SetSeqHistoryExpiry()). Runs on the network thread. Subscribers
    /// receive: (remoteId, seqNum, sender node ID).
    /// @details Received messages are filtered per (sender node ID, remote ID)
    /// by a dmq::util::DuplicateFilter, as DataBus `Participant` does, and only
    /// for ids with a registered endpoint (an unknown id is ERR_NO_DISPATCHER
    /// each time). The transport ACKs a duplicate as usual. When the history
    /// table is full (DMQ_SEQ_HISTORY_MAX_KEYS) and a live history is dropped,
    /// OnError reports ERR_CAPACITY_EXCEEDED with aux = the new sender's node ID.
    /// @note Give every sender a unique node ID (DMQ_NODE_ID, 1-255). Senders
    /// left at 0 share one history per remote ID, and each numbers its messages
    /// from 0, so with two or more of them calling the same id, one's real
    /// messages can be dropped as the other's retries. The first such drop logs
    /// a warning.
    dmq::Signal<void(dmq::DelegateRemoteId id, uint16_t seqNum, uint8_t nodeId)> OnDuplicateDropped;

    /// @brief How many received messages were dropped as duplicates.
    uint32_t DuplicatesDropped() const noexcept { return m_duplicatesDropped.load(std::memory_order_relaxed); }

    /// @brief How long a received sequence number counts toward duplicate
    /// detection. Defaults to dmq::SEQ_HISTORY_EXPIRY (DMQ_SEQ_HISTORY_EXPIRY_MS).
    /// Zero turns filtering off, so every message reaches its endpoint and no
    /// history is allocated.
    /// @details Set it to the sender's retry window: (retries + 1) x its ACK
    /// timeout. A sender that restarts numbers its messages from the start
    /// again, so within this window its new messages look like retries of old
    /// ones and are dropped (reported through OnDuplicateDropped).
    /// @note See dmq::util::DuplicateFilter for the per-ID history size
    /// (DMQ_SEQ_HISTORY_SIZE), the rate it covers and the RAM it takes.
    void SetSeqHistoryExpiry(dmq::Duration expiry);

    /// @brief Attach the transport(s) this engine sends/receives through, and
    /// create the network thread.
    /// @details Call exactly once, after the owning class's own transport
    /// member(s) are constructed and before Start()/any send -- e.g. from the
    /// owning class's constructor body or a separate Create()-style init
    /// method. The owning class retains ownership; sendTransport/recvTransport
    /// must outlive this object. Pass a decorator (e.g. a ReliableTransport
    /// wrapping a raw one) as sendTransport to add ACK/retry reliability on
    /// top of an unreliable transport -- RemoteDispatcher only ever sees the
    /// ITransport interface, so it neither knows nor cares.
    ///
    /// Work the owning class marshals to GetThread() (opening its transports
    /// on the network thread) can run once this returns. A network thread that
    /// can't be created faults.
    /// @param sendTransport  Transport used for outgoing sends; also the
    ///                       transport GetSendTransport() returns for
    ///                       constructing RemoteChannel instances against.
    /// @param recvTransport  Transport used for the blocking receive loop.
    void Attach(dmq::transport::ITransport& sendTransport, dmq::transport::ITransport& recvTransport);

    /// @brief Optionally wire a RetryMonitor's delivery-failure signal to
    /// this engine's own OnDeliveryFailed signal.
    /// @details Call once, after Attach(), when the owning class layered
    /// RetryMonitor/ReliableTransport on top of its transport for ACK/retry
    /// reliability; the RetryMonitor must be built on GetTransportMonitor().
    /// Required in that case, not optional: without it RemoteInvokeWait()
    /// registers its send with the TransportMonitor itself, and the
    /// RetryMonitor's own registration of the same message then fails as a
    /// sequence-number collision. A transport with no RetryMonitor (e.g.
    /// ZeroMQ) skips this call: RemoteInvokeWait() still works, ending at
    /// the peer's ACK or the first TIMEOUT.
    /// Once attached, RemoteInvokeWait() treats a TIMEOUT as a retry in
    /// progress and waits for the final ACK or delivery failure.
    /// @param retryMonitor  The independently-owned RetryMonitor whose
    ///                      OnDeliveryFailed signal should forward here.
    void AttachRetryMonitor(RetryMonitor& retryMonitor);

    /// @brief Set the handler Stop() calls to close the underlying
    /// transport(s).
    /// @details Call once, any time before Stop() (typically right after
    /// Attach()). Necessary because some transports (sockets, serial ports)
    /// are blocking and won't return from Receive() until a message arrives
    /// or the resource is closed -- ITransport itself has no Close() (its
    /// concrete transports each expose their own), so Stop() calls this
    /// handler at the exact point closing needs to happen: after the exit
    /// flag is set, before the receive thread is joined.
    /// @param handler  Called by Stop() to close the transport(s). Optional
    ///                 -- if never set, Stop() simply skips this step.
    void SetCloseHandler(dmq::UnicastDelegate<void()> handler) { m_closeHandler = std::move(handler); }

    /// @brief Returns the network thread this engine dispatches on.
    /// @details Use `GetThread().IsCurrentThread()` for thread-affinity checks,
    /// or pass `GetThread()` as the destination thread to `dmq::MakeDelegate(...)`
    /// when marshaling a call from the owning class onto the network thread.
    /// Created by Attach(): give it a stack (`SetStackMem()`) before then.
    dmq::os::Thread& GetThread() { return m_thread; }

    /// @brief Returns the receive thread, created by Start(): give it a stack
    /// (`SetStackMem()`) or priority before then.
    dmq::os::Thread& GetRecvThread() { return m_recvThread; }

    /// @brief Returns the internal TransportMonitor, for wiring into whichever
    /// concrete transport(s) the owning class constructs, e.g.
    /// `transport.SetTransportMonitor(&GetTransportMonitor())`.
    TransportMonitor& GetTransportMonitor() { return m_transportMonitor; }

    /// @brief Returns the send transport for RemoteChannel instances: the
    /// `sendTransport` passed to Attach(), behind a thin wrapper that forwards
    /// every send to it.
    /// @details Pass this to RemoteChannel constructors so each channel owns
    /// its own Dispatcher while sharing the same physical transport. With no
    /// RetryMonitor attached, the wrapper registers a RemoteInvokeWait() send
    /// with GetTransportMonitor() just before it goes out, so its ACK can't
    /// arrive first; other sends pass straight through. A channel built on
    /// the raw transport instead gets no such registration, and its
    /// RemoteInvokeWait() then ends only at its time limit.
    /// Hard-faults if called before Attach().
    dmq::transport::ITransport& GetSendTransport();

    /// @brief Starts the network engine: creates the receive thread and starts
    /// the ACK timeout timer.
    ///
    /// @details Requires Attach() first. A second call while running does
    /// nothing; a call after Stop() faults (single use). A receive thread that
    /// can't be created faults. Thread-safe.
    void Start();

    /// @brief Stops the network engine and releases resources.
    ///
    /// @details This method gracefully shuts down the `RecvThread`, stops the timeout
    /// timer, and calls the handler set via SetCloseHandler() (if any) so the
    /// owning class can close its underlying transport socket(s). Then it joins
    /// the receive thread and ends the network thread: what is still queued
    /// there runs first (a send fails on the closed transport and is reported),
    /// and a call marshaled to GetThread() afterwards is refused
    /// (`THREAD/NOT_RUNNING`). After it returns nothing runs on either thread,
    /// so the transports, channels and RetryMonitor can be destroyed. A send
    /// the close handler doesn't unblock makes it wait. Attached but never
    /// started, it ends the network thread only (no close handler).
    ///
    /// Sends already queued on the network thread (async calls marshaled to
    /// GetThread(), such as a final STOP command) are sent before the
    /// transports close, waiting at most dmq::STOP_FLUSH_TIMEOUT
    /// (DMQ_STOP_FLUSH_TIMEOUT, 2 s); a send still queued after that fails on
    /// the closed transport and is reported. Their ACKs are not awaited: a reliable message whose
    /// ACK hasn't arrived by then is neither retried nor reported. Use a
    /// RemoteInvokeWait() call first when the peer must confirm it. A
    /// RemoteInvokeWait() still waiting ends at its own time limit.
    ///
    /// @note Blocks until the shutdown sequence is complete. Thread-safe: a
    /// second, concurrent call waits for the first to finish (so the close
    /// handler, and a handler on either dispatcher thread, must not call
    /// Start(); the close handler not Stop() or UnregisterEndpoint() either).
    /// Calling it on the
    /// network or receive thread (from a message handler) faults, after a
    /// `THREAD/WOULD_DEADLOCK` report: it would wait for itself. Marshal it to
    /// another thread instead.
    void Stop();

    /// @brief Registers a remote endpoint with the network engine.
    ///
    /// @details Maps a `DelegateRemoteId` to an endpoint (a remote delegate,
    /// through the `IRemoteInvoker` interface). When the `RemoteDispatcher`
    /// receives data from the transport layer, it uses the message ID to look
    /// up the registered endpoint and invokes it to deserialize and handle the
    /// payload. Thread-safe; may be called before or after Start().
    ///
    /// The endpoint must stay alive until UnregisterEndpoint() or Stop()
    /// returns. A null endpoint, a reserved id (dmq::ACK_REMOTE_ID 0,
    /// dmq::INVALID_REMOTE_ID 65535) or an id already registered faults.
    ///
    /// An endpoint registered here reports its receive errors only to its own
    /// error handler: set one (or use the RemoteChannel overload, which wires
    /// OnError). With none, a malformed message raises std::runtime_error on
    /// the network thread (desktop builds), which ends the program.
    ///
    /// @param id        The unique identifier for the remote message type.
    /// @param endpoint  Pointer to the endpoint instance responsible for
    ///                  handling this ID.
    void RegisterEndpoint(dmq::DelegateRemoteId id, dmq::IRemoteInvoker* endpoint);

    /// @brief Registers a RemoteChannel endpoint and automatically wires its
    /// error handler to fire this RemoteDispatcher's OnError signal.
    /// @details Equivalent to calling `channel.SetErrorHandler(...)` followed
    /// by `RegisterEndpoint(id, channel.GetEndpoint())`, so it replaces a
    /// handler set before. Prefer this overload so a new channel's send and
    /// receive errors are never left unreported. Call
    /// `channel.SetErrorHandler(...)` afterward to use a per-channel handler
    /// instead.
    /// @param id       The unique identifier for the remote message type.
    /// @param channel  The RemoteChannel instance responsible for handling
    ///                 this ID.
    template <class Sig>
    void RegisterEndpoint(dmq::DelegateRemoteId id, dmq::RemoteChannel<Sig>& channel) {
        channel.SetErrorHandler(dmq::MakeDelegate(this, &RemoteDispatcher::InternalErrorHandler));
        RegisterEndpoint(id, channel.GetEndpoint());
    }

    /// @brief Removes the endpoint registered for `id`, so it can be destroyed.
    /// @details When it returns, the endpoint is no longer called: a message
    /// already being handled on the network thread has finished. Called on the
    /// network thread itself (from a handler), the handler running now may be
    /// that endpoint's. On the receive thread (an OnStatus or OnError handler)
    /// it returns at once: no message is being handled then. A message for
    /// `id` received afterward is reported as ERR_NO_DISPATCHER. An id that
    /// isn't registered is ignored. Not from the close handler: it runs
    /// inside Stop(), which this waits for.
    /// @param id  The id passed to RegisterEndpoint().
    void UnregisterEndpoint(dmq::DelegateRemoteId id);

    /// @brief Generic helper function to synchronously invoke a remote
    /// delegate.
    ///
    /// @details Blocks the calling thread until the message's final outcome:
    /// 1. The remote endpoint acknowledges it (ACK): returns `true`.
    /// 2. It is abandoned: returns `false`. With a RetryMonitor attached
    ///    (AttachRetryMonitor()) that means its retries ran out
    ///    (`OnDeliveryFailed`); intermediate TIMEOUTs are retries in progress
    ///    and don't end the wait. Without one, the first TIMEOUT is final:
    ///    the dispatcher registers the send with its TransportMonitor itself
    ///    (the target must send through GetSendTransport()).
    /// 3. The send itself fails (serializer, buffer, transport): returns `false`
    ///    at once. The result is this call's own, also when other threads send
    ///    on the same endpoint or channel. The error is also reported (the
    ///    channel's error handler, `GetError()`, `dmq::ReportError()`), but never
    ///    thrown, also with no error handler set.
    ///
    /// The wait is bounded by GetInvokeWaitLimit(), which covers the whole
    /// retry window. Use RemoteInvokeWaitFor() for a shorter limit.
    ///
    /// **Thread Synchronization Logic:**
    /// * **If called from the network or receive thread:** The send executes
    ///   immediately and returns its result without waiting for an ACK: the
    ///   network thread would wait for itself, and the receive thread is the
    ///   one that reads ACKs.
    /// * **If called from any other thread:** The call is marshaled to the
    ///   Network Thread. The calling thread blocks on a semaphore until the ACK
    ///   (or final timeout) arrives.
    ///
    /// @tparam TClass   The class type of the remote endpoint (usually
    ///                  inferred).
    /// @tparam RetType  The return type of the function signature (usually
    ///                  void).
    /// @tparam Args     The argument types of the function signature.
    /// @param endpoint  The remote delegate to invoke.
    /// @param args      The arguments to forward to the remote function
    ///                  (anything convertible to the signature's types).
    /// @return `true` if the remote acknowledged the message (on the network
    ///         or receive thread: if the send succeeded); `false` on timeout or
    ///         a failed send.
    template <class TClass, class RetType, class... Args, class... CallArgs>
    bool RemoteInvokeWait(dmq::DelegateMemberRemote<TClass, RetType(Args...)>& endpoint, CallArgs&&... args)
    {
        return RemoteInvokeWaitInternal<dmq::DelegateMemberRemote<TClass, RetType(Args...)>, Args...>(
            endpoint, GetInvokeWaitLimit(), std::forward<CallArgs>(args)...);
    }

    /// @brief RemoteInvokeWait() with a caller-supplied limit on the wait.
    /// @details If `timeout` expires before the final outcome, returns `false`
    /// though the message may still be delivered: retries continue in the
    /// background. Use it when the caller can't block for the whole retry window.
    /// `timeout` starts once the send has run on the network thread: the wait
    /// for it to get there (behind the calls queued ahead of it) isn't counted.
    /// @param endpoint  The remote delegate to invoke.
    /// @param timeout   The most the caller waits for the outcome.
    /// @param args      The arguments to forward to the remote function.
    /// @return `true` if the remote acknowledged the message within `timeout`.
    template <class TClass, class RetType, class... Args, class... CallArgs>
    bool RemoteInvokeWaitFor(dmq::DelegateMemberRemote<TClass, RetType(Args...)>& endpoint, dmq::Duration timeout, CallArgs&&... args)
    {
        return RemoteInvokeWaitInternal<dmq::DelegateMemberRemote<TClass, RetType(Args...)>, Args...>(
            endpoint, timeout, std::forward<CallArgs>(args)...);
    }

    /// @brief Overload of RemoteInvokeWait that accepts a RemoteChannel
    /// directly.
    /// @details Equivalent to the DelegateMemberRemote overload; routes
    /// through the channel's internal delegate. Prefer this when the
    /// endpoint is managed by a RemoteChannel (i.e. configured via
    /// `channel.Bind()`).
    /// @tparam RetType  The return type of the function signature (usually
    ///                  void).
    /// @tparam Args     The argument types of the function signature.
    /// @param channel   The RemoteChannel instance to invoke.
    /// @param args      The arguments to forward to the remote function.
    /// @return `true` if the remote acknowledged the message; `false` on
    ///         timeout or a failed send.
    template <class RetType, class... Args, class... CallArgs>
    bool RemoteInvokeWait(dmq::RemoteChannel<RetType(Args...)>& channel, CallArgs&&... args)
    {
        return RemoteInvokeWaitInternal<dmq::RemoteChannel<RetType(Args...)>, Args...>(
            channel, GetInvokeWaitLimit(), std::forward<CallArgs>(args)...);
    }

    /// @brief RemoteInvokeWait() on a RemoteChannel with a caller-supplied limit.
    /// @details See the DelegateMemberRemote overload of RemoteInvokeWaitFor().
    template <class RetType, class... Args, class... CallArgs>
    bool RemoteInvokeWaitFor(dmq::RemoteChannel<RetType(Args...)>& channel, dmq::Duration timeout, CallArgs&&... args)
    {
        return RemoteInvokeWaitInternal<dmq::RemoteChannel<RetType(Args...)>, Args...>(
            channel, timeout, std::forward<CallArgs>(args)...);
    }

    /// @brief Default limit for RemoteInvokeWait():
    /// (retries + 1) x (ACK timeout + TIMEOUT_POLL_INTERVAL) + ACK timeout / 2.
    /// Each attempt's TIMEOUT can be reported up to one poll interval late; the
    /// half ACK timeout is scheduling slack. Retries are 0 without a
    /// RetryMonitor attached. With the defaults (2 s, 3 retries): 9.4 s.
    dmq::Duration GetInvokeWaitLimit() const;

    /// How often the network thread checks for ACK timeouts
    /// (dmq::REMOTE_DISPATCHER_POLL_INTERVAL, DMQ_REMOTE_DISPATCHER_POLL_INTERVAL_MS).
    static constexpr std::chrono::milliseconds TIMEOUT_POLL_INTERVAL = dmq::REMOTE_DISPATCHER_POLL_INTERVAL;

private:
    dmq::os::Thread m_thread;
    TransportMonitor m_transportMonitor;
    dmq::UnicastDelegate<void()> m_closeHandler;

    /// @brief Shared synchronization state for RemoteInvokeWaitInternal().
    /// @details All fields are guarded by `mtx`. The dispatched sequence number
    /// is not known until the send executes on the network thread, but the final
    /// outcome (ACK, final TIMEOUT, or delivery failure) can arrive first — e.g.
    /// on a loopback transport. Outcomes that arrive before the seq is recorded
    /// are buffered in `early` and reconciled by SetSeq(), so a fast one is
    /// never lost.
    ///
    /// The status callbacks are member functions bound through a shared_ptr
    /// (DelegateMemberSp), not capturing lambdas, so registering them per call
    /// doesn't heap-allocate a std::function.
    struct InvokeWaitState {
        dmq::DelegateRemoteId remoteId = 0; ///< The call's remote id; set before use, never changed
        bool retrying = false;      ///< A RetryMonitor is attached: TIMEOUT isn't final
        bool complete = false;      ///< Final outcome received for expectedSeq
        bool success = false;       ///< Final outcome was an ACK
        bool seqSet = false;        ///< expectedSeq is valid
        uint16_t expectedSeq = 0;   ///< Seq assigned to the dispatched message
        /// Final outcomes (true = ACKed) received before seqSet, by seq.
        dmq::xmap<uint16_t, bool> early;

        /// @brief Record a final outcome for `seq`.
        /// @return true if it completed the wait, so the caller must Signal().
        bool Report(uint16_t seq, bool acked) {
            dmq::LockGuard<dmq::Mutex> lock(mtx);
            if (!seqSet) {
                early.emplace(seq, acked);   // keep the first outcome per seq
                return false;
            }
            if (complete || seq != expectedSeq)
                return false;
            complete = true;
            success = acked;
            return true;
        }

        /// @brief TransportMonitor::OnSendStatus handler. With a RetryMonitor
        /// attached, a TIMEOUT only means a retry follows; the message is final
        /// on SUCCESS or on the RetryMonitor's delivery failure. Without one,
        /// the first TIMEOUT is final.
        void HandleSendStatus(dmq::DelegateRemoteId id, uint16_t seq, TransportMonitor::Status status) {
            if (id != remoteId)
                return;
            const bool acked = (status == TransportMonitor::Status::SUCCESS);
            if (!acked && retrying)
                return;
            if (Report(seq, acked))
                sem.Signal();
        }

        /// @brief RemoteDispatcher::OnDeliveryFailed handler (retries exhausted).
        void HandleDeliveryFailed(dmq::DelegateRemoteId id, uint16_t seq) {
            if (id == remoteId && Report(seq, false))
                sem.Signal();
        }

        /// @brief Record the seq the send was given, on the network thread, and
        /// reconcile an outcome that arrived before it was known.
        void SetSeq(uint16_t seq) {
            bool notify = false;
            {
                dmq::LockGuard<dmq::Mutex> lock(mtx);
                expectedSeq = seq;
                seqSet = true;
                auto it = early.find(expectedSeq);
                if (it != early.end()) {
                    complete = true;
                    success = it->second;
                    notify = true;
                }
                early.clear();
            }
            if (notify)
                sem.Signal();
        }
        dmq::Mutex mtx;              // Generic Mutex
        dmq::Semaphore sem;          // Portable wake signal (DMQ_HAS_SEMAPHORE is
                                     // available everywhere this file is included --
                                     // see DelegateMQ.h's #if defined(DMQ_HAS_SEMAPHORE)
                                     // guard -- unlike dmq::ConditionVariable, which
                                     // has no port on Zephyr/CMSIS-RTOS2/NuttX)
        XALLOCATOR
    };

    /// @brief One send with its own outcome and sequence number (not the
    /// target's shared GetError()/GetLastSeqNum(), which another thread's send
    /// on the same target can change in between). A failed send is recorded,
    /// reported and returned, never thrown: on the network thread a throw
    /// would end the program, and the caller gets the result as `false`.
    template <class Target, class... A>
    static dmq::detail::RemoteSendResult SendOne(Target& target, A&&... args) {
        return target.SendWithResult(false, std::forward<A>(args)...);
    }

    /// @brief InvokeWaitState plus the send itself, which runs on the network
    /// thread as an async-wait member delegate (no std::function closure).
    /// Only Send() depends on Target and Args; the rest stays non-templated.
    template <class Target, class... Args>
    struct InvokeWaitCall : InvokeWaitState {
        Target* target = nullptr;   ///< The caller's sender; outlives the call (WAIT_INFINITE dispatch)
        RemoteDispatcher* owner = nullptr;  ///< Outlives the call: Stop() waits for the network thread

        bool Send(Args... args) {
            // Without a RetryMonitor, GetSendTransport() registers this send
            // with the TransportMonitor (see SendTracker)
            owner->m_trackNextSend = (owner->m_retryMonitor == nullptr);
            const auto result = SendOne(*target, std::forward<Args>(args)...);
            // Cleared if the send didn't go through GetSendTransport(); the
            // wait then ends at its limit, as before
            owner->m_trackNextSend = false;
            if (result.error != dmq::DelegateError::SUCCESS)
                return false;   // nothing was sent: no seq to wait for
            SetSeq(result.seqNum);
            return true;
        }
    };

    /// @brief Shared implementation for both RemoteInvokeWait() overloads.
    /// @tparam Target  A sender with SendWithResult(Args...) and
    ///                 GetRemoteId(): DelegateMemberRemote or RemoteChannel.
    template <class Target, class... Args, class... CallArgs>
    bool RemoteInvokeWaitInternal(Target& target, dmq::Duration timeout, CallArgs&&... args)
    {
        // [Network or Receive Thread] Send now, without waiting for the ACK:
        // the network thread would wait for itself, and the receive thread is
        // the one that reads ACKs.
        if (m_thread.IsCurrentThread() || m_recvThread.IsCurrentThread())
            return SendOne(target, std::forward<CallArgs>(args)...).error == dmq::DelegateError::SUCCESS;

        // 1. [Caller Thread] Create the shared call state: synchronization,
        // the status handlers and the send.
        auto call = dmq::xmake_shared<InvokeWaitCall<Target, Args...>>();
        call->remoteId = target.GetRemoteId();
        call->retrying = (m_retryMonitor != nullptr);
        call->target = &target;
        call->owner = this;
        std::shared_ptr<InvokeWaitState> state = call;

        // 2. [Caller Thread] Register the handlers that report the final outcome.
        dmq::ScopedConnection conn = m_transportMonitor.OnSendStatus.Connect(
            dmq::MakeDelegate(state, &InvokeWaitState::HandleSendStatus));
        dmq::ScopedConnection failedConn;
        if (state->retrying)
            failedConn = OnDeliveryFailed.Connect(dmq::MakeDelegate(state, &InvokeWaitState::HandleDeliveryFailed));

        // 3-5. [Caller Thread] Dispatch the send to the Network Thread queue.
        // WAIT_INFINITE: Send() uses a raw pointer to the caller's `target`. If
        // this wait timed out while the message was still queued, a caller
        // seeing "failed" could free `target` while the still-queued send later
        // runs against a dangling pointer.
        auto retVal = dmq::MakeDelegate(call, &InvokeWaitCall<Target, Args...>::Send, m_thread, dmq::WAIT_INFINITE)
            .AsyncInvoke(std::forward<CallArgs>(args)...);

        if (retVal.has_value() && retVal.value() == true)
        {
            // 6. [Caller Thread] BLOCK until a status handler (or SetSeq()'s
            // reconciliation) completes the wait, or timeout. Whichever
            // one sets state->complete/state->success calls state->sem.Signal()
            // exactly once, outside the lock; Signal()-before-Wait() is safe since
            // dmq::Semaphore retains its signaled state (see delegate/Semaphore.h).
            // If Wait() times out, state->success is still correctly read below --
            // it was initialized false and nothing sets it without also signaling.
            state->sem.Wait(timeout);
            dmq::LockGuard<dmq::Mutex> lock(state->mtx);
            return state->success;
        }

        // 7. [Caller Thread] The send failed, or never ran (the network thread
        // isn't running). 'conn' disconnects on scope exit. A status callback
        // racing with our return is bound through a weak_ptr (DelegateMemberSp):
        // it either runs while 'state' is alive or finds it expired.
        return false;
    }

    void RecvThread();
    /// Does nothing: Stop() and UnregisterEndpoint() call it on the network
    /// thread and wait, so the calls queued ahead of it finish first.
    void FlushQueued() {}
    void Incoming(dmq::transport::DmqHeader& header, std::shared_ptr<dmq::ByteWriter> arg_data);
    void Timeout();
    /// The running part of Stop(); returns whether the flush finished in time.
    bool StopRunning();
    void InternalErrorHandler(dmq::DelegateRemoteId id, dmq::DelegateError error, dmq::DelegateErrorAux aux);
    void InternalStatusHandler(dmq::DelegateRemoteId id, uint16_t seq, TransportMonitor::Status status);
    void InternalDeliveryFailedHandler(dmq::DelegateRemoteId id, uint16_t seqNum);

    enum class State { IDLE, RUNNING, STOPPED };

    dmq::os::Thread m_recvThread;
    std::atomic<bool> m_recvThreadExit{ false };
    /// Wakes the receive thread's wait after a failed Receive() when Stop() runs
    dmq::Semaphore m_recvRetryWake;
    Timer m_timeoutTimer;
    dmq::ScopedConnection m_timeoutTimerConn;

    /// Serializes Start() and Stop(); guards m_state
    dmq::Mutex m_lifecycleMutex;
    State m_state = State::IDLE;

    // Set by Attach(). Not owned -- the owning class retains ownership of
    // whatever concrete transport(s) these point to.
    dmq::transport::ITransport* m_txTransport = nullptr;
    dmq::transport::ITransport* m_rxTransport = nullptr;

    /// Guards m_receiveIdMap: registration runs on any thread, lookups on the
    /// network thread
    dmq::Mutex m_endpointMutex;
    dmq::xmap<dmq::DelegateRemoteId, dmq::IRemoteInvoker*> m_receiveIdMap;

    /// Guards m_dupFilter and writes of m_duplicatesDropped: checks run on the
    /// network thread, SetSeqHistoryExpiry() on any
    dmq::Mutex m_dupMutex;
    dmq::util::DuplicateFilter m_dupFilter;
    std::atomic<uint32_t> m_duplicatesDropped{ 0 };
    /// The node-0 warning in Incoming() was logged; network thread only
    bool m_warnedNodeZeroDrop = false;
    dmq::ScopedConnection m_statusConn;
    dmq::ScopedConnection m_deliveryFailedConn;

    /// Set by AttachRetryMonitor(); not owned. Decides whether a TIMEOUT is
    /// final for RemoteInvokeWait() and sizes GetInvokeWaitLimit().
    RetryMonitor* m_retryMonitor = nullptr;

    /// @brief The transport GetSendTransport() returns: forwards every send to
    /// the attached send transport. A RemoteInvokeWait() send with no
    /// RetryMonitor attached (m_trackNextSend, on the network thread) is
    /// first registered with m_transportMonitor, as a RetryMonitor would do,
    /// so the peer's ACK completes the wait. Registering before the send, not
    /// after, means an ACK can't arrive for a message not yet registered.
    class SendTracker : public dmq::transport::ITransport {
    public:
        explicit SendTracker(RemoteDispatcher& owner) : m_owner(owner) {}
        int Send(const dmq::ByteWriter& os, const dmq::transport::DmqHeader& header) override;
        int Receive(dmq::ByteReader& is, dmq::transport::DmqHeader& header) override;
    private:
        RemoteDispatcher& m_owner;
    };

    /// Set and cleared by InvokeWaitCall::Send() around its one send; read and
    /// written only on the network thread (SendTracker checks that first).
    bool m_trackNextSend = false;
    SendTracker m_sendTracker{ *this };
};

} // namespace dmq::rpc

#endif // REMOTE_DISPATCHER_H
