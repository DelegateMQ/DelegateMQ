#ifndef DMQ_PARTICIPANT_H
#define DMQ_PARTICIPANT_H

/// @file Participant.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Participant: a remote node on the DataBus, with its transport and a remote channel per topic
/// signature.

#include "delegate-mq/delegate/DelegateRemote.h"
#include "delegate-mq/delegate/DelegateAsync.h"
#include "delegate-mq/delegate/Signal.h"
#include "delegate-mq/delegate/UnicastDelegate.h"
#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/port/transport/common/ITransport.h"
#include "delegate-mq/port/transport/common/DmqHeader.h"
#include "delegate-mq/extras/dispatcher/RemoteChannel.h"
#include "delegate-mq/extras/util/Fault.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <new>
#include <string>
#include <memory>
#include <type_traits>

namespace dmq::databus {

namespace detail {
    class ServiceLinkState;
    struct NodeParticipant;

    /// True when F is a delegate of signature Sig (a Delegate subclass, or a
    /// UnicastDelegate): assigned as it is, not wrapped in a DelegateFunction
    /// (std::function) like a lambda or a function pointer.
    template <typename Sig, typename F>
    inline constexpr bool IsDelegateOf =
        std::is_base_of_v<dmq::Delegate<Sig>, std::decay_t<F>> ||
        std::is_same_v<dmq::UnicastDelegate<Sig>, std::decay_t<F>>;
}

/// A Participant represents a remote node in the DataBus network.
/// It manages the transport and the remote channels for different signatures.
///
/// LIFETIME NOTE: This class assumes that the ITransport object passed to the constructor 
/// will outlive the Participant instance.
class Participant : public std::enable_shared_from_this<Participant> {
    XALLOCATOR
    friend class DataBus;
    friend class detail::ServiceLinkState;     // AttachInvoker()/DetachInvoker() (ServiceLink.h)
    friend struct detail::NodeParticipant;     // MakeNodeParticipant()
public:
    Participant(dmq::transport::ITransport& transport) : m_transport(&transport) {}

    /// Set a thread to serialize all outgoing sends.
    /// When set, Send() posts the channel invocation to this thread rather than
    /// executing inline on the caller's thread. This provides two benefits:
    ///   1. Thread safety: concurrent Publish() calls from multiple threads are
    ///      safe — each send is queued rather than racing on the shared stream.
    ///   2. Non-blocking callers: blocking I/O in the transport cannot stall
    ///      unrelated publishing threads.
    /// Without a send thread, sends run inline on the publishing thread, one
    /// at a time (concurrent publishers wait for each other).
    /// @note Any thread. Doesn't wait for a send in progress: an owner taking
    /// the thread away calls StopSending() first.
    void SetSendThread(dmq::IThread* thread) { m_sendThread.store(thread, std::memory_order_release); }

    /// @brief Stop sending, for good: the owner is removing this participant
    /// and will close its transport. Later sends are skipped, and this waits
    /// for an inline send in progress to finish. Sends already queued on the
    /// send thread still run: the owner drains that thread before it closes
    /// the transport.
    /// @note Not under a lock that a send's callbacks can take (an inline
    /// send's failure callbacks run inside it): it waits for that send. On
    /// participants with no send thread, two threads each inline-sending on
    /// one participant must not stop each other's from a send's failure
    /// callback: each would wait for the other. The nodes set a send thread
    /// while running, where sends aren't inline.
    void StopSending() {
        m_sendStopped.store(true, std::memory_order_release);
        // An inline send that saw m_sendStopped false holds m_sendMutex
        dmq::LockGuard<dmq::RecursiveMutex> sendLock(m_sendMutex);
    }

    /// @brief How long a received sequence number counts toward duplicate
    /// detection. Defaults to dmq::SEQ_HISTORY_EXPIRY (DMQ_SEQ_HISTORY_EXPIRY_MS).
    /// @details Set it to the sender's retry window (its ACK timeout times its
    /// retries): long enough that every retry of a message is caught, and no
    /// longer. A sender that restarts numbers its messages from the start again,
    /// so within this window its new messages look like retries of old ones and
    /// are dropped (reported through OnDuplicateDropped). Messages that must get
    /// through a restart carry their own session or sequence field (see
    /// example/sensor-node's MessageBase).
    /// @note Keep `expiry < 65536 / (per-sender msg/s)` so 16-bit sequence
    /// numbers from a high-rate sender do not wrap around while still in the
    /// expiry window (which would cause legitimate messages to be dropped as
    /// duplicates).
    /// @note The history holds the last dmq::SEQ_HISTORY_SIZE
    /// (DMQ_SEQ_HISTORY_SIZE, default 8) numbers per sender and remote ID, so a
    /// retry is caught only if fewer than that many newer messages on the same
    /// ID arrived since the original. With the default 2 s ACK timeout that is
    /// about 4 msg/s per ID; above it a retry after a lost ACK can be handled
    /// twice. Raise DMQ_SEQ_HISTORY_SIZE to at least (msg/s per ID x ACK
    /// timeout) for reliable topics faster than that.
    /// @note A participant keeps at most dmq::SEQ_HISTORY_MAX_KEYS
    /// (DMQ_SEQ_HISTORY_MAX_KEYS, default 64) histories, one per sender and
    /// remote ID. When the table is full the history heard from least recently
    /// is evicted; if it was still inside the expiry window the participant
    /// reports ERR_CAPACITY_EXCEEDED, since a retry on it can then be handled
    /// twice.
    void SetSeqHistoryExpiry(dmq::Duration expiry) {
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        m_seqHistoryExpiry = expiry;
    }

    /// @brief Fired when a received message is dropped as a duplicate: a retry of
    /// one already delivered, or a restarted sender reusing a sequence number
    /// within the history window (see SetSeqHistoryExpiry()). Retries are normal
    /// on a lossy link; a steady stream of drops from one sender after it
    /// restarted is not. Called on the thread that calls ProcessIncoming().
    /// Subscribers receive: (remoteId, seqNum, sender node ID).
    dmq::Signal<void(dmq::DelegateRemoteId, uint16_t, uint8_t)> OnDuplicateDropped;

    /// @brief How many received messages were dropped as duplicates.
    uint32_t DuplicatesDropped() const noexcept { return m_duplicatesDropped.load(std::memory_order_relaxed); }

    /// @brief True for the remote IDs the library uses itself: 0 (ACK) and
    /// 0xFFFA-0xFFFF (link heartbeat, the diagnostic consoles' packets, and
    /// INVALID_REMOTE_ID). AddRemoteTopic() and RegisterHandler() fault on them.
    /// Applications should use 0x0001-0xFEFF (docs/WIRE-PROTOCOL.md).
    static constexpr bool IsReservedRemoteId(dmq::DelegateRemoteId id) noexcept {
        return id == dmq::ACK_REMOTE_ID || id >= 0xFFFA;
    }

    /// @brief Map a topic string to a remote ID for outbound sends to this
    /// participant.
    /// @details When local `DataBus::Publish()` sends to `topic`, it is
    /// serialized and sent to this participant using `remoteId` on the wire.
    /// Required for the sending side of remote distribution — see
    /// `docs/DATABUS.md`'s "Setup Checklist".
    /// @param topic     Topic string to map.
    /// @param remoteId  Wire identifier this topic is sent as. Must match the
    ///                  ID the receiving node registers via
    ///                  `DataBus::AddIncomingTopic<T>()` for the same topic.
    ///                  Not 0 or 0xFFFA-0xFFFF, which the library uses
    ///                  (docs/WIRE-PROTOCOL.md): faults (IsReservedRemoteId()).
    void AddRemoteTopic(const dmq::xstring& topic, dmq::DelegateRemoteId remoteId) {
        // A reserved ID would be taken by the library on the receiving node
        // (ACK, heartbeat, diagnostics) and never reach a handler
        DMQ_ASSERT_TRUE(!IsReservedRemoteId(remoteId));
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        m_topicToRemoteId[topic] = remoteId;
    }

    // Enable or disable continuous error mode (disables error latching).
private:
    void EnableContinuousErrors(bool enable) {
        m_continuousErrors.store(enable);   // from DataBus, under its lock, not this one
    }
public:

    /// Subscribe to technical errors (serialization/dispatch) for this participant.
    /// @param func A lambda, function pointer, member delegate or
    ///        UnicastDelegate<void(const dmq::xstring&, dmq::DelegateError)>;
    ///        a delegate is connected as it is (no std::function).
    template <typename F>
    [[nodiscard]] dmq::ScopedConnection SubscribeError(F&& func) {
        using Sig = void(const dmq::xstring&, dmq::DelegateError);
        dmq::UnicastDelegate<Sig> ud;
        if constexpr (detail::IsDelegateOf<Sig, F>)
            ud = std::forward<F>(func);
        else
            ud = dmq::DelegateFunction<Sig>(std::forward<F>(func));
        return m_errorSignal.Connect(std::move(ud));
    }

    /// @brief Suppress spurious ERR_TRANSPORT_RECEIVE reports while shutting down
    /// (e.g. when closing the underlying transport to unblock ProcessIncoming()).
    void SetStopping(bool stopping) noexcept {
        m_stopping.store(stopping, std::memory_order_release);
    }

    /// Process incoming data from the transport.
    /// @note One caller at a time, and not from inside a handler it runs: the
    /// message is read in place from the transport's receive buffer, which the
    /// next Receive() overwrites. A second call while one is in progress faults
    /// (DMQ_ASSERT_TRUE).
    /// Blocks for up to the transport's receive timeout when nothing arrives: for a
    /// UDP SUB socket, DMQ_UDP_SUB_RECV_TIMEOUT_MS (2 s by default). A thread that
    /// calls this between other work (from a timer, a polling loop) needs a short
    /// timeout: call the transport's SetRecvTimeout() (e.g. 1-2 ms) after Create().
    /// @return The result code from ITransport::Receive (0 on message,
    ///         ITransport::RECEIVE_NO_DATA when idle, < 0 on transport error).
    int ProcessIncoming() {
        dmq::transport::DmqHeader header;
        // Views the transport's receive buffer: valid until its next Receive(),
        // and ProcessIncoming() is never called concurrently, so it stays valid
        // through the dispatch below
        dmq::ByteReader inputStream;

        // One caller at a time (see the @note): a second one would overwrite the
        // receive buffer this call is still reading. Faults instead.
        {
            dmq::LockGuard<dmq::Mutex> receiveLock(m_receiveMutex);
            DMQ_ASSERT_TRUE(!m_processing);
            m_processing = true;
        }
        struct ProcessingExit {
            Participant& p;
            ~ProcessingExit() {
                dmq::LockGuard<dmq::Mutex> receiveLock(p.m_receiveMutex);
                p.m_processing = false;
            }
        } processingExit{ *this };

        const int result = m_transport->Receive(inputStream, header);

        if (result < 0) {
            // Genuine transport fault (bad frame, truncated datagram, socket error).
            // ITransport::RECEIVE_NO_DATA (> 0) is an idle timeout, not an error.
            // Suppress during orderly shutdown when closing the transport unblocks Receive().
            if (!m_stopping.load(std::memory_order_acquire)) {
                ReportChannelError(dmq::INVALID_REMOTE_ID, dmq::DelegateError::ERR_TRANSPORT_RECEIVE, result);
            }
            return result;
        }

        if (result == 0) {
            // Validate header marker and protocol version
            if (!header.IsValid()) {
                ReportChannelError(dmq::INVALID_REMOTE_ID, dmq::DelegateError::ERR_TRANSPORT_RECEIVE, 0);
                return -1; // Protocol error
            }

            dmq::DelegateRemoteId id = header.GetId();
            uint16_t seqNum = header.GetSeqNum();

            // An ACK was already handled inside the transport (it cleared the
            // pending entry in the transport monitor). It has no channel, so
            // it isn't an ERR_NO_DISPATCHER.
            if (id == dmq::ACK_REMOTE_ID)
                return 0;

            dmq::IRemoteInvoker* invoker = nullptr;
            std::shared_ptr<void> channelLifetime; // keeps channel alive across lock gap
            bool duplicate = false;
            bool historyEvicted = false;
            {
                dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
                auto it = m_channels.find(id);
                if (it != m_channels.end()) {
                    // Filter out duplicate messages (retries)
                    const dmq::TimePoint now = dmq::Clock::now();
                    SeqHistory& history = HistoryForLocked(HistoryKey(header.GetNodeId(), id), now, historyEvicted);
                    if (history.is_duplicate(seqNum, now, m_seqHistoryExpiry)) {
                        duplicate = true;
                        // Serialized under m_mutex: plain load+store avoids libatomic RMW on Cortex-M0
                        m_duplicatesDropped.store(m_duplicatesDropped.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
                    } else {
                        channelLifetime = it->second.channel;
                        invoker = it->second.invoker;
                    }
                }
            }

            // The history table was full (DMQ_SEQ_HISTORY_MAX_KEYS): the least
            // recently heard live sender and ID lost its history, so a retry of
            // one of its messages can now be handled twice. aux = the new sender.
            if (historyEvicted)
                ReportChannelError(id, dmq::DelegateError::ERR_CAPACITY_EXCEEDED, header.GetNodeId(), seqNum);

            // Dropped, not delivered: counted above and reported outside the lock,
            // never silently
            if (duplicate) {
                OnDuplicateDropped(id, seqNum, header.GetNodeId());
                return 0;
            }

            // Invoke outside the lock to prevent deadlocks and allow re-entry
            if (invoker) {
                invoker->Invoke(inputStream);
            } else {
                ReportChannelError(id, dmq::DelegateError::ERR_NO_DISPATCHER, 0, seqNum);
            }
        }
        return result;
    }

    /// Send data for a topic.
    /// If a send thread was set via SetSendThread(), the channel invocation is
    /// dispatched asynchronously to that thread. Otherwise it executes inline.
    /// @param serializerOwner Keeps `serializer` alive while a channel uses it
    /// (DataBus passes the one RegisterSerializer() gave it). With an owner, a
    /// different serializer than the channel's replaces a send-only channel, so
    /// a re-registered serializer takes effect and the old one is released once
    /// no queued send uses it. Empty: the caller keeps `serializer` alive, and a
    /// channel keeps the first serializer it was made with.
    template <typename T>
    bool DispatchIfInterested(const dmq::xstring& topic, const T& data, dmq::ISerializer<void(T)>* serializer,
                              const std::shared_ptr<void>& serializerOwner = nullptr) {
        std::shared_ptr<dmq::RemoteChannel<void(T)>> channel;
        bool typeMismatch = false;
        dmq::DelegateRemoteId remoteId = 0;

        {
            dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            auto it = m_topicToRemoteId.find(topic);
            if (it != m_topicToRemoteId.end()) {
                if (!serializer) {
                    return true;
                }
                remoteId = it->second;
                channel = GetOrCreateChannelLocked<T>(remoteId, *serializer, typeMismatch, serializerOwner);
            } else {
                return false;
            }
        }

        if (typeMismatch) {
            ReportChannelError(remoteId, dmq::DelegateError::ERR_TYPE_MISMATCH, 0, 0, &topic);
            DMQ_ASSERT();
            return true;
        }

        if (channel) {
            // Held across an inline send, so StopSending() returns only once it
            // is finished (the owner closes the transport next), and so inline
            // sends from several publishers don't share the channel's buffer
            dmq::LockGuard<dmq::RecursiveMutex> sendLock(m_sendMutex);
            // Being removed: the publish raced DataBus::RemoveParticipant() and
            // the transport is closing. Not sent, as if it came a moment later.
            if (m_sendStopped.load(std::memory_order_acquire))
                return true;
            dmq::IThread* const sendThread = m_sendThread.load(std::memory_order_acquire);
            if (sendThread) {
                // Static function, not a lambda (no capture to allocate) and not
                // a member (the queued message must not hold a raw `this`; the
                // Participant may be destroyed before the send thread runs it).
                // The channel shared_ptr keeps the channel alive until then.
                (void)dmq::MakeDelegate(&Participant::AsyncSend<T>, *sendThread).AsyncInvoke(channel, data);
            } else {
                (*channel)(data);
            }
        }
        return true;
    }

    template <typename T>
    void Send(const dmq::xstring& topic, const T& data, dmq::ISerializer<void(T)>& serializer) {
        DispatchIfInterested(topic, data, &serializer);
    }

    /// @brief Internal helper to execute a remote send on a background thread.
    /// @details Static so the queued message holds no `this`: the channel
    /// shared_ptr is all it needs, and the Participant may be gone by then.
    template <typename T>
    static void AsyncSend(std::shared_ptr<dmq::RemoteChannel<void(T)>> channel, T data) {
        if (channel) {
            (*channel)(data);
        }
    }

    /// @brief Register a local handler invoked when data arrives from this
    /// participant for `remoteId`, using a `std::function`.
    /// @details Required for the receiving side of remote distribution — see
    /// `docs/DATABUS.md`'s "Setup Checklist". Creates the participant's
    /// `RemoteChannel<void(T)>` for `remoteId` if one doesn't already exist.
    /// @tparam T          Message type this handler expects. Must match the
    ///                    type the sending node publishes as `remoteId`, or
    ///                    this reports ERR_TYPE_MISMATCH via
    ///                    `Participant::SubscribeError`/`DataBus::SubscribeError`
    ///                    and asserts.
    /// @param remoteId    Wire identifier to handle incoming data for.
    ///                    Not a reserved ID (IsReservedRemoteId()): faults.
    /// @param serializer  Deserializes the incoming wire bytes into a `T`.
    /// @param func        Called with each deserialized `T`.
    template <typename T>
    void RegisterHandler(dmq::DelegateRemoteId remoteId, dmq::ISerializer<void(T)>& serializer, std::function<void(T)> func) {
        DMQ_ASSERT_TRUE(!IsReservedRemoteId(remoteId));    // never delivered: see AddRemoteTopic()
        bool typeMismatch = false;
        {
            dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            auto channel = GetOrCreateChannelLocked<T>(remoteId, serializer, typeMismatch);
            if (channel) {
                // Use Bind() to register the callback for incoming calls.
                channel->Bind(func, remoteId);
                MarkHandlerLocked(remoteId);
            }
        }
        if (typeMismatch) {
            ReportChannelError(remoteId, dmq::DelegateError::ERR_TYPE_MISMATCH, 0);
            DMQ_ASSERT();
        }
    }

    /// @brief Register a local handler invoked when data arrives from this
    /// participant for `remoteId`, using a raw lambda or functor.
    /// @details Same behavior as the `std::function` overload above, just
    /// without the `std::function` wrapping overhead for a plain callable.
    /// @tparam T          Message type this handler expects. Must match the
    ///                    type the sending node publishes as `remoteId`, or
    ///                    this reports ERR_TYPE_MISMATCH via
    ///                    `Participant::SubscribeError`/`DataBus::SubscribeError`
    ///                    and asserts.
    /// @tparam F          Callable type, deduced from `func`. Must be invocable
    ///                    as `void(T)`.
    /// @param remoteId    Wire identifier to handle incoming data for.
    ///                    Not a reserved ID (IsReservedRemoteId()): faults.
    /// @param serializer  Deserializes the incoming wire bytes into a `T`.
    /// @param func        Called with each deserialized `T`.
    template <typename T, typename F, typename = std::enable_if_t<dmq::trait::is_callable<F>::value>>
    void RegisterHandler(dmq::DelegateRemoteId remoteId, dmq::ISerializer<void(T)>& serializer, F&& func) {
        DMQ_ASSERT_TRUE(!IsReservedRemoteId(remoteId));    // never delivered: see AddRemoteTopic()
        bool typeMismatch = false;
        {
            dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            auto channel = GetOrCreateChannelLocked<T>(remoteId, serializer, typeMismatch);
            if (channel) {
                // Use Bind() to register the callback for incoming calls.
                channel->Bind(std::forward<F>(func), remoteId);
                MarkHandlerLocked(remoteId);
            }
        }
        if (typeMismatch) {
            ReportChannelError(remoteId, dmq::DelegateError::ERR_TYPE_MISMATCH, 0);
            DMQ_ASSERT();
        }
    }

private:
    /// Handle remoteId with a raw invoker instead of a RemoteChannel (a
    /// ServiceLink's request/reply envelope). owner keeps the invoker alive
    /// through a ProcessIncoming() that already looked it up. typeKey guards
    /// the ID against a topic of another type. false: the ID is taken.
    bool AttachInvoker(dmq::DelegateRemoteId remoteId, std::shared_ptr<void> owner,
                       dmq::IRemoteInvoker* invoker, dmq::TypeKey typeKey) {
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        if (m_channels.find(remoteId) != m_channels.end())
            return false;
        // A receive handler: never replaced by a publish (GetOrCreateChannelLocked())
        m_channels[remoteId] = { std::move(owner), invoker, nullptr, true };
        m_channelTypes.emplace(remoteId, typeKey);
        return true;
    }

    /// Name the topic an incoming remote ID carries (DataBus::AddIncomingTopic(),
    /// AddRelayTopic()), so its errors report the topic rather than the ID.
    void NameIncomingTopic(dmq::DelegateRemoteId remoteId, const dmq::xstring& topic) {
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        m_incomingTopics[remoteId] = topic;
    }

    /// A handler is bound to remoteId's channel: a publish never replaces it.
    /// Caller holds m_mutex, and the channel exists.
    void MarkHandlerLocked(dmq::DelegateRemoteId remoteId) {
        auto it = m_channels.find(remoteId);
        if (it != m_channels.end())
            it->second.hasHandler = true;
    }

    /// The prefix of the name an error on a remote ID with no channel gets
    /// ("UnknownRemoteId:<id>"), and the one latch entry all of them share.
    static constexpr const char* UNKNOWN_REMOTE_ID = "UnknownRemoteId";

    /// True for "UnknownRemoteId:<id>": a name the network chose, not a topic.
    /// DataBus latches all of them under one entry, as FireErrorSignal() does.
    static bool IsUnknownRemoteIdName(const dmq::xstring& name) {
        const size_t len = std::strlen(UNKNOWN_REMOTE_ID);
        return name.size() > len && name.compare(0, len, UNKNOWN_REMOTE_ID) == 0 && name[len] == ':';
    }

    /// Undo AttachInvoker(). A ProcessIncoming() already past the lookup keeps
    /// the owner alive until its call returns.
    void DetachInvoker(dmq::DelegateRemoteId remoteId) {
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        m_channels.erase(remoteId);
        m_channelTypes.erase(remoteId);
    }

    /// Get the remote ID for a topic.
    bool GetRemoteId(const dmq::xstring& topic, dmq::DelegateRemoteId& remoteId) {
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        auto it = m_topicToRemoteId.find(topic);
        if (it != m_topicToRemoteId.end()) {
            remoteId = it->second;
            return true;
        }
        return false;
    }

    /// Get the topic name for a remote ID (error path only — linear scan is fine).
    bool GetTopicName(dmq::DelegateRemoteId remoteId, dmq::xstring& topic) {
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        for (auto& [t, id] : m_topicToRemoteId) {
            if (id == remoteId) { topic = t; return true; }
        }
        return false;
    }

    template <typename T>
    void AttachErrorHandler(dmq::RemoteChannel<void(T)>* channel) {
        // Weakly for the nodes' participants (detail::MakeNodeParticipant()):
        // a send queued on the node's thread (AsyncSend()) holds the channel,
        // not this, and its error must not reach a participant the node has
        // destroyed. Others keep a raw this, as before: an application may
        // give DataBus a non-owning shared_ptr to a participant it keeps
        // alive, and once DataBus dropped that, a weak binding would lose
        // every error.
        std::shared_ptr<Participant> self;
        if (m_ownedByNode)
            self = weak_from_this().lock();
        if (self) {
            channel->SetErrorHandler(dmq::DelegateMemberSp<Participant,
                void(dmq::DelegateRemoteId, dmq::DelegateError, dmq::DelegateErrorAux)>(
                    std::move(self), &Participant::OnChannelError));
        } else {
            channel->SetErrorHandler(dmq::MakeDelegate(this, &Participant::OnChannelError));
        }
    }

    /// A channel and the owner of the serializer it was made with, in one
    /// allocation. The owner is declared first, so it outlives the channel; a
    /// send queued on the send thread (AsyncSend()) holds the box, and with it
    /// the serializer, through the channel's aliasing shared_ptr.
    template <typename T>
    struct ChannelBox {
        XALLOCATOR
        std::shared_ptr<void> serializerOwner;     // empty: the caller owns the serializer
        dmq::RemoteChannel<void(T)> channel;

        ChannelBox(dmq::transport::ITransport& transport, dmq::ISerializer<void(T)>& serializer,
                   const std::shared_ptr<void>& owner)
            : serializerOwner(owner), channel(transport, serializer) {}
    };

    // Type-instantiated but non-templated-TYPE deleter: &DeleteChannelBox<T> decays
    // to the same void(*)(void*) regardless of T, so the shared_ptr<void> control block
    // built from it in GetOrCreateChannelLocked below is not templated on T either.
    template <typename T>
    static void DeleteChannelBox(void* p) {
        delete static_cast<ChannelBox<T>*>(p);
    }

    /// The name errors on `id` report. Caller holds m_mutex.
    /// - the topic: mapped by AddRemoteTopic(), or named by NameIncomingTopic();
    /// - "RemoteId:<id>": a channel with no topic name (RegisterHandler() alone);
    /// - "UnknownRemoteId:<id>": no channel. The ID came from the network.
    /// @param[out] known If not nullptr, false only for the last case: those
    /// share one latch entry (FireErrorSignal()).
    dmq::xstring TopicForRemoteIdLocked(dmq::DelegateRemoteId id, bool* known = nullptr) const {
        if (known != nullptr) *known = true;
        for (auto& [t, rid] : m_topicToRemoteId) {
            if (rid == id) return t;
        }
        auto named = m_incomingTopics.find(id);
        if (named != m_incomingTopics.end())
            return named->second;
        const bool hasChannel = m_channels.find(id) != m_channels.end();
        if (known != nullptr) *known = hasChannel;
        // snprintf, not a stringstream: no iostreams in the library (and
        // under DMQ_ALLOCATOR, xstring and std::string differ, so
        // std::to_string concatenation wouldn't compile)
        char name[32];
        if (hasChannel)
            snprintf(name, sizeof(name), "RemoteId:%u", static_cast<unsigned>(id));
        else
            snprintf(name, sizeof(name), "%s:%u", UNKNOWN_REMOTE_ID, static_cast<unsigned>(id));
        return dmq::xstring(name);
    }

    /// An error this participant found itself: the global hook
    /// (dmq::ReportError, every time) and SubscribeError (latched), both with
    /// the same topic name. `topic` when the caller knows it, else looked up.
    /// Not a template, so the type-mismatch sites add no code per T.
    void ReportChannelError(dmq::DelegateRemoteId id, dmq::DelegateError error, int aux,
                            uint16_t seq = 0, const dmq::xstring* topic = nullptr) {
        dmq::xstring name;
        bool known = true;
        if (topic != nullptr) {
            name = *topic;
        } else {
            dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            name = TopicForRemoteIdLocked(id, &known);
        }
        dmq::ReportError(dmq::ErrorSource::DATABUS, static_cast<int>(error), aux, id, seq, name.c_str());
        FireErrorSignal(name, error, known);
    }

    /// RemoteChannel's error handler (the remote layer reports to the global
    /// hook itself, so only the signal here).
    void OnChannelError(dmq::DelegateRemoteId id, dmq::DelegateError error, dmq::DelegateErrorAux) {
        if (error == dmq::DelegateError::SUCCESS) return;
        dmq::xstring topic;
        bool known = true;
        {
            dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            topic = TopicForRemoteIdLocked(id, &known);
        }
        FireErrorSignal(topic, error, known);
    }

    /// SubscribeError, latched per topic and error unless continuous errors are on.
    /// @param knownTopic false: `topic` names a remote ID with no topic
    /// ("UnknownRemoteId:<id>"). Those share one latch entry: the IDs come
    /// from the network, so one entry each would let a sender grow the table
    /// without bound. The first is reported, later ones only through the
    /// global hook (dmq::ReportError, every time).
    void FireErrorSignal(const dmq::xstring& topic, dmq::DelegateError error, bool knownTopic = true) {
        bool shouldFire = false;
        {
            dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            if (m_continuousErrors.load()) {
                shouldFire = true;      // not latched: nothing to remember
            } else {
                const uint16_t bit = uint16_t(1u << static_cast<int>(error));
                auto& bits = m_reportedErrors[knownTopic ? topic : dmq::xstring(UNKNOWN_REMOTE_ID)];
                if (!(bits & bit)) {
                    bits |= bit;
                    shouldFire = true;
                }
            }
        }
        if (shouldFire)
            m_errorSignal(topic, error);
    }

    void ResetErrors() {
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        m_reportedErrors.clear();
    }

    struct ChannelInvoker {
        std::shared_ptr<void> channel;              // owns the ChannelBox (aliasing)
        dmq::IRemoteInvoker* invoker = nullptr;
        const void* serializer = nullptr;           // the serializer the channel uses
        bool hasHandler = false;                    // receives: never replaced by a publish
    };

    /// remoteId's channel, created on first use.
    /// @param serializerOwner Non-empty from a publish through DataBus: a
    /// send-only channel made with another serializer is replaced by one with
    /// this serializer (see DispatchIfInterested()).
    template <typename T>
    std::shared_ptr<dmq::RemoteChannel<void(T)>> GetOrCreateChannelLocked(dmq::DelegateRemoteId remoteId, dmq::ISerializer<void(T)>& serializer, bool& outTypeMismatch,
                                                                          const std::shared_ptr<void>& serializerOwner = nullptr) {
        outTypeMismatch = false;

        auto it = m_channels.find(remoteId);
        if (it != m_channels.end()) {
            // Type safety: catch remoteId reused with a different T
            auto itType = m_channelTypes.find(remoteId);
            if (itType != m_channelTypes.end()) {
                if (itType->second != dmq::TypeKeyOf<T>()) {
                    outTypeMismatch = true;
                    return nullptr;
                }
            }
            const bool replace = serializerOwner && !it->second.hasHandler &&
                                 it->second.serializer != static_cast<const void*>(&serializer);
            if (!replace)
                return std::static_pointer_cast<dmq::RemoteChannel<void(T)>>(it->second.channel);
            // A re-registered serializer: a new channel uses it. Sends already
            // queued keep the old box, and its serializer, alive until they run.
        }

        auto* box = new(std::nothrow) ChannelBox<T>(*m_transport, serializer, serializerOwner);
        if (box == nullptr)
            BAD_ALLOC();

        // Erase to void* BEFORE constructing the shared_ptr, so the control block's
        // deduced pointer type is void (non-templated) rather than
        // ChannelBox<T>* -- this is what lets the control block be shared
        // across every distinct T instead of duplicated per signature. The
        // channel pointer aliases it: one control block owns the whole box.
        // Built before anything else can throw, so the box is never leaked.
        std::shared_ptr<void> boxVoid(static_cast<void*>(box), &DeleteChannelBox<T>, ::dmq::stl_allocator<void>());
        std::shared_ptr<void> channelVoid(boxVoid, static_cast<void*>(&box->channel));

        // Establish the remote ID for sending via operator().
        box->channel.SetRemoteId(remoteId);

        // Ensure error handler is attached to the new channel
        AttachErrorHandler(&box->channel);

        m_channels[remoteId] = { channelVoid, box->channel.GetEndpoint(), &serializer, false };
        m_channelTypes.emplace(remoteId, dmq::TypeKeyOf<T>());

        return std::static_pointer_cast<dmq::RemoteChannel<void(T)>>(channelVoid);
    }

    dmq::transport::ITransport* m_transport;
    std::atomic<dmq::IThread*> m_sendThread{ nullptr };
    std::atomic<bool> m_sendStopped{ false };   // StopSending()
    dmq::RecursiveMutex m_sendMutex;            // held across an inline send
    dmq::Duration m_seqHistoryExpiry = dmq::SEQ_HISTORY_EXPIRY;
    std::atomic<bool> m_continuousErrors{ false };
    bool m_ownedByNode = false;                 // set once, before any channel: detail::MakeNodeParticipant()
    std::atomic<bool> m_stopping{ false };
    dmq::RecursiveMutex m_mutex;
    dmq::Mutex m_receiveMutex;                  // guards m_processing
    bool m_processing = false;                  // a ProcessIncoming() call in progress
    dmq::xmap<dmq::xstring, dmq::DelegateRemoteId> m_topicToRemoteId;
    dmq::xmap<dmq::DelegateRemoteId, ChannelInvoker> m_channels;
    dmq::xmap<dmq::DelegateRemoteId, dmq::TypeKey> m_channelTypes;
    dmq::xmap<dmq::DelegateRemoteId, dmq::xstring> m_incomingTopics;  // NameIncomingTopic()
    dmq::xmap<dmq::xstring, uint16_t> m_reportedErrors;
    dmq::Signal<void(const dmq::xstring&, dmq::DelegateError)> m_errorSignal;

    // --- Duplicate Filtering ---
    // Retries reuse the original sequence number, so a recently seen number from
    // the same sender and remote ID is a duplicate. Sequence numbers are per
    // sender, so history is kept per (sender node ID, remote ID); senders that
    // leave their node ID unset (0) share one history per remote ID.
    // Entries expire after m_seqHistoryExpiry, which covers the sender's whole
    // retry window: an older match is a restarted sender reusing the number,
    // not a retry.
    static uint32_t HistoryKey(uint8_t nodeId, dmq::DelegateRemoteId id) {
        return (static_cast<uint32_t>(nodeId) << 16) | id;
    }

    struct SeqHistory {
        static constexpr size_t SIZE = dmq::SEQ_HISTORY_SIZE;
        std::array<uint16_t, SIZE> buffer{};
        std::array<dmq::TimePoint, SIZE> received{};
        std::array<bool, SIZE> valid{};
        size_t head = 0;
        dmq::TimePoint lastHeard{};             // the newest message, duplicate or not

        SeqHistory() = default;

        bool is_duplicate(uint16_t seq, dmq::TimePoint now, dmq::Duration expiry) {
            lastHeard = now;
            for (size_t i = 0; i < SIZE; ++i) {
                if (valid[i] && buffer[i] == seq) {
                    if (now - received[i] < expiry)
                        return true;
                    // Expired: a new message reusing the number. Recorded at
                    // the head below, as the newest entry (refreshed in place it
                    // would keep its old position and be evicted first, and a
                    // retry of this message would pass); one slot per number.
                    valid[i] = false;
                    break;
                }
            }
            buffer[head] = seq;
            received[head] = now;
            valid[head] = true;
            head = (head + 1) % SIZE;
            return false;
        }
    };

    /// The history for `key`, added if new. The table holds at most
    /// dmq::SEQ_HISTORY_MAX_KEYS (DMQ_SEQ_HISTORY_MAX_KEYS) entries: the node ID
    /// comes from the network, so without a cap a sender varying it would grow
    /// the table with every message. When full, the least recently heard entry
    /// makes room. If it was heard within the expiry window, its retries are no
    /// longer caught: `evicted` is set for the caller to report. Caller holds m_mutex.
    SeqHistory& HistoryForLocked(uint32_t key, dmq::TimePoint now, bool& evicted) {
        auto found = m_history.find(key);
        if (found != m_history.end())
            return found->second;
        if (m_history.size() >= dmq::SEQ_HISTORY_MAX_KEYS) {
            auto oldest = m_history.begin();
            for (auto it = m_history.begin(); it != m_history.end(); ++it) {
                if (it->second.lastHeard < oldest->second.lastHeard)
                    oldest = it;
            }
            // An expired one holds nothing a retry could still match
            if (now - oldest->second.lastHeard < m_seqHistoryExpiry)
                evicted = true;
            m_history.erase(oldest);
        }
        return m_history[key];
    }

    dmq::xmap<uint32_t, SeqHistory> m_history;
    std::atomic<uint32_t> m_duplicatesDropped{ 0 };
};

namespace detail {
    /// A participant a NetworkNode or LinkNode owns through a shared_ptr: its
    /// channels' error handlers hold it weakly (Participant::AttachErrorHandler())
    struct NodeParticipant {
        static std::shared_ptr<Participant> Make(dmq::transport::ITransport& transport) {
            auto p = dmq::xmake_shared<Participant>(transport);
            p->m_ownedByNode = true;
            return p;
        }
    };

    inline std::shared_ptr<Participant> MakeNodeParticipant(dmq::transport::ITransport& transport) {
        return NodeParticipant::Make(transport);
    }
}

} // namespace dmq::databus


#endif // DMQ_PARTICIPANT_H
