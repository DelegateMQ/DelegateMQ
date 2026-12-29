#ifndef DMQ_NETWORK_NODE_H
#define DMQ_NETWORK_NODE_H

/// @file NetworkNode.h
/// @brief Generic multi-peer DataBus network node for any ITransport type.
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2025.
///
/// @details
/// NetworkNode wraps the full DataBus networking plumbing — transport setup,
/// Participant creation, reliability stacking, receive-loop thread — behind
/// a five-method API. A new user brings up a multi-process distributed DataBus
/// system by writing only a SetupNetwork() function:
///
/// @code
/// // In your node's System.cpp:
/// void System::SetupNetwork() {
///     m_network.Start("GUI", 5010);
///
///     m_network.Receive<HeartbeatMsg>(topics::SAFETY_HB, RID_SAFETY_HB, serHB);
///     m_network.Receive<FaultMsg>    (topics::FAULT,     RID_FAULT,      serFault);
///
///     m_network.AddPeer("Safety", "127.0.0.1", 5013);
///
///     m_network.Send<HeartbeatMsg>(topics::GUI_HB, RID_GUI_HB, serHB);
///     m_network.Send<FaultMsg>    (topics::FAULT,  RID_FAULT,  serFault,
///                                  dmq::databus::Reliability::RELIABLE);
/// }
/// // From here, use DataBus::Subscribe / DataBus::Publish normally.
/// @endcode
///
/// A node can run several links on its one DataBus, e.g. a NetworkNode to Ethernet
/// peers and a serial link to each MCU. Each link sends only the topics registered
/// on it with Send(). A received topic reaches this node's subscribers only, unless
/// it is received with Delivery::RELAY, which also forwards it out the other links
/// that Send() it. Each peer takes two DataBus participants (reliable and
/// unreliable) out of dmq::MAX_PARTICIPANTS, shared by all links in the process.
///
/// Topic ordering: Receive() and Send() may be called before or after Start() /
/// AddPeer() in any order. NetworkNode defers registration and applies it
/// retroactively when the participant is created.
///
/// @tparam Transport  Any ITransport-derived class with a nested Type enum
///                    providing Type::PUB (sender) and Type::SUB (receiver).
/// @tparam MaxPeers   Maximum remote peers (fixed allocation). Defaults to
///                    dmq::NETWORK_NODE_MAX_PEERS (DMQ_NETWORK_NODE_MAX_PEERS
///                    in delegatemqconfig.h).
/// @tparam MaxTopics  Maximum in- or out-topics each (fixed allocation). Defaults
///                    to dmq::NETWORK_NODE_MAX_TOPICS (DMQ_NETWORK_NODE_MAX_TOPICS
///                    in delegatemqconfig.h).

#include "DataBus.h"
#include "ServiceLink.h"
#include "delegate-mq/extras/util/TransportMonitor.h"
#include "delegate-mq/extras/util/RetryMonitor.h"
#include "delegate-mq/extras/util/ReliableTransport.h"
#include "delegate-mq/extras/util/Timer.h"
#include "delegate-mq/extras/util/TimerDelegate.h"
#include "delegate-mq/extras/util/TickSupervisor.h"
#include "delegate-mq/extras/util/Fault.h"
#include "delegate-mq/port/transport/common/TransportError.h"
#include "delegate-mq/delegate/DelegateAsyncWait.h"   // dmq::WAIT_INFINITE
#include <array>
#include <atomic>
#include <bitset>
#include <initializer_list>
#include <cstdio>
#include <cstring>
#include <memory>
#include <chrono>
#include <optional>
#include <type_traits>

// The OS thread implementation selected by the build configuration
#include "delegate-mq/port/os/OsThread.h"
#include "delegate-mq/port/os/common/HangGuard.h"

namespace dmq::databus {

/// Reliability tier for outgoing topics registered via NetworkNode::Send().
enum class Reliability {
    UNRELIABLE, ///< Raw transport send — no ACK, no retry.
    RELIABLE,   ///< Transport send with ACK and automatic retry (RetryMonitor stack).
};

/// Where an incoming topic registered via NetworkNode::Receive() is delivered.
enum class Delivery {
    LOCAL, ///< This node's subscribers only (DataBus::AddIncomingTopic). The default; can't loop.
    RELAY, ///< This node's subscribers, and forwarded out every link that Send()s the topic
           ///< (DataBus::AddRelayTopic). For gateway nodes. Wire the topic one way: Send() it
           ///< on the other link(s), not on the link it arrives on, or the originator gets
           ///< it back (a duplicate, not a loop, as long as it receives the topic LOCAL).
};

namespace detail {
/// Registers an incoming topic on a participant with the requested delivery.
/// Shared by NetworkNode and other links with the same Receive() API.
template <typename T>
void AddReceivedTopic(void* serializer, const dmq::xstring& topic, dmq::DelegateRemoteId remoteId,
                      Participant& participant, Delivery delivery)
{
    auto& ser = *static_cast<dmq::ISerializer<void(T)>*>(serializer);
    if (delivery == Delivery::RELAY)
        DataBus::AddRelayTopic<T>(topic, remoteId, participant, ser);
    else
        DataBus::AddIncomingTopic<T>(topic, remoteId, participant, ser);
}
} // namespace detail

namespace detail {
/// True if a transport reports its peer connection (the TCP transports).
template <typename T, typename = void>
struct HasIsConnected : std::false_type {};

template <typename T>
struct HasIsConnected<T, std::void_t<decltype(std::declval<T&>().IsConnected())>> : std::true_type {};

/// A heartbeat interval or timeout in milliseconds, at most INT32_MAX / 2
/// (about 12.4 days). Ages are compared as int32_t differences of 32-bit
/// counts, which stop growing at INT32_MAX: a timeout near it would never
/// expire, and 3 x a long interval would wrap.
inline uint32_t ClampHeartbeatMs(long long ms)
{
    constexpr long long MAX_MS = 0x3FFFFFFF;
    return (ms <= 0) ? 0u : static_cast<uint32_t>((ms > MAX_MS) ? MAX_MS : ms);
}

/// Milliseconds as a 32-bit count (wrap-safe unsigned differences, no 64-bit atomics).
inline uint32_t LinkNowMs()
{
    return static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        dmq::Clock::now().time_since_epoch()).count());
}

/// @brief Sits between LinkNode's transport and its receive Participant.
/// @details Records when the last frame arrived (ACKs included), consumes
/// heartbeat frames, and while the transport reports itself disconnected turns
/// its receive errors into "no data": the link state reports that once,
/// instead of an ERR_TRANSPORT_RECEIVE on every poll. Not a template, so it
/// adds no code per LinkNode instantiation.
class LinkRxTap : public dmq::transport::ITransport
{
public:
    void Init(dmq::transport::ITransport* inner, bool (*isConnected)(void*), void* ctx)
    {
        m_inner = inner;
        m_isConnected = isConnected;
        m_ctx = ctx;
        ResetRx();
    }

    void ResetRx() { m_rxSeen.store(false, std::memory_order_relaxed); }
    bool RxSeen() const { return m_rxSeen.load(std::memory_order_acquire); }
    uint32_t LastRxMs() const { return m_lastRxMs.load(std::memory_order_acquire); }

    int Send(const dmq::ByteWriter& os, const dmq::transport::DmqHeader& header) override
    {
        return m_inner ? m_inner->Send(os, header) : -1;
    }

    int Receive(dmq::ByteReader& is, dmq::transport::DmqHeader& header) override
    {
        if (!m_inner) {
            return -1;
        }
        // Before as well as after: a call that started on a dropped connection
        // can return its error after a reconnect has completed
        const bool connectedBefore = !m_isConnected || m_isConnected(m_ctx);
        const int rc = m_inner->Receive(is, header);
        if (rc == 0) {
            m_lastRxMs.store(LinkNowMs(), std::memory_order_release);
            m_rxSeen.store(true, std::memory_order_release);
            if (header.GetId() == LINK_HEARTBEAT_REMOTE_ID) {
                // Consumed: the Participant ignores ACK-id frames
                header = dmq::transport::DmqHeader(dmq::ACK_REMOTE_ID, header.GetSeqNum());
                is.assign(nullptr, 0);
            }
            return 0;
        }
        if (rc < 0 && m_isConnected && (!connectedBefore || !m_isConnected(m_ctx))) {
            return RECEIVE_NO_DATA;   // known down: reported by OnLinkStateChanged
        }
        return rc;
    }

    /// DelegateRemoteId of LinkNode heartbeat frames (empty payload)
    static constexpr dmq::DelegateRemoteId LINK_HEARTBEAT_REMOTE_ID = 0xFFFA;

private:
    dmq::transport::ITransport* m_inner = nullptr;
    bool (*m_isConnected)(void*) = nullptr;
    void* m_ctx = nullptr;
    std::atomic<uint32_t> m_lastRxMs{ 0 };
    std::atomic<bool> m_rxSeen{ false };
};

/// Log and report RELIABLE messages a node discarded (stop, peer removal):
/// ReliabilityError::DISCARDED, aux = the larger of the two counts.
/// Shared by NetworkNode and LinkNode so both report it the same way.
/// A heartbeat send started failing (`RELIABILITY/HEARTBEAT_FAILED`): logged
/// and reported once per failing stretch, outside the node's lock.
inline void ReportHeartbeatFailed(const char* tag, const char* peerName, int rc)
{
    DMQ_LOG_WRN(tag, "[%s] heartbeat send failed (%d)", peerName ? peerName : "", rc);
    dmq::ReportError(dmq::ErrorSource::RELIABILITY,
                     static_cast<int>(dmq::ReliabilityError::HEARTBEAT_FAILED),
                     rc, 0, 0, (peerName && *peerName) ? peerName : nullptr);
}

inline void ReportDiscardedReliable(const char* tag, const char* peerName,
                                    size_t retries, size_t pending, const char* reason)
{
    const size_t dropped = (retries > pending) ? retries : pending;
    DMQ_LOG_WRN(tag, "[%s] discarded %lu pending retry / %lu unacked message(s) on %s",
                peerName ? peerName : "",
                static_cast<unsigned long>(retries),
                static_cast<unsigned long>(pending),
                reason);
    dmq::ReportError(dmq::ErrorSource::RELIABILITY,
                     static_cast<int>(dmq::ReliabilityError::DISCARDED),
                     static_cast<int>(dropped), 0, 0,
                     (peerName && *peerName) ? peerName : nullptr);
}
} // namespace detail

/// DelegateRemoteId reserved for LinkNode / NetworkNode heartbeats (SetHeartbeat())
inline constexpr dmq::DelegateRemoteId LINK_HEARTBEAT_REMOTE_ID = detail::LinkRxTap::LINK_HEARTBEAT_REMOTE_ID;

/// @brief Generic multi-peer DataBus network node.
///
/// All member functions are safe to call before Start() or AddPeer(); registrations
/// are stored and applied when the relevant participant is created.
template <typename Transport,
          size_t MaxPeers  = dmq::NETWORK_NODE_MAX_PEERS,
          size_t MaxTopics = dmq::NETWORK_NODE_MAX_TOPICS>
class NetworkNode {
    using TransportMonitor  = dmq::util::TransportMonitor;
    using RetryMonitor      = dmq::util::RetryMonitor;
    using ReliableTransport = dmq::util::ReliableTransport;

public:
    /// Fired when a peer's unacked-message cap is exceeded (TransportMonitor::OnCapExceeded).
    /// Subscribers receive: (peerName, count).
    dmq::Signal<void(const dmq::xstring&, size_t)> OnPeerCapExceeded;

    /// Fired when TransportMonitor::Process() can't drain a peer's expired entries
    /// fast enough in one pass. Subscribers receive: (peerName, remaining).
    dmq::Signal<void(const dmq::xstring&, size_t)> OnPeerPendingExceeded;

    /// Fired when a RELIABLE message to a peer exhausts its retry budget without
    /// being ACKed — the message is now permanently abandoned.
    /// Subscribers receive: (peerName, remoteId, seqNum).
    dmq::Signal<void(const dmq::xstring&, dmq::DelegateRemoteId, uint16_t)> OnDeliveryFailed;

    /// Fired on every per-attempt send status for a RELIABLE message to a peer
    /// (TransportMonitor::OnSendStatus): SUCCESS when an ACK arrives, or TIMEOUT
    /// on each retry attempt before the budget is exhausted. A message may report
    /// TIMEOUT several times while still being retried before either succeeding
    /// or finally firing OnDeliveryFailed once -- see OnDeliveryFailed for the
    /// permanent-abandonment signal this is deliberately kept separate from.
    /// Subscribers receive: (peerName, remoteId, seqNum, status).
    dmq::Signal<void(const dmq::xstring&, dmq::DelegateRemoteId, uint16_t, TransportMonitor::Status)> OnPeerSendStatus;

    /// Fired when a received message is dropped as a duplicate (Participant::OnDuplicateDropped):
    /// a retry of one already delivered, or a restarted sender reusing a sequence number
    /// within the duplicate-history window. Called on the receive thread outside NetworkNode's lock.
    /// Subscribers receive: (remoteId, seqNum, senderNodeId).
    dmq::Signal<void(dmq::DelegateRemoteId, uint16_t, uint8_t)> OnDuplicateDropped;

    NetworkNode()  = default;
    ~NetworkNode() { Stop(); }

    NetworkNode(const NetworkNode&)            = delete;
    NetworkNode& operator=(const NetworkNode&) = delete;

    /// Fired on this node's thread when a peer goes up or down: (peerName, up).
    /// Needs SetHeartbeat(). Also fired with `false` by Stop() for peers that
    /// were up (not by RemovePeer()).
    dmq::Signal<void(const dmq::xstring&, bool)> OnPeerStateChanged;

    /// @brief Send each peer a heartbeat every `interval`, and treat a peer as
    ///        down when it has acknowledged nothing for `timeout`.
    /// @details UDP has no connection: a pulled cable, a powered-off board or a
    ///          lost Wi-Fi association looks like silence. Each peer's transport
    ///          ACKs the heartbeat to the socket this node sends that peer from,
    ///          so ACKs tell the peers apart (ACKs of RELIABLE messages count too).
    ///          Heartbeats are empty frames with `LINK_HEARTBEAT_REMOTE_ID`
    ///          (0xFFFA), numbered from the shared Dispatcher sequence. A peer
    ///          that is a NetworkNode or LinkNode drops them; any other peer
    ///          still ACKs them but reports ERR_NO_DISPATCHER. Checked on this
    ///          node's thread every tick (Start()'s `tickPeriod`).
    /// @param interval Zero turns heartbeats and peer states off (the default):
    ///                 IsPeerUp() returns false at once, and on its next tick
    ///                 the node fires OnPeerStateChanged(false) for each peer
    ///                 that was up.
    /// @param timeout  Zero means 3 x interval. Both are capped at about
    ///                 12.4 days (INT32_MAX / 2 milliseconds).
    void SetHeartbeat(dmq::Duration interval, dmq::Duration timeout = dmq::Duration::zero())
    {
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        const auto ivMs = std::chrono::duration_cast<std::chrono::milliseconds>(interval).count();
        const auto toMs = std::chrono::duration_cast<std::chrono::milliseconds>(timeout).count();
        m_hbIntervalMs = detail::ClampHeartbeatMs(ivMs);
        // Off: no timeout either (a peer taken down then is logged "heartbeats off")
        m_hbTimeoutMs = (m_hbIntervalMs == 0u) ? 0u
                      : detail::ClampHeartbeatMs((toMs > 0) ? static_cast<long long>(toMs) : 3LL * m_hbIntervalMs);
        m_lastHbSentMs = detail::LinkNowMs() - m_hbIntervalMs;   // first heartbeat at once
    }

    /// @brief True while the named peer is up (see OnPeerStateChanged).
    ///        False for an unknown peer, and always without SetHeartbeat().
    bool IsPeerUp(const char* name) const
    {
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        if (m_hbIntervalMs == 0u)
            return false;   // heartbeats off: the next tick reports any peer still up as down
        for (const auto& p : m_peers)
            if (p.active && name && std::strcmp(p.name, name) == 0)
                return p.up;
        return false;
    }

    /// @brief Run this node's thread (it receives, and sends to every peer) only
    ///        on the cores in coreMask, as dmq::os::Thread::SetCoreAffinity():
    ///        bit 0 = core 0, bit 1 = core 1, ... 0 (the default) = any core.
    ///        On the ESP32-S3, e.g. pin it to core 0 with ESP-IDF's Wi-Fi and
    ///        TCP/IP tasks, and the application's threads to core 1.
    /// @note Call before Start(): the thread's core is fixed when it is created.
    void SetCoreAffinity(uint32_t coreMask)
    {
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        DMQ_ASSERT_TRUE(!m_running);
        m_coreMask = coreMask;
    }

    /// @brief The mask given to SetCoreAffinity() (0 = any core).
    uint32_t GetCoreAffinity() const
    {
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        return m_coreMask;
    }

    /// @brief This node's thread (it receives, and sends to every peer), e.g. to
    ///        register it with dmq::util::ThreadMonitor; nullptr before Start().
    /// @note The thread lives until the node is destroyed: Start() again after
    ///       Stop() makes a new one.
    dmq::os::Thread* GetThread()
    {
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        return m_thread ? &*m_thread : nullptr;
    }

    /// @brief Request/reply on this node's link (see ServiceLink.h): register
    /// services, serve them, and send requests to peers by node ID. Requests and
    /// replies go out reliable; this node's thread receives them and runs the
    /// timeout sweep. Set up before or after Start(), as topics are. Requests
    /// work from Start() to Stop(); Stop() cancels the ones in flight.
    ServiceLink& Services() { return m_services; }

    /// @brief Open the inbound transport and start the receive thread.
    ///
    /// @param nodeName    Human-readable name used for thread naming and logging.
    /// @param listenPort  Port this node receives all incoming traffic on.
    /// @param watchdog    Watchdog timeout for the receive thread (0 = disabled;
    ///                    negative faults, see Thread::CreateThread()).
    ///                    Default DMQ_NETWORK_NODE_WATCHDOG_MS.
    /// @param tickPeriod  Interval between receive-loop polls. Default
    ///                    DMQ_NETWORK_NODE_TICK_PERIOD_MS.
    /// @return true on success; false if the receive thread or the receive
    ///         port could not be opened, or the port refused the 1 ms receive
    ///         timeout the receive loop polls with (logged; nothing is left
    ///         running). False too while Start() or Stop() is running on
    ///         another thread.
    /// @note The node does nothing unless the application calls
    ///       dmq::util::Timer::ProcessTimers(): the receive loop, ACKs and retries
    ///       run on a Timer tick. When the tick stops arriving for
    ///       DMQ_TIMER_STALL_TIMEOUT, the node reports TIMER/NOT_DRIVEN (see
    ///       TickSupervisor.h).
    bool Start(const char* nodeName,
               uint16_t listenPort,
               dmq::Duration watchdog   = std::chrono::milliseconds(dmq::NETWORK_NODE_WATCHDOG_MS),
               dmq::Duration tickPeriod = std::chrono::milliseconds(dmq::NETWORK_NODE_TICK_PERIOD_MS))
    {
        if (nodeName == nullptr)
            nodeName = "Node";

        // Ends the Start() claim on every path, an exception included: closes
        // a receive port left open by a failed start (no thread receives on
        // it yet), then clears m_startingInProgress
        struct StartExit {
            NetworkNode& node;
            bool claimed = false;
            bool portOpen = false;
            bool started = false;
            ~StartExit() {
                if (!claimed) return;
                if (portOpen && !started)
                    node.m_recvTransport.Close();
                dmq::LockGuard<dmq::RecursiveMutex> lock(node.m_mutex);
                node.m_startingInProgress = false;
                node.m_starter = 0;
            }
        };

        StartFailure failure = StartFailure::NONE;
        std::array<RouteMiss, MaxPeers> noRoute{};
        size_t noRouteCount = 0;
        {
            StartExit startExit{ *this };
            {
                dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
                if (m_running) return true;
                // Stop() runs most of its teardown with m_mutex released: starting
                // in the middle of it would reuse what it is still closing
                if (m_stoppingInProgress) {
                    failure = StartFailure::STOPPING;
                } else if (m_startingInProgress) {
                    failure = StartFailure::STARTING;
                } else {
                    m_startingInProgress = true;
                    m_starter = dmq::ThisThread::CurrentKey();
                    startExit.claimed = true;
                }
            }

            if (failure == StartFailure::NONE) {
                // The receive port, with m_mutex released: opening a socket can
                // block, and a transport logs its own failures.
                // Listen on all interfaces so peers on other machines can reach this node.
                // (LinuxUdpTransport binds the address it's given; the other UDP ports
                // already bind INADDR_ANY for SUB and ignore it.)
                if (m_recvTransport.Create(Transport::Type::SUB, "0.0.0.0", listenPort) != 0) {
                    failure = StartFailure::PORT;
                } else {
                    startExit.portOpen = true;
                    if (!SetPollTimeout(m_recvTransport)) {
                        // Left at its default (2 s on lwIP and Zephyr), every idle poll
                        // would stall ACKs, retries, heartbeats and request timeouts
                        failure = StartFailure::RECV_TIMEOUT;
                    } else {
                        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
                        failure = StartLocked(nodeName, watchdog, tickPeriod, noRoute, noRouteCount);
                    }
                    startExit.started = (failure == StartFailure::NONE);
                }
            }
        }

        // Names a Send() lists that are no peer yet (a typo would send
        // nothing, silently); collected under m_mutex, logged below
        std::array<TargetName, MaxPeers> unmatched{};
        size_t unmatchedCount = 0;
        if (failure == StartFailure::NONE) {
            dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            for (size_t t = 0; t < m_targetCount; ++t) {
                bool found = false;
                for (const auto& node : m_peers)
                    found = found || (node.active && std::strcmp(node.name, m_targetNames[t].name) == 0);
                if (!found)
                    unmatched[unmatchedCount++] = m_targetNames[t];
            }
        }

        // Logged with m_mutex released
        for (size_t i = 0; i < noRouteCount; ++i)
            LogNoServiceRoute(noRoute[i].name);
        for (size_t i = 0; i < unmatchedCount; ++i)
            DMQ_LOG_WRN("NetworkNode", "[%s] Send() lists peer \"%s\", which isn't added (yet): nothing goes to it until AddPeer(\"%s\")",
                        nodeName, unmatched[i].name, unmatched[i].name);
        if (failure == StartFailure::PORT)
            DMQ_LOG_ERR("NetworkNode", "[%s] failed to open receive port %u", nodeName, static_cast<unsigned>(listenPort));
        else if (failure == StartFailure::RECV_TIMEOUT)
            DMQ_LOG_ERR("NetworkNode", "[%s] receive port %u refused its 1 ms receive timeout", nodeName, static_cast<unsigned>(listenPort));
        else if (failure == StartFailure::THREAD)
            DMQ_LOG_ERR("NetworkNode", "[%s] failed to create the receive thread", nodeName);
        else if (failure == StartFailure::STOPPING)
            DMQ_LOG_ERR("NetworkNode", "[%s] Start() while Stop() is still running on another thread", nodeName);
        else if (failure == StartFailure::STARTING)
            DMQ_LOG_ERR("NetworkNode", "[%s] Start() while Start() is still running on another thread", nodeName);
        return failure == StartFailure::NONE;
    }

private:
    enum class StartFailure { NONE, PORT, RECV_TIMEOUT, THREAD, STOPPING, STARTING };

    /// A peer that got no request/reply route, logged once m_mutex is released
    struct RouteMiss {
        char name[48] = {};   // RemoteNode::name
    };

    /// The receive loop polls the receive port with a 1 ms timeout. False if
    /// the transport refused it (lwIP and Zephyr return the result; the
    /// others can't refuse it).
    static bool SetPollTimeout(Transport& transport)
    {
        using Result = decltype(transport.SetRecvTimeout(std::chrono::milliseconds(1)));
        if constexpr (std::is_same_v<Result, bool>) {
            return transport.SetRecvTimeout(std::chrono::milliseconds(1));
        } else {
            transport.SetRecvTimeout(std::chrono::milliseconds(1));
            return true;
        }
    }

    /// The rest of Start(), under m_mutex, with the receive port open. A
    /// failure leaves nothing running (Start() closes the port). Peers that
    /// got no request/reply route are listed in noRoute, for Start() to log.
    StartFailure StartLocked(const char* nodeName, dmq::Duration watchdog, dmq::Duration tickPeriod,
                             std::array<RouteMiss, MaxPeers>& noRoute, size_t& noRouteCount)
    {
        char threadName[64];
        snprintf(threadName, sizeof(threadName), "%s_NetworkThread", nodeName);

        // The receive thread next, before anything else needs undoing. It runs
        // nothing until the receive timer below is connected.
        m_thread.emplace(
            threadName, dmq::NETWORK_NODE_QUEUE_SIZE, dmq::os::FullPolicy::FAULT, dmq::DEFAULT_DISPATCH_TIMEOUT);

        if (m_coreMask != 0)
            m_thread->SetCoreAffinity(m_coreMask);

        // Report a receive tick that stops arriving (no Timer::ProcessTimers())
        const dmq::Duration stallLimit = dmq::util::TickSupervisor::LimitFor(tickPeriod);
        m_tickSupervisor.Arm(stallLimit, nodeName);
        if (m_tickSupervisor.Enabled())
            m_thread->SetIdleHandler(dmq::MakeDelegate(&m_tickSupervisor, &dmq::util::TickSupervisor::Check),
                                     dmq::util::TickSupervisor::CheckInterval(stallLimit));

        // 0 = none; a negative timeout reaches CreateThread(), which faults on it
        std::optional<dmq::Duration> wd = (watchdog.count() != 0)
            ? std::optional<dmq::Duration>{watchdog}
            : std::nullopt;
        if (!m_thread->CreateThread(wd)) {
            m_thread.reset();
            return StartFailure::THREAD;
        }

        // Allow the SUB socket to send ACKs back to senders of RELIABLE messages.
        // The `else if (m_sendTransport)` gate in Receive() requires a non-null
        // m_sendTransport; using self means ACKs go out via sendto on this socket.
        m_recvTransport.SetSendTransport(&m_recvTransport);

        // Read through m_recvTap: it drops heartbeats before the Participant
        m_recvTap.Init(&m_recvTransport, nullptr, nullptr);
        m_recvParticipant = detail::MakeNodeParticipant(m_recvTap);
        m_stopping.store(false, std::memory_order_release);

        // Forward receive-side errors (bad frame, deserialization failure, unknown ID)
        // into DataBus::SubscribeError and relay duplicate drops to OnDuplicateDropped.
        m_recvErrorConn = DataBus::ForwardParticipantErrors(*m_recvParticipant);
        m_dupDroppedConn = m_recvParticipant->OnDuplicateDropped.Connect(
            dmq::MakeDelegate(this, &NetworkNode::OnRecvDuplicateDropped));

        // Request/reply on this node's link (Services()): requests and replies
        // arrive on the receive participant, and go out on each peer's
        // reliable transport, routed by the peer's node ID (AddPeer())
        m_services.Attach(*m_recvParticipant);
        for (auto& peer : m_peers) {
            if (!peer.active) continue;
            if (!m_services.TryAddRoute(peer.nodeId, peer.reliableTransport))
                std::memcpy(noRoute[noRouteCount++].name, peer.name, sizeof(peer.name));
            // A peer added before Start() sends on this node's thread from now
            // on, like one added after it (AddPeer())
            peer.reliableParticipant->SetSendThread(&*m_thread);
            peer.unreliableParticipant->SetSendThread(&*m_thread);
        }

        // Apply incoming topics registered before Start().
        for (size_t i = 0; i < m_inCount; ++i)
            m_inTopics[i].adder(m_inTopics[i].serializer,
                                m_inTopics[i].topic,
                                m_inTopics[i].remoteId,
                                *m_recvParticipant,
                                m_inTopics[i].delivery);

        m_running    = true;
        m_tickPeriod = tickPeriod;

        m_services.SetReceiveThread(&*m_thread);

        m_recvConn = m_recvTimer.OnExpired.Connect(
            dmq::util::MakeTimerDelegate(this, &NetworkNode::ReceiverThread, *m_thread));
        m_recvTimer.Start(tickPeriod);

        return StartFailure::NONE;
    }

public:
    /// @brief Stop all transports, exit the receive thread and remove every peer.
    /// @details Also removes peers added while the node isn't running (before
    ///          Start(), after a failed Start() or after Stop()): their
    ///          participants are registered with DataBus from AddPeer() on, and
    ///          must not outlive the node. A Stop() while another thread's
    ///          Stop() or Start() (or an AddPeer() opening its socket) is
    ///          running waits for it to finish, so a destructor that follows
    ///          can't free the node under it. One called from a handler that
    ///          Stop() itself runs, or on this node's thread, returns at once.
    /// @note The wait is bounded by DMQ_NODE_STOP_WAIT_TIMEOUT (5 s): a Stop()
    ///       in a handler on another thread that the first Stop() waits for
    ///       (an inline send's callback, a Services() handler or cancelled
    ///       request) would otherwise deadlock. It then logs, reports
    ///       RELIABILITY/STOP_WAIT_TIMEOUT and returns with the other
    ///       operation still running: destroying the node then is unsafe.
    /// @note Start() and AddPeer() return false until Stop() returns, also
    ///       from the OnPeerStateChanged(false) handlers Stop() fires.
    void Stop()
    {
        const uintptr_t self = dmq::ThisThread::CurrentKey();
        const dmq::TimePoint waitStart = dmq::Clock::now();

        // Ends the claim last, after the handlers below have run (an exception
        // included): a Stop() waiting on another thread returns only then, so
        // its caller can't destroy the node under this one
        struct StopExit {
            NetworkNode& node;
            bool claimed = false;
            ~StopExit() {
                if (!claimed) return;
                dmq::LockGuard<dmq::RecursiveMutex> lock(node.m_mutex);
                node.m_stoppingInProgress = false;   // Start() may run again
                node.m_stopper = 0;
            }
        } stopExit{ *this };

        // The peers' outbound participants: they stop sending before anything closes
        std::array<std::shared_ptr<Participant>, 2 * MaxPeers> outParts{};
        size_t outCount = 0;
        bool wasRunning = false;
        bool ownStart = false;
        for (;;) {
            {
                dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
                if (!m_stoppingInProgress && !m_startingInProgress && !AnyOpeningLocked()) {
                    if (!m_running && m_peerCount == 0 && !RemovalInFlightLocked(self))
                        return;   // nothing to undo
                    wasRunning = m_running;
                    m_running = false;
                    m_stoppingInProgress = true;
                    m_stopper = self;
                    m_stopping.store(true, std::memory_order_release);
                    if (m_recvParticipant)
                        m_recvParticipant->SetStopping(true);

                    m_recvTimer.Stop();
                    for (auto& node : m_peers) {
                        if (!node.active) continue;
                        outParts[outCount++] = node.reliableParticipant;
                        outParts[outCount++] = node.unreliableParticipant;
                    }
                    stopExit.claimed = true;
                    break;
                }
                // The other Stop() waits for this thread: it is the stopping
                // thread itself (a handler Stop() runs), this node's thread,
                // or a RemovePeer() it waits for
                if (m_stoppingInProgress && StopWaitsForLocked(self))
                    return;
                // This thread's own Start() or AddPeer() is in progress (Stop()
                // from a log handler it ran): waiting would wait for itself
                if ((m_startingInProgress && m_starter == self) || OpeningByLocked(self)) {
                    ownStart = true;
                    break;
                }
            }
            if (dmq::Clock::now() - waitStart >= dmq::NODE_STOP_WAIT_TIMEOUT)
                break;
            dmq::ThisThread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!stopExit.claimed) {
            // Logged and reported with m_mutex released
            const unsigned ms = static_cast<unsigned>(dmq::NODE_STOP_WAIT_TIMEOUT.count());
            if (ownStart)
                DMQ_LOG_ERR("NetworkNode", "Stop() inside this thread's own Start() or AddPeer(): not stopped");
            else
                DMQ_LOG_ERR("NetworkNode", "Stop() gave up after %u ms waiting for another thread's Stop(), Start() or AddPeer()", ms);
            dmq::ReportError(dmq::ErrorSource::RELIABILITY,
                             static_cast<int>(dmq::ReliabilityError::STOP_WAIT_TIMEOUT),
                             ownStart ? 0 : static_cast<int>(ms), 0, 0, nullptr);
            return;
        }

        // With no lock held (an inline send's callbacks may call this node): a
        // publish from now on sends nothing, so none is left on a transport
        // when the peers close below. Sends already queued on m_thread still
        // run, before ExitThread() returns.
        for (size_t i = 0; i < outCount; ++i)
            outParts[i]->StopSending();

        if (wasRunning) {
            // Close outside m_mutex: Close() waits for an in-flight Receive() on
            // m_thread (at most the 1 ms recv timeout), and ReceiverThread() runs
            // ProcessIncoming() outside m_mutex so callbacks cannot invert locks.
            m_recvTransport.Close();

            // Request/reply, with no lock held (it completes cancelled async
            // requests, whose callbacks may call this node): requests in flight
            // return CANCELLED, and once Detach() returns nothing sends on the
            // peers' transports, which close below. Services stay registered for
            // a later Start().
            m_services.Detach();
            m_services.ClearRoutes();

            // Exit the receive thread with no lock held. ReceiverThread() is dispatched
            // asynchronously via TimerDelegate, so a tick may already be queued on
            // m_thread when Stop() is called; ExitThread() blocks (join()) until the
            // thread's dispatch loop drains its queue, which includes running any
            // already-queued ReceiverThread() tick to completion. That tick acquires
            // m_mutex too, so holding it here while blocked in join() would deadlock.
            if (m_thread)
                m_thread->ExitThread();
        }

        // A RemovePeer() on another thread finishes first: past its first lock
        // it uses the slot (the slot's transport, which it closes) and this
        // node, which the application may destroy once Stop() returns. Its
        // drain of m_thread returns at once now that the thread has exited.
        // A RemovePeer() on m_thread finished before ExitThread() returned.
        // One on this thread is the caller (Stop() from a completion or error
        // handler it ran): it finishes after this returns. Bounded: faults
        // after dmq::HANG_TIMEOUT with no removal finishing (HangWait::IDLE_WAIT,
        // see HangGuard.h); with the thread gone, what is left of one is short.
        dmq::detail::HangDeadline deadline;
        for (;;) {
            uint32_t removals = 0;
            {
                dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
                for (const auto& node : m_peers)
                    if (node.removalOwner != 0 && node.removalOwner != self)
                        removals++;
                if (removals == 0)
                    break;
            }
            // Outside m_mutex: the error and log handlers may publish
            if (deadline.Expired(removals))
                DMQ_HUNG_WAIT("NetworkNode", dmq::HangWait::IDLE_WAIT);
            dmq::ThisThread::sleep_for(std::chrono::milliseconds(1));
        }

        // Disconnect only after ExitThread() above has drained m_thread's queue.
        // Neither m_recvTimer.Stop() nor Disconnect() stops a tick that's already
        // running, and a ProcessTimers() emit racing Stop() can still queue one.
        // Draining first guarantees no ReceiverThread() call on `this` is left
        // once Stop() returns, so the NetworkNode can be destroyed safely.
        m_recvConn.Disconnect();

        struct DroppedPeer {
            size_t retries = 0;
            size_t pending = 0;
            char name[sizeof(RemoteNode::name)] = {};
        };
        std::array<DroppedPeer, MaxPeers> droppedPeers{};
        size_t droppedPeerCount = 0;
        std::array<PeerStateEvent, MaxPeers> downEvents{};
        size_t downCount = 0;
        {
            dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            m_recvErrorConn.Disconnect();
            m_dupDroppedConn.Disconnect();
            m_recvParticipant.reset();
            for (size_t i = MaxPeers; i > 0; --i) {
                RemoteNode& node = m_peers[i - 1];
                if (!node.active && !node.deferredCleanup) continue;
                if (node.active && node.up) {
                    std::memcpy(downEvents[downCount].name, node.name, sizeof(node.name));
                    downEvents[downCount++].up = false;
                    node.up = false;
                }
                if (node.active) {
                    DataBus::RemoveParticipant(node.reliableParticipant);
                    DataBus::RemoveParticipant(node.unreliableParticipant);
                    if (node.reliableParticipant) node.reliableParticipant->SetSendThread(nullptr);
                    if (node.unreliableParticipant) node.unreliableParticipant->SetSendThread(nullptr);
                    node.reliableParticipant.reset();
                    node.unreliableParticipant.reset();
                    node.capConn.Disconnect();
                    node.pendingConn.Disconnect();
                    node.deliveryFailedConn.Disconnect();
                    node.sendStatusConn.Disconnect();
                }
                node.rawTransport.Close();
                const size_t droppedRetries = node.retryMonitor.Clear();
                const size_t droppedPending = node.transportMonitor.Clear();
                if (droppedRetries > 0 || droppedPending > 0) {
                    DroppedPeer& dp = droppedPeers[droppedPeerCount++];
                    dp.retries = droppedRetries;
                    dp.pending = droppedPending;
                    std::memcpy(dp.name, node.name, sizeof(dp.name));
                }
                node.active = false;
                node.removing = false;
                node.deferredCleanup = false;
                node.nodeId = 0;
                node.name[0] = '\0';
            }
            m_peerCount = 0;
        }
        for (size_t i = 0; i < droppedPeerCount; ++i)
            ReportDiscardedReliable(droppedPeers[i].name, droppedPeers[i].retries, droppedPeers[i].pending, "stop");
        for (size_t i = 0; i < downCount; ++i)
            OnPeerStateChanged(dmq::xstring(downEvents[i].name), false);
    }

    /// @brief Number of currently active remote peers.
    size_t GetPeerCount() const
    {
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        return m_peerCount;
    }

    /// @brief Add a remote peer.
    ///
    /// Outgoing topics already registered via Send() are applied immediately.
    /// May be called before or after Start(). Freed slots from RemovePeer()
    /// are reused automatically.
    ///
    /// @param name    Unique peer name (non-empty, for logging and RemovePeer(), up to 47 chars).
    /// @param addr    IP address of the peer.
    /// @param port    UDP port the peer listens on.
    /// @param nodeId  The peer's node ID (its DmqHeader::SetLocalNodeId()), for
    ///                request/reply (Services()): replies to its requests are
    ///                routed by it. 0: unknown; fine while it's the only such peer.
    /// @return true if the peer transport was created and added; false if arguments
    ///         are invalid (including a name over 47 chars), an active peer with the same name
    ///         or the same non-zero nodeId already exists (or is being added
    ///         on another thread), the only free slot is still being removed
    ///         or added by another thread, Stop() is running, or the transport
    ///         failed to open.
    ///         Faults (DMQ_ASSERT_TRUE) if all MaxPeers slots are active.
    bool AddPeer(const char* name, const char* addr, uint16_t port, uint8_t nodeId = 0)
    {
        if (!name || !*name || !addr)
            return false;

        char truncName[sizeof(RemoteNode::name)]{};
        size_t nameLen = std::strlen(name);
        if (nameLen >= sizeof(truncName)) {
            // Cut short, RemovePeer()/IsPeerUp() with the full name would
            // never match it, and two names alike up to the cut would clash
            DMQ_LOG_ERR("NetworkNode", "peer name longer than %u chars: %.20s...",
                        static_cast<unsigned>(sizeof(truncName) - 1), name);
            return false;
        }
        std::memcpy(truncName, name, nameLen);
        truncName[nameLen] = '\0';

        bool duplicate = false;
        bool duplicateNodeId = false;
        char otherName[sizeof(RemoteNode::name)]{};
        bool slotBusy = false;
        bool openFailed = false;
        bool noRoute = false;
        bool stopping = false;
        RemoteNode* slot = nullptr;   // set only once reserved

        // Frees the reservation if the socket's Create() throws (exceptions
        // builds): a slot left `opening` would hold up every later Stop()
        struct OpeningExit {
            NetworkNode& node;
            RemoteNode* slot = nullptr;
            ~OpeningExit() {
                if (slot == nullptr) return;
                dmq::LockGuard<dmq::RecursiveMutex> lock(node.m_mutex);
                slot->opening = false;
                slot->openingOwner = 0;
                slot->name[0] = '\0';
                slot->nodeId = 0;
            }
        } openingExit{ *this };

        {
            dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            bool hasBusy = false;
            RemoteNode* freeSlot = nullptr;
            // Stop() is tearing the peers down: one added now would outlive it
            stopping = m_stoppingInProgress;
            for (auto& p : m_peers) {
                if (stopping) break;
                const bool taken = p.active || p.opening;
                if (taken && std::strcmp(p.name, truncName) == 0) {
                    duplicate = true;
                    break;
                }
                // Replies are routed by node ID: a second peer with the same
                // one would take the first one's service route
                if (taken && nodeId != 0 && p.nodeId == nodeId) {
                    duplicateNodeId = true;
                    std::memcpy(otherName, p.name, sizeof(otherName));
                    break;
                }
                if (p.removing || p.opening) {
                    hasBusy = true;
                } else if (!p.active && freeSlot == nullptr) {
                    freeSlot = &p;
                }
            }

            if (!stopping && !duplicate && !duplicateNodeId) {
                if (freeSlot == nullptr) {
                    if (!hasBusy) {
                        DMQ_ASSERT_TRUE(freeSlot != nullptr);
                    }
                    slotBusy = true;
                } else {
                    // Reserved while its socket opens with m_mutex released
                    slot = freeSlot;
                    std::memcpy(slot->name, truncName, sizeof(slot->name));
                    slot->nodeId = nodeId;
                    slot->opening = true;
                    slot->openingOwner = dmq::ThisThread::CurrentKey();
                    openingExit.slot = slot;
                }
            }
        }

        // Opened with m_mutex released: opening a socket can block, and a
        // transport logs its own failures
        if (slot != nullptr && slot->rawTransport.Create(Transport::Type::PUB, addr, port) != 0)
            openFailed = true;

        if (slot != nullptr) {
            dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            {
                RemoteNode& node = *slot;
                node.opening = false;
                node.openingOwner = 0;
                openingExit.slot = nullptr;   // ended here
                if (openFailed) {
                    node.name[0] = '\0';
                    node.nodeId = 0;
                } else {
                    // Clear any leftover reliability state before wiring a reused slot.
                    (void)node.retryMonitor.Clear();
                    (void)node.transportMonitor.Clear();
                    node.transportMonitor.SetName(truncName);
                    node.retryMonitor.SetName(truncName);

                    // Wire the transport monitor so incoming ACKs call
                    // TransportMonitor::Remove(seqNum) (RetryMonitor calls Add()
                    // itself before each send). Without this,
                    // m_pending stays empty, Process() never fires timeouts, and RetryMonitor
                    // entries are never erased.
                    node.rawTransport.SetTransportMonitor(&node.transportMonitor);

                    // Allow Receive() to be called on the PUB socket so ReceiverThread can drain
                    // ACKs. Remote peers send ACKs to our PUB socket's OS-assigned ephemeral port
                    // (the source address they saw when the message arrived), not to our SUB listen
                    // port. Without this, Remove() is never called and m_pending fills to cap.
                    node.rawTransport.SetRecvTransport(&node.rawTransport);

                    // Two-phase init: wire the reliability stack using stable member addresses.
                    // RemoteNode is stored by value in std::array — elements never relocate.
                    node.retryMonitor.Init(node.rawTransport, node.transportMonitor);
                    node.reliableTransport.Init(node.rawTransport, node.retryMonitor);

                    node.hooks.owner = this;
                    node.hooks.name = truncName;
                    node.capConn = node.transportMonitor.OnCapExceeded.Connect(
                        dmq::MakeDelegate(&node.hooks, &PeerHooks::CapExceeded));
                    node.pendingConn = node.transportMonitor.OnPendingExceeded.Connect(
                        dmq::MakeDelegate(&node.hooks, &PeerHooks::PendingExceeded));
                    node.deliveryFailedConn = node.retryMonitor.OnDeliveryFailed.Connect(
                        dmq::MakeDelegate(&node.hooks, &PeerHooks::DeliveryFailed));
                    node.sendStatusConn = node.transportMonitor.OnSendStatus.Connect(
                        dmq::MakeDelegate(&node.hooks, &PeerHooks::SendStatus));

                    node.reliableParticipant   = detail::MakeNodeParticipant(node.reliableTransport);
                    node.unreliableParticipant = detail::MakeNodeParticipant(node.rawTransport);

                    // Only while running: before Start() (or after Stop()) the
                    // thread isn't running, and StartLocked() sets it
                    if (m_running && m_thread.has_value()) {
                        node.reliableParticipant->SetSendThread(&*m_thread);
                        node.unreliableParticipant->SetSendThread(&*m_thread);
                    }

                    DataBus::AddParticipant(node.reliableParticipant);
                    DataBus::AddParticipant(node.unreliableParticipant);

                    // Apply outgoing topics registered before this peer was added.
                    for (size_t i = 0; i < m_outCount; ++i)
                        ApplyOutgoingLocked(node, m_outTopics[i]);

                    node.up = false;
                    node.heard = false;
                    node.hbFailing = false;
                    node.ackRecvFailing = false;
                    node.active = true;
                    m_peerCount++;
                    // Greet the new peer at once: the interval's first
                    // heartbeat may have gone out before it was added
                    m_lastHbSentMs = detail::LinkNowMs() - m_hbIntervalMs;

                    if (m_running)
                        noRoute = !m_services.TryAddRoute(node.nodeId, node.reliableTransport);
                }
            }
        }

        if (noRoute)
            LogNoServiceRoute(truncName);

        if (stopping) {
            DMQ_LOG_WRN("NetworkNode", "cannot add peer '%s': Stop() is running", truncName);
            return false;
        }
        if (duplicate) {
            DMQ_LOG_WRN("NetworkNode", "peer '%s' already exists", truncName);
            return false;
        }
        if (duplicateNodeId) {
            DMQ_LOG_ERR("NetworkNode", "cannot add peer '%s': node ID %u is already peer '%s'",
                        truncName, static_cast<unsigned>(nodeId), otherName);
            return false;
        }
        if (slotBusy) {
            DMQ_LOG_WRN("NetworkNode", "cannot add peer '%s': the free slot is still being removed or added", truncName);
            return false;
        }
        if (openFailed) {
            DMQ_LOG_ERR("NetworkNode", "failed to connect to peer '%s' at %s:%u", truncName, addr, port);
            return false;
        }
        return true;
    }

    /// @brief Remove a remote peer by name, freeing its participants, service
    ///        route, reliability monitors, socket, and peer slot for reuse.
    /// @details Safe to call before or after Start(), and safe to call while
    ///          the node is actively publishing/receiving. Pending ServiceLink
    ///          requests to the removed peer complete immediately with
    ///          RequestStatus::NO_ROUTE. Any queued sends on this node's thread
    ///          drain before the socket is closed and the slot is released (when
    ///          called from the node's own thread, socket close and slot release
    ///          are deferred to a message posted behind queued sends; during that
    ///          window AddPeer() returns false if no other slot is free; the same
    ///          applies when called from OnDeliveryFailed/OnPeerCapExceeded
    ///          inside a Services() send). The remaining peers' request/reply
    ///          routes are rebuilt, so a peer that had none (a third node-0
    ///          peer, or DMQ_SERVICE_MAX_ROUTES full) gets one. Pending
    ///          retries/unacked entries for the removed peer are discarded, logged
    ///          via DMQ_LOG_WRN, and reported via dmq::ReportError()
    ///          (ReliabilityError::DISCARDED with aux = dropped count).
    /// @param name Peer name previously passed to AddPeer().
    /// @return true if a matching active peer was found and removed; false otherwise.
    bool RemovePeer(const char* name)
    {
        if (!name || !*name)
            return false;

        RemoteNode* peerPtr = nullptr;
        size_t peerIdx = MaxPeers;
        std::shared_ptr<Participant> reliablePart;
        std::shared_ptr<Participant> unreliablePart;
        dmq::IThread* sendThread = nullptr;
        bool wasRunning = false;
        bool onNodeThread = false;
        const uintptr_t removalKey = dmq::ThisThread::CurrentKey();
        std::array<ServiceLink::RouteSpec, MaxPeers> keepRoutes{};
        size_t keepCount = 0;
        {
            dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            for (size_t i = 0; i < MaxPeers; ++i) {
                auto& node = m_peers[i];
                if (node.active && std::strcmp(node.name, name) == 0) {
                    peerPtr = &node;
                    peerIdx = i;
                    node.active = false;
                    node.removing = true;
                    --m_peerCount;
                    node.capConn.Disconnect();
                    node.pendingConn.Disconnect();
                    node.deliveryFailedConn.Disconnect();
                    node.sendStatusConn.Disconnect();
                    reliablePart = std::move(node.reliableParticipant);
                    unreliablePart = std::move(node.unreliableParticipant);
                    node.nodeId = 0;
                    wasRunning = m_running;
                    // Stop() waits for this removal to finish, unless Stop()
                    // runs inside it (application code it calls) on this thread
                    node.removalOwner = removalKey;
                    if (m_thread.has_value()) {
                        onNodeThread = m_thread->IsCurrentThread();
                        if (m_running)
                            sendThread = &*m_thread;
                    }
                    break;
                }
            }
            // The remaining peers' routes (only while running: Stop() clears
            // them), re-added with the removal so the table matches the peers
            if (peerPtr && m_running) {
                for (auto& node : m_peers) {
                    if (!node.active) continue;
                    keepRoutes[keepCount].node = node.nodeId;
                    keepRoutes[keepCount].transport = &node.reliableTransport;
                    ++keepCount;
                }
            }
        }

        if (!peerPtr)
            return false;
        struct RemovalExit {
            NetworkNode& node;
            RemoteNode& peer;
            uintptr_t key;
            ~RemovalExit() {
                dmq::LockGuard<dmq::RecursiveMutex> lock(node.m_mutex);
                // Only this removal's mark: the slot may have been freed,
                // reused and marked by another thread's removal meanwhile
                if (peer.removalOwner == key)
                    peer.removalOwner = 0;
            }
        } removalExit{ *this, *peerPtr, removalKey };

        // Called from a send failure callback (OnDeliveryFailed,
        // OnPeerCapExceeded) inside a ServiceLink send: that send is still on
        // the stack, in this peer's transport. Defer closing it, as on m_thread.
        const bool inServiceSend = m_services.IsSendingOnThisThread();

        // Publishes racing the removal send nothing from here on (with no lock
        // held: this waits for an inline send, whose callbacks may call this node)
        reliablePart->StopSending();
        unreliablePart->StopSending();

        // Unregister outside m_mutex to avoid lock inversion with DataBus / ServiceLink.
        // RemoveRouteKeeping() also completes any in-flight ServiceLink requests to this peer with NO_ROUTE.
        DataBus::RemoveParticipant(reliablePart);
        DataBus::RemoveParticipant(unreliablePart);
        m_services.RemoveRouteKeeping(peerPtr->reliableTransport, keepRoutes.data(), keepCount);

        if (onNodeThread || inServiceSend) {
            // Running on m_thread itself: queued Participant::Send calls for this peer
            // may still sit behind the current message. Keep the slot in `removing`
            // and defer Close()/Clear()/slot release behind them on m_thread (or to
            // Stop() if the thread is already exiting).
            {
                dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
                peerPtr->deferredCleanup = true;
            }
            if (wasRunning && sendThread != nullptr) {
                dmq::MakeDelegate(this, &NetworkNode::FinishDeferredPeerRemoval, *sendThread)
                    .AsyncInvoke(peerIdx, std::move(reliablePart), std::move(unreliablePart));
            }
            return true;
        }

        // Drain any Participant::Send already queued on m_thread BEFORE closing the
        // socket, clearing monitors, and returning the slot to the free pool.
        if (wasRunning && sendThread != nullptr) {
            (void)dmq::MakeDelegate(+[] {}, *sendThread, dmq::WAIT_INFINITE).AsyncInvoke();
        }

        FinalizePeerRemoval(peerIdx, std::move(reliablePart), std::move(unreliablePart));
        return true;
    }

    /// @brief Register a topic this node publishes to all peers.
    ///
    /// Registers the serializer with DataBus and maps the topic to the correct
    /// reliability-tier participant on every existing and future peer.
    ///
    /// @param topic      DataBus topic string.
    /// @param remoteId   Wire ID embedded in the serialized frame.
    /// @param serializer Serializer instance for type T.
    /// @param rel        Reliability tier (default UNRELIABLE).
    template <typename T>
    void Send(const dmq::xstring& topic,
              dmq::DelegateRemoteId remoteId,
              dmq::ISerializer<void(T)>& serializer,
              Reliability rel = Reliability::UNRELIABLE)
    {
        SendImpl<T>(topic, remoteId, serializer, rel, nullptr);
    }

    /// @brief Register a topic this node publishes to the named peers only.
    ///
    /// As Send() above, but the topic is mapped onto a peer only if its
    /// AddPeer() name is in `peers`: one already added, or one added later
    /// (also after a RemovePeer() under the same name). Other peers never
    /// receive it, so a peer that doesn't Receive() the topic isn't sent
    /// frames it would report as ERR_NO_DISPATCHER. A topic received with
    /// Delivery::RELAY is forwarded to these peers only, too.
    ///
    /// @code
    /// m_network.Send<StatusMsg>(topics::STATUS, RID_STATUS, serStatus,
    ///                           Reliability::UNRELIABLE, {"GUI"});
    /// @endcode
    ///
    /// @param topic      DataBus topic string.
    /// @param remoteId   Wire ID embedded in the serialized frame.
    /// @param serializer Serializer instance for type T.
    /// @param rel        Reliability tier.
    /// @param peers      Peer names, as passed to AddPeer(). Faults if empty,
    ///                   if a name is null, empty or longer than 47 chars, or
    ///                   if the node's distinct target names would exceed
    ///                   MaxPeers.
    /// @note A name that matches no peer sends nothing and is not an error
    ///       here: the peer may be added later. Start() logs a warning for
    ///       each listed name that isn't a peer by then, so a typo shows.
    template <typename T>
    void Send(const dmq::xstring& topic,
              dmq::DelegateRemoteId remoteId,
              dmq::ISerializer<void(T)>& serializer,
              Reliability rel,
              std::initializer_list<const char*> peers)
    {
        DMQ_ASSERT_TRUE(peers.size() > 0);
        SendImpl<T>(topic, remoteId, serializer, rel, &peers);
    }

    /// @brief Register a topic this node receives from the network.
    ///
    /// Registers an incoming topic on the receive-side participant. May be called
    /// before or after Start(); applied immediately if Start() has already run.
    ///
    /// @param topic      DataBus topic string.
    /// @param remoteId   Wire ID embedded in the serialized frame.
    /// @param serializer Serializer instance for type T.
    /// @param delivery   LOCAL (default): this node's subscribers only. RELAY: also
    ///                   forwarded out every link that Send()s the topic, e.g. a
    ///                   gateway passing Ethernet commands on to a serial MCU. See Delivery.
    template <typename T>
    void Receive(const dmq::xstring& topic,
                 dmq::DelegateRemoteId remoteId,
                 dmq::ISerializer<void(T)>& serializer,
                 Delivery delivery = Delivery::LOCAL)
    {
        // Here, not later at AddPeer()/Start(): a reserved ID faults at the bad call
        DMQ_ASSERT_TRUE(!Participant::IsReservedRemoteId(remoteId));
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        DMQ_ASSERT_TRUE(m_inCount < MaxTopics);

        // Store a type-erased adder so it can be replayed when Start() creates the participant.
        m_inTopics[m_inCount++] = {
            topic, remoteId, static_cast<void*>(&serializer),
            &detail::AddReceivedTopic<T>, delivery
        };

        // Apply immediately if Start() has already run.
        if (m_recvParticipant)
            detail::AddReceivedTopic<T>(&serializer, topic, remoteId, *m_recvParticipant, delivery);
    }

private:
    // A peer got no request/reply route. Not a fault when the table is full
    // (DMQ_SERVICE_MAX_ROUTES < MaxPeers): an app may never use Services();
    // requests to that peer then fail with NO_ROUTE. Logged with m_mutex released.
    static void LogNoServiceRoute(const char* name)
    {
        DMQ_LOG_WRN("NetworkNode", "[%s] no request/reply route (DMQ_SERVICE_MAX_ROUTES full)", name);
    }

    // Under m_mutex: an AddPeer() is opening a slot's socket (Stop() waits for it)
    bool AnyOpeningLocked() const
    {
        for (const auto& node : m_peers)
            if (node.opening)
                return true;
        return false;
    }

    // Under m_mutex: this thread's AddPeer() is opening a slot's socket
    bool OpeningByLocked(uintptr_t self) const
    {
        for (const auto& node : m_peers)
            if (node.opening && node.openingOwner == self)
                return true;
        return false;
    }

    // Under m_mutex: another thread's RemovePeer() still uses a slot, or a
    // removal on m_thread left one for Stop() to clean up
    bool RemovalInFlightLocked(uintptr_t self) const
    {
        for (const auto& node : m_peers)
            if ((node.removalOwner != 0 && node.removalOwner != self) || node.deferredCleanup)
                return true;
        return false;
    }

    // Under m_mutex: true if a Stop() in progress waits for this thread, so a
    // second Stop() on it must not wait for that one. The stopping thread
    // itself (Stop() from a handler it runs), this node's thread (ExitThread()
    // joins it), or a thread whose RemovePeer() Stop() waits for.
    bool StopWaitsForLocked(uintptr_t self) const
    {
        if (m_stopper == self)
            return true;
        // GetCurrent(): a pointer compare, as for the stopper above
        if (m_thread.has_value() && dmq::ThisThread::GetCurrent() == static_cast<const dmq::IThread*>(&*m_thread))
            return true;
        for (const auto& node : m_peers)
            if (node.removalOwner == self)
                return true;
        return false;
    }

    void OnRecvDuplicateDropped(dmq::DelegateRemoteId id, uint16_t seq, uint8_t nodeId)
    {
        OnDuplicateDropped(id, seq, nodeId);
    }

    void ReceiverThread()
    {
        // Override via DMQ_NETWORK_NODE_MAX_WORK in delegatemqconfig.h.
        constexpr int MAX_WORK = dmq::NETWORK_NODE_MAX_WORK;

        m_tickSupervisor.Tick();

        std::shared_ptr<Participant> recvParticipant;
        {
            dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            if (!m_running) return;
            recvParticipant = m_recvParticipant;
        }

        // Drain inbound traffic OUTSIDE m_mutex so subscriber callbacks,
        // DataBus::SubscribeError handlers, and OnDuplicateDropped handlers can
        // safely call back into NetworkNode or DataBus without lock inversion.
        if (recvParticipant) {
            static constexpr int MAX_CONSECUTIVE_RECV_ERRORS = 4;
            int consecutiveErrors = 0;
            for (int i = 0; i < MAX_WORK; ++i) {
                if (m_stopping.load(std::memory_order_acquire))
                    break;
                int res = recvParticipant->ProcessIncoming();
                if (res == dmq::transport::ITransport::RECEIVE_NO_DATA)
                    break;
                if (res < 0) {
                    // Continue past an isolated bad/corrupt frame so valid messages
                    // behind it still drain, but bail on repeated consecutive errors
                    // (e.g. a broken/closed transport) to prevent an error storm.
                    if (++consecutiveErrors >= MAX_CONSECUTIVE_RECV_ERRORS)
                        break;
                } else {
                    consecutiveErrors = 0;
                }
            }
        }

        // Async requests past their deadline complete with TIMEOUT (outside m_mutex:
        // completion callbacks may call back into this node).
        m_services.ProcessTimeouts();

        // Which peers to poll, read under m_mutex. Their sockets and monitors
        // are used below without it: a peer removed from another thread is
        // closed only after RemovePeer() drains m_thread (so after this tick),
        // one removed on m_thread is closed by a message queued behind it, and
        // Stop() closes them after ExitThread(). Every slot listed here stays
        // open for the rest of this tick.
        std::array<size_t, MaxPeers> polled{};
        size_t polledCount = 0;
        bool runMonitors = false;
        {
            dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            if (!m_running) return;
            for (size_t i = 0; i < MaxPeers; ++i) {
                if (m_peers[i].active)
                    polled[polledCount++] = i;
            }
            // Throttled: TransportMonitor::Process() at DMQ_NETWORK_NODE_MONITOR_PERIOD_MS
            const auto now = dmq::Clock::now();
            if (now - m_lastMonitorCheck >= std::chrono::milliseconds(dmq::NETWORK_NODE_MONITOR_PERIOD_MS)) {
                m_lastMonitorCheck = now;
                runMonitors = true;
            }
        }

        // Drain ACKs that arrived on each peer's PUB socket (ephemeral source port),
        // outside m_mutex: Receive() on the PUB socket calls
        // TransportMonitor::Remove(seqNum) when an ACK arrives, which fires
        // SUCCESS to RetryMonitor and OnPeerSendStatus, a user handler that may
        // call this node. Remote peers send ACKs to the source address they
        // received from (our PUB socket's OS-assigned port), not our SUB listen
        // port. The 2 ms recv timeout on PUB sockets keeps each poll fast when
        // there is nothing to receive.
        struct AckPoll {
            bool heard = false;         // an ACK arrived
            uint32_t lastAckMs = 0;     // when the last one was read
            int failRc = 0;             // Receive() failed (< 0), or 0
        };
        std::array<AckPoll, MaxPeers> acks{};
        for (size_t n = 0; n < polledCount; ++n) {
            RemoteNode& peer = m_peers[polled[n]];
            for (int k = 0; k < MAX_WORK; ++k) {
                dmq::transport::DmqHeader ackHeader;
                dmq::ByteReader ackStream;
                const int rc = peer.rawTransport.Receive(ackStream, ackHeader);
                if (rc < 0) {
                    acks[n].failRc = rc;
                    break;
                }
                if (rc != 0) break;   // RECEIVE_NO_DATA
                // Only this peer ACKs to this socket: it is alive
                acks[n].heard = true;
                acks[n].lastAckMs = detail::LinkNowMs();
            }
        }

        std::array<PeerStateEvent, MaxPeers> events{};
        size_t eventCount = 0;
        std::array<HeartbeatFailEvent, MaxPeers> hbFails{};
        size_t hbFailCount = 0;
        std::array<HeartbeatFailEvent, MaxPeers> ackFails{};   // name + Receive() rc
        size_t ackFailCount = 0;
        uint32_t hbTimeoutMs = 0;
        bool sendHeartbeats = false;
        {   // m_mutex held: ACK results, and whether heartbeats are due
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        if (!m_running) return;

        for (size_t n = 0; n < polledCount; ++n) {
            RemoteNode& peer = m_peers[polled[n]];
            if (!peer.active) {           // removed during the drain: not processed below
                polled[n] = MaxPeers;
                continue;
            }
            if (acks[n].failRc < 0) {
                // A socket error, not an idle timeout: reported once when it
                // starts (after m_mutex). ACKs from this peer are lost meanwhile.
                if (!peer.ackRecvFailing) {
                    std::memcpy(ackFails[ackFailCount].name, peer.name, sizeof(peer.name));
                    ackFails[ackFailCount++].rc = acks[n].failRc;
                }
                peer.ackRecvFailing = true;
            } else {
                peer.ackRecvFailing = false;
            }
            if (acks[n].heard) {
                peer.heard = true;
                peer.lastAckMs = acks[n].lastAckMs;
            }
        }

        // Heartbeats due (SetHeartbeat())
        if (m_hbIntervalMs > 0u) {
            const uint32_t nowMs = detail::LinkNowMs();
            if (static_cast<uint32_t>(nowMs - m_lastHbSentMs) >= m_hbIntervalMs) {
                m_lastHbSentMs = nowMs;
                sendHeartbeats = true;
            }
        }
        }

        // Heartbeats sent with m_mutex released: a send is socket I/O, and the
        // Dispatcher logs. Each slot polled above stays open for this tick.
        std::array<int, MaxPeers> hbRc{};
        if (sendHeartbeats) {
            for (size_t n = 0; n < polledCount; ++n) {
                if (polled[n] >= MaxPeers) continue;   // removed during the ACK drain
                dmq::Dispatcher hb;   // the shared sequence: its ACK can't clear another message
                hb.SetTransport(&m_peers[polled[n]].rawTransport);
                hbRc[n] = hb.Dispatch(m_hbWriter, LINK_HEARTBEAT_REMOTE_ID);
            }
        }

        {   // m_mutex held: heartbeat results and peer states (no user handlers)
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        if (!m_running) return;

        if (sendHeartbeats) {
            for (size_t n = 0; n < polledCount; ++n) {
                if (polled[n] >= MaxPeers) continue;
                RemoteNode& peer = m_peers[polled[n]];
                if (!peer.active) continue;
                // Reported once when sending starts failing (after m_mutex)
                if (hbRc[n] != 0 && !peer.hbFailing) {
                    std::memcpy(hbFails[hbFailCount].name, peer.name, sizeof(peer.name));
                    hbFails[hbFailCount++].rc = hbRc[n];
                }
                peer.hbFailing = (hbRc[n] != 0);
            }
        }

        // Peer states
        hbTimeoutMs = m_hbTimeoutMs;
        if (m_hbIntervalMs > 0u) {
            const uint32_t nowMs = detail::LinkNowMs();
            for (auto& peer : m_peers) {
                if (!peer.active) continue;
                // Signed age: an ACK stamped after nowMs was read is fresh
                const int32_t age = static_cast<int32_t>(nowMs - peer.lastAckMs);
                const bool up = peer.heard && age <= static_cast<int32_t>(m_hbTimeoutMs);
                // Up again only after a new ACK: the 32-bit age wraps after
                // ~24.8 days of silence and would look fresh
                if (!up)
                    peer.heard = false;
                if (up != peer.up) {
                    peer.up = up;
                    std::memcpy(events[eventCount].name, peer.name, sizeof(peer.name));
                    events[eventCount++].up = up;
                }
            }
        } else {
            // Heartbeats turned off (SetHeartbeat(0)): no peer is up any more
            for (auto& peer : m_peers) {
                if (!peer.active || !peer.up) continue;
                peer.up = false;
                peer.heard = false;
                std::memcpy(events[eventCount].name, peer.name, sizeof(peer.name));
                events[eventCount++].up = false;
            }
        }
        }

        // Timeouts and retries, outside m_mutex: Process() fires OnPeerSendStatus,
        // OnDeliveryFailed, OnPeerCapExceeded and OnPeerPendingExceeded (and
        // their log lines), whose handlers may call this node.
        // A peer removed by an earlier peer's handler in this loop is still
        // processed (its slot stays open until a later message on m_thread),
        // but its handlers were disconnected by RemovePeer(), so nothing fires.
        if (runMonitors) {
            for (size_t n = 0; n < polledCount; ++n) {
                if (polled[n] < MaxPeers)
                    m_peers[polled[n]].transportMonitor.Process();
            }
        }

        // Logged and emitted with m_mutex released (handlers may call this node)
        for (size_t i = 0; i < hbFailCount; ++i)
            detail::ReportHeartbeatFailed("NetworkNode", hbFails[i].name, hbFails[i].rc);
        for (size_t i = 0; i < ackFailCount; ++i) {
            DMQ_LOG_ERR("NetworkNode", "[%s] ACK socket receive failed (%d): ACKs from this peer are lost",
                        ackFails[i].name, ackFails[i].rc);
            // The peer's name, as ReportHeartbeatFailed() does: the handler
            // needs to know which link lost its ACKs
            dmq::ReportError(dmq::ErrorSource::TRANSPORT, dmq::transport::TRANSPORT_ERR_RECV_FAILED,
                             ackFails[i].rc, 0, 0, ackFails[i].name[0] ? ackFails[i].name : nullptr);
        }
        for (size_t i = 0; i < eventCount; ++i) {
            if (events[i].up)
                DMQ_LOG_INF("NetworkNode", "[%s] peer up", events[i].name);
            else if (hbTimeoutMs == 0u)
                DMQ_LOG_INF("NetworkNode", "[%s] peer down: heartbeats off", events[i].name);
            else
                DMQ_LOG_WRN("NetworkNode", "[%s] peer down: no ACK for %u ms",
                            events[i].name, static_cast<unsigned>(hbTimeoutMs));
            OnPeerStateChanged(dmq::xstring(events[i].name), events[i].up);
        }
    }

    // -----------------------------------------------------------------------
    // RemoteNode — fully by-value storage; no heap for transport objects.
    //
    // std::array guarantees elements are never relocated after construction,
    // so Init() references between sibling members remain valid for the
    // lifetime of this NetworkNode:
    //   retryMonitor    refs rawTransport  + transportMonitor
    //   reliableTransport refs rawTransport + retryMonitor
    // -----------------------------------------------------------------------
    /// A peer's handlers for its TransportMonitor/RetryMonitor signals: they log
    /// and re-raise them on this node's per-peer signals with the peer's name.
    /// Bound with MakeDelegate(&hooks, &PeerHooks::...), so connecting them
    /// allocates no std::function closure. Lives in its RemoteNode (never relocates).
    struct PeerHooks {
        NetworkNode* owner = nullptr;
        dmq::xstring name;      // set in AddPeer() before the handlers connect

        void CapExceeded(size_t n) {
            DMQ_LOG_WRN("NetworkNode", "[%s] cap exceeded (%lu unacked messages)",
                   name.c_str(), static_cast<unsigned long>(n));
            owner->OnPeerCapExceeded(name, n);
        }
        void PendingExceeded(size_t n) {
            DMQ_LOG_WRN("NetworkNode", "[%s] pending exceeded (%lu entries remain)",
                   name.c_str(), static_cast<unsigned long>(n));
            owner->OnPeerPendingExceeded(name, n);
        }
        void DeliveryFailed(dmq::DelegateRemoteId id, uint16_t seq) {
            DMQ_LOG_ERR("NetworkNode", "[%s] delivery failed id=%u seq=%u (retries exhausted)",
                   name.c_str(), id, seq);
            owner->OnDeliveryFailed(name, id, seq);
        }
        void SendStatus(dmq::DelegateRemoteId id, uint16_t seq, TransportMonitor::Status status) {
            // Only TIMEOUT is print-worthy here -- SUCCESS fires on every
            // acked RELIABLE message and would flood the log under normal load.
            if (status == TransportMonitor::Status::TIMEOUT) {
                DMQ_LOG_WRN("NetworkNode", "[%s] send TIMEOUT id=%u seq=%u (retry pending)",
                       name.c_str(), id, seq);
            }
            owner->OnPeerSendStatus(name, id, seq, status);
        }
    };

    struct RemoteNode {
        Transport         rawTransport;
        TransportMonitor  transportMonitor;
        RetryMonitor      retryMonitor;        // Init(rawTransport, transportMonitor)
        ReliableTransport reliableTransport;   // Init(rawTransport, retryMonitor)
        PeerHooks         hooks;               // handlers behind the four connections below
        dmq::ScopedConnection capConn;
        dmq::ScopedConnection pendingConn;
        dmq::ScopedConnection deliveryFailedConn;
        dmq::ScopedConnection sendStatusConn;
        std::shared_ptr<Participant> reliableParticipant;    // xmake_shared on construction
        std::shared_ptr<Participant> unreliableParticipant;  // xmake_shared on construction
        bool active = false;
        bool removing = false;              // true while RemovePeer() drains outside m_mutex
        bool opening = false;               // true while AddPeer() opens the slot's socket outside m_mutex
        uintptr_t openingOwner = 0;         // under m_mutex: the thread (CurrentKey()) in that AddPeer()
        uintptr_t removalOwner = 0;         // under m_mutex: the thread (CurrentKey()) in RemovePeer() for this slot
        bool deferredCleanup = false;       // true when RemovePeer() on m_thread deferred cleanup
        uint8_t nodeId = 0;                 // AddPeer(); routes replies to its requests
        bool up = false;                    // SetHeartbeat(): acknowledged within the timeout
        bool heard = false;                 // an ACK arrived since AddPeer() or since the peer went down
        uint32_t lastAckMs = 0;             // detail::LinkNowMs() of the last ACK
        bool hbFailing = false;             // the last heartbeat send failed (reported once)
        bool ackRecvFailing = false;        // the ACK socket's Receive() is failing (reported once)
        char name[48] = {};
    };

    /// A peer state change, recorded under m_mutex and reported after it
    struct PeerStateEvent {
        char name[sizeof(RemoteNode::name)] = {};
        bool up = false;
    };

    /// A heartbeat send that started failing, recorded under m_mutex and reported after it
    struct HeartbeatFailEvent {
        char name[sizeof(RemoteNode::name)] = {};
        int rc = 0;
    };

    static void ReportDiscardedReliable(const char* peerName, size_t retries, size_t pending, const char* reason)
    {
        detail::ReportDiscardedReliable("NetworkNode", peerName, retries, pending, reason);
    }

    void FinalizePeerRemoval(size_t peerIdx,
                             std::shared_ptr<Participant> reliablePart,
                             std::shared_ptr<Participant> unreliablePart)
    {
        RemoteNode& peer = m_peers[peerIdx];
        peer.rawTransport.Close();
        const size_t droppedRetries = peer.retryMonitor.Clear();
        const size_t droppedPending = peer.transportMonitor.Clear();

        char peerName[sizeof(peer.name)]{};
        {
            dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            std::memcpy(peerName, peer.name, sizeof(peerName));
            if (reliablePart)
                reliablePart->SetSendThread(nullptr);
            if (unreliablePart)
                unreliablePart->SetSendThread(nullptr);
            peer.name[0] = '\0';
            peer.removing = false;
        }

        if (droppedRetries > 0 || droppedPending > 0)
            ReportDiscardedReliable(peerName, droppedRetries, droppedPending, "peer removal");
    }

    void FinishDeferredPeerRemoval(size_t peerIdx,
                                   std::shared_ptr<Participant> reliablePart,
                                   std::shared_ptr<Participant> unreliablePart)
    {
        {
            dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            if (peerIdx >= MaxPeers || !m_peers[peerIdx].deferredCleanup)
                return;
            m_peers[peerIdx].deferredCleanup = false;
        }
        // A ServiceLink send that deferred this (RemovePeer() from its failure
        // callback) may still be returning through the peer's transport
        m_services.WaitSendIdle();
        FinalizePeerRemoval(peerIdx, std::move(reliablePart), std::move(unreliablePart));
    }

    // Type-erased incoming-topic record. Avoids storing template arguments past
    // the Receive() call site while preserving type-safe AddIncomingTopic<T>.
    using TopicAdder = void(*)(void*, const dmq::xstring&, dmq::DelegateRemoteId, Participant&, Delivery);

    struct IncomingTopic {
        dmq::xstring          topic;
        dmq::DelegateRemoteId remoteId   = 0;
        void*                 serializer = nullptr;
        TopicAdder            adder      = nullptr;
        Delivery              delivery   = Delivery::LOCAL;
    };

    struct OutgoingTopic {
        dmq::xstring          topic;
        dmq::DelegateRemoteId remoteId    = 0;
        Reliability           reliability = Reliability::UNRELIABLE;
        bool                  allPeers    = true;   ///< Send() without a peer list
        std::bitset<MaxPeers> peers;                ///< Else: indexes into m_targetNames
    };

    /// A peer name some Send() lists (RemoteNode::name's size)
    struct TargetName {
        char name[48] = {};
    };

    template <typename T>
    void SendImpl(const dmq::xstring& topic,
                  dmq::DelegateRemoteId remoteId,
                  dmq::ISerializer<void(T)>& serializer,
                  Reliability rel,
                  const std::initializer_list<const char*>* peers)
    {
        // Here, not later at AddPeer()/Start(): a reserved ID faults at the bad call
        DMQ_ASSERT_TRUE(!Participant::IsReservedRemoteId(remoteId));
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        DMQ_ASSERT_TRUE(m_outCount < MaxTopics);

        OutgoingTopic out;
        out.topic = topic;
        out.remoteId = remoteId;
        out.reliability = rel;
        if (peers) {
            out.allPeers = false;
            for (const char* name : *peers)
                out.peers.set(TargetIndexLocked(name));
        }

        DataBus::RegisterSerializer<T>(topic, serializer);
        m_outTopics[m_outCount++] = out;

        // Apply to peers already added.
        for (auto& node : m_peers) {
            if (node.active)
                ApplyOutgoingLocked(node, m_outTopics[m_outCount - 1]);
        }
    }

    /// Index of `name` in m_targetNames, added if new. Faults on a null,
    /// empty or over-long name, or when the table (MaxPeers) is full.
    size_t TargetIndexLocked(const char* name)
    {
        DMQ_ASSERT_TRUE(name != nullptr && *name != '\0');
        const size_t len = std::strlen(name);
        DMQ_ASSERT_TRUE(len < sizeof(TargetName::name));   // AddPeer() rejects it too
        for (size_t i = 0; i < m_targetCount; ++i) {
            if (std::strcmp(m_targetNames[i].name, name) == 0)
                return i;
        }
        DMQ_ASSERT_TRUE(m_targetCount < MaxPeers);   // more distinct names than peers
        std::memcpy(m_targetNames[m_targetCount].name, name, len + 1);
        return m_targetCount++;
    }

    /// Map `out` onto `node`'s participant, if `out` goes to that peer.
    void ApplyOutgoingLocked(RemoteNode& node, const OutgoingTopic& out)
    {
        if (!out.allPeers) {
            bool listed = false;
            for (size_t i = 0; i < m_targetCount && !listed; ++i)
                listed = out.peers.test(i) && std::strcmp(m_targetNames[i].name, node.name) == 0;
            if (!listed)
                return;
        }
        if (out.reliability == Reliability::RELIABLE)
            node.reliableParticipant->AddRemoteTopic(out.topic, out.remoteId);
        else
            node.unreliableParticipant->AddRemoteTopic(out.topic, out.remoteId);
    }

    // Inbound path — one participant handles all incoming traffic on listenPort.
    Transport                    m_recvTransport;
    detail::LinkRxTap            m_recvTap;      // drops heartbeats before m_recvParticipant
    std::shared_ptr<Participant> m_recvParticipant;
    dmq::ScopedConnection        m_recvErrorConn;
    dmq::ScopedConnection        m_dupDroppedConn;
    std::atomic<bool>            m_stopping{ false };
    bool                         m_stoppingInProgress = false;   // under m_mutex: Stop() between its first and last lock
    bool                         m_startingInProgress = false;   // under m_mutex: Start() between its first and last lock
    uintptr_t                    m_stopper = 0;                  // under m_mutex: the thread (CurrentKey()) in Stop()
    uintptr_t                    m_starter = 0;                  // under m_mutex: the thread (CurrentKey()) in Start()

    // Peer table — fixed-size; no heap for transport or reliability-stack objects.
    std::array<RemoteNode, MaxPeers> m_peers{};
    size_t m_peerCount = 0;

    // Topic tables — fixed-size.
    std::array<IncomingTopic, MaxTopics> m_inTopics{};
    size_t m_inCount = 0;
    std::array<OutgoingTopic, MaxTopics> m_outTopics{};
    size_t m_outCount = 0;
    // Peer names listed by Send() with a peer list, each once
    std::array<TargetName, MaxPeers> m_targetNames{};
    size_t m_targetCount = 0;

    // Receive thread. Delay construction until Start() via std::optional to
    // avoid heap allocation while allowing runtime thread naming.
    std::optional<dmq::os::Thread> m_thread;
    dmq::util::Timer                 m_recvTimer;
    dmq::util::TickSupervisor        m_tickSupervisor;   // on m_thread only
    dmq::ScopedConnection            m_recvConn;
    dmq::Duration                    m_tickPeriod{};
    dmq::TimePoint                   m_lastMonitorCheck{};
    uint32_t                         m_coreMask = 0;     // SetCoreAffinity(); 0 = any core
    // SetHeartbeat(), guarded by m_mutex
    uint32_t                         m_hbIntervalMs = 0;
    uint32_t                         m_hbTimeoutMs = 0;
    uint32_t                         m_lastHbSentMs = 0;
    dmq::ByteWriter                  m_hbWriter;         // empty payload
    bool                             m_running = false;
    mutable dmq::RecursiveMutex      m_mutex;

    // Last: destroyed first, while the peers' transports and the receive
    // participant it uses still exist. Attached from Start() to Stop().
    ServiceLink                      m_services;
};

} // namespace dmq::databus

#endif // DMQ_NETWORK_NODE_H
