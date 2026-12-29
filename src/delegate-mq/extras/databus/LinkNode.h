#ifndef DMQ_LINK_NODE_H
#define DMQ_LINK_NODE_H

/// @file LinkNode.h
/// @brief Point-to-point DataBus link over a single full-duplex transport.
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @details
/// `dmq::databus::NetworkNode` is built around address/port transports (UDP):
/// one listen socket plus one socket per peer. Point-to-point full-duplex
/// transports — UART (`SerialTransport`, `Stm32UartTransport`), shared-memory
/// rings (`ShmRingTransport`, `Win32ShmTransport`, `LinuxShmTransport`), or
/// RPMsg (`OpenAmpRpmsgTransport`, `LinuxRpmsgTransport`) — carry both
/// directions to exactly one peer over a single transport object.
///
/// `LinkNode` provides the same `Send<T>()`, `Receive<T>()`, `Services()`,
/// `Reliability`, `Delivery`, and status-signal API as `NetworkNode`, so
/// topology and error-reporting code can be written once as a template and
/// applied to either link type.
///
/// @code
/// // Example (UART or shared-memory peer):
/// dmq::databus::LinkNode<dmq::transport::SerialTransport> link;
/// link.GetTransport().Create("COM3", 115200);
/// link.Send<CommandMsg>("pump/cmd", RID_CMD, serCmd, dmq::databus::Reliability::RELIABLE);
/// link.Receive<TelemetryMsg>("pump/tlm", RID_TLM, serTlm);
/// link.Start("Controller", decltype(link)::RecvMode::INTERNAL_THREAD);
/// @endcode
///
/// Reliability tiers (same as `NetworkNode`):
/// - `Reliability::UNRELIABLE` — fire-and-forget (default).
/// - `Reliability::RELIABLE`   — ACK + automatic retry via `RetryMonitor` /
///                               `ReliableTransport`.
///
/// Delivery modes (same as `NetworkNode`):
/// - `Delivery::LOCAL` — this node's subscribers only (default; cannot loop).
/// - `Delivery::RELAY` — also forwarded out every other link that `Send()`s
///                       the topic (for gateway/bridge nodes).
///
/// Threads:
/// - Send thread (`GetSendThread()`): serializes and writes outgoing frames and
///   runs `TransportMonitor::Process()` + `ServiceLink::ProcessTimeouts()` for
///   retry and request deadlines. Configured with `FullPolicy::DROP` — a
///   stalled link drops outgoing frames rather than faulting the node (reported
///   via `OnSendDropped`); `RELIABLE` frames already handed to `RetryMonitor`
///   continue retrying.
/// - Receive path:
///   - `RecvMode::INTERNAL_THREAD` — an internal timer-driven receive thread
///     (`GetRecvThread()`) calls `Poll()` periodically; suited to transports
///     whose `Receive()` returns on a short timeout (e.g. `SerialTransport`).
///   - `RecvMode::INTERNAL_BLOCKING` — the receive thread loops on `Poll()`,
///     sleeping inside the transport's `Receive()` until data arrives: no timer,
///     no wake-ups while idle. For transports whose `Receive()` waits on a
///     semaphore, socket or queue (`Stm32UartTransport`, the TCP transports,
///     `IsoTpTransport`, `ShmRingTransport` with a signal, RPMsg). The loop owns
///     the thread: nothing else can be queued to `GetRecvThread()`, and it runs
///     with no watchdog (the send thread keeps it). The transport's `Receive()`
///     needs a finite timeout (any length): `Stop()` waits for the loop's
///     current `Receive()` to return, and one that waits forever hangs it.
///   - `RecvMode::EXTERNAL_POLL` — the caller drives `Poll()` from its own
///     task; suited to transports whose `Receive()` blocks until an interrupt
///     or doorbell wakes it (e.g. `Stm32UartTransport`, `ShmRingTransport`).
///     `Poll()` returns `-1` when the link is not running (before `Start()` or
///     after `Stop()`), so the polling task can sleep and retry (if the link
///     will be restarted) or exit (and be restarted alongside the next `Start()`)
///     instead of spinning; `>= 0` is the number of frames processed (`0` = idle).
///
/// Participant budget: each `LinkNode` registers two outbound participants
/// (reliable and unreliable) with `DataBus` out of `dmq::MAX_PARTICIPANTS`.
///
/// Topic ordering: `Receive()` and `Send()` may be called before or after
/// `Start()` in any order; registrations are stored and applied retroactively.
///
/// @tparam Transport  `ITransport`-derived full-duplex transport with
///                    `SetTransportMonitor(dmq::transport::ITransportMonitor*)`
///                    and `Close()`. The owner calls its platform-specific
///                    `Create()` via `GetTransport()` before `Start()`.
///                    For transports whose auto-ACK send path is opt-in (such
///                    as `OpenAmpRpmsgTransport` / `LinuxRpmsgTransport`),
///                    call `GetTransport().SetSendTransport(&GetTransport())`
///                    before `Start()` when using `Reliability::RELIABLE`.
/// @tparam MaxTopics  Maximum in- or out-topics each (fixed allocation).
///                    Defaults to `dmq::NETWORK_NODE_MAX_TOPICS`.

#include "NetworkNode.h"
#include "delegate-mq/port/os/common/HangGuard.h"
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>

#if !defined(DMQ_HAS_THREADING)
    #error "LinkNode sends on its own thread: it needs a thread port (DMQ_THREAD_*)"
#endif

namespace dmq::databus {

namespace detail {
template <typename T, typename = void>
struct HasLinkNodeTransportApi : std::false_type {};

template <typename T>
struct HasLinkNodeTransportApi<T, std::void_t<
    decltype(std::declval<T&>().SetTransportMonitor(
        static_cast<dmq::transport::ITransportMonitor*>(nullptr))),
    decltype(std::declval<T&>().Close())>> : std::true_type {};

} // namespace detail

/// @brief Single-peer DataBus link node for any full-duplex ITransport.
template <typename Transport, size_t MaxTopics = dmq::NETWORK_NODE_MAX_TOPICS>
class LinkNode {
    static_assert(std::is_base_of<dmq::transport::ITransport, Transport>::value,
                  "LinkNode: Transport must derive from dmq::transport::ITransport");
    static_assert(detail::HasLinkNodeTransportApi<Transport>::value,
                  "LinkNode: Transport must provide SetTransportMonitor(dmq::transport::ITransportMonitor*) and Close()");

    using TransportMonitor  = dmq::util::TransportMonitor;
    using RetryMonitor      = dmq::util::RetryMonitor;
    using ReliableTransport = dmq::util::ReliableTransport;

public:
    /// Default interval for TransportMonitor::Process() and ServiceLink timeout sweeps.
    /// Override globally via DMQ_LINK_NODE_MONITOR_PERIOD_MS or per Start() call.
    static constexpr dmq::Duration DEFAULT_MONITOR_PERIOD =
        std::chrono::milliseconds(dmq::LINK_NODE_MONITOR_PERIOD_MS);
    /// Default receive poll interval when started in RecvMode::INTERNAL_THREAD.
    /// Override globally via DMQ_LINK_NODE_RECV_POLL_PERIOD_MS or per Start() call.
    static constexpr dmq::Duration DEFAULT_RECV_POLL_PERIOD =
        std::chrono::milliseconds(dmq::LINK_NODE_RECV_POLL_PERIOD_MS);

    /// Fired when the unacked-message cap is exceeded (TransportMonitor::OnCapExceeded).
    /// Same signature as NetworkNode: (peerName, count).
    dmq::Signal<void(const dmq::xstring&, size_t)> OnPeerCapExceeded;

    /// Fired when TransportMonitor::Process() cannot drain expired entries in one pass.
    /// Same signature as NetworkNode: (peerName, remaining).
    dmq::Signal<void(const dmq::xstring&, size_t)> OnPeerPendingExceeded;

    /// Fired when a RELIABLE message exhausts its retry budget without being ACKed.
    /// Same signature as NetworkNode: (peerName, remoteId, seqNum).
    dmq::Signal<void(const dmq::xstring&, dmq::DelegateRemoteId, uint16_t)> OnDeliveryFailed;

    /// Fired on every per-attempt send status for a RELIABLE message (SUCCESS or TIMEOUT).
    /// Same signature as NetworkNode: (peerName, remoteId, seqNum, status).
    dmq::Signal<void(const dmq::xstring&, dmq::DelegateRemoteId, uint16_t, TransportMonitor::Status)> OnPeerSendStatus;

    /// Fired when a received frame is dropped as a duplicate (Participant::OnDuplicateDropped).
    /// Called outside LinkNode's lock. Same signature as NetworkNode: (remoteId, seqNum, senderNodeId).
    dmq::Signal<void(dmq::DelegateRemoteId, uint16_t, uint8_t)> OnDuplicateDropped;

    /// Fired when the send thread's queue is full (FullPolicy::DROP): on the
    /// publishing thread when an outgoing frame is dropped, and on the
    /// Timer::ProcessTimers() thread when a monitor tick is dropped, which also
    /// delays that period's retries and heartbeat.
    dmq::Signal<void(size_t)> OnSendDropped;

    /// Fired on the send thread when the link goes up or down: (peerName, up).
    /// Up means the transport reports its peer connected (transports with
    /// IsConnected(), e.g. TCP; others count as connected) and, with a
    /// heartbeat set, a frame arrived within its timeout. Also fired with
    /// `false` by Stop() if the link was up.
    dmq::Signal<void(const dmq::xstring&, bool)> OnLinkStateChanged;

    /// Who drives the receive path.
    enum class RecvMode {
        INTERNAL_THREAD,   ///< LinkNode starts its own timer-driven receive thread.
        EXTERNAL_POLL,     ///< Caller drives Poll() from its own task/thread.
        INTERNAL_BLOCKING  ///< LinkNode's receive thread blocks in Receive(): event-driven, no timer.
    };

    /// @brief Construct a LinkNode.
    /// @param name Optional thread-name prefix (default `"Link"` -> `"LinkTx"` / `"LinkRx"`).
    ///             Pass distinct names when a process owns multiple LinkNodes so
    ///             ThreadMonitor, dmq-thread, and watchdog reports distinguish them.
    explicit LinkNode(const char* name = "Link")
        : m_txName(MakeThreadName(name, "Tx"))
        , m_rxName(MakeThreadName(name, "Rx"))
        , m_sendThread(m_txName.data(), dmq::DEFAULT_QUEUE_SIZE, dmq::os::FullPolicy::DROP)
        , m_recvThread(m_rxName.data(), dmq::DEFAULT_QUEUE_SIZE, dmq::os::FullPolicy::DROP)
    {
        // Mid-range by default, below the network stack's own tasks: an RTOS
        // port's default is near the top (FreeRTOS: configMAX_PRIORITIES - 2,
        // level with ESP-IDF's Wi-Fi task and above lwIP's tcpip task), where a
        // busy link starves the stack it sends through. NORMAL is 12 of 24 on
        // ESP-IDF, 3 of 6 on a 7-priority STM32 build. Set your own with
        // GetSendThread()/GetRecvThread().SetPriority() after construction.
        // Can't fail: NORMAL is in range on every port, and before
        // CreateThread() every port only stores it
        (void)m_sendThread.SetPriority(dmq::os::ThreadPriority::NORMAL);
        (void)m_recvThread.SetPriority(dmq::os::ThreadPriority::NORMAL);
    }

    ~LinkNode() { Stop(); }

    LinkNode(const LinkNode&)            = delete;
    LinkNode& operator=(const LinkNode&) = delete;

    /// @brief Underlying transport; call its platform-specific Create() before Start().
    Transport& GetTransport() { return m_transport; }
    const Transport& GetTransport() const { return m_transport; }

    /// @brief Send thread, exposed so RTOS targets can set priority, stack, or
    ///        core affinity before Start() or register with ThreadMonitor.
    dmq::os::Thread& GetSendThread() { return m_sendThread; }

    /// @brief Receive thread (used in RecvMode::INTERNAL_THREAD and INTERNAL_BLOCKING), exposed
    ///        for RTOS priority/stack/affinity setup and ThreadMonitor registration.
    dmq::os::Thread& GetRecvThread() { return m_recvThread; }

    /// @brief True while the link is running (between successful Start() and Stop()).
    bool IsRunning() const
    {
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        return m_running;
    }

    /// @brief Request/reply on this link (see ServiceLink.h), as NetworkNode::Services():
    ///        set up before or after Start(); requests and replies go out RELIABLE.
    ServiceLink& Services() { return m_services; }

    /// @brief True while the link is up (see OnLinkStateChanged). False before
    ///        Start(), after Stop(), and until the first check after Start()
    ///        (one monitor period).
    bool IsLinkUp() const { return m_linkUp.load(std::memory_order_acquire); }

    /// @brief Send a heartbeat every `interval`, and treat the link as down when
    ///        nothing (no message, ACK or heartbeat) arrives for `timeout`.
    /// @details Detects a peer that went silent without closing: a powered-off
    ///          board, a pulled cable, a lost Wi-Fi association (TCP alone can
    ///          take hours to notice). Works on any transport. Enable it on both
    ///          ends: a heartbeat is an empty frame with
    ///          `LINK_HEARTBEAT_REMOTE_ID` (0xFFFA), which a peer that is not a
    ///          LinkNode reports as ERR_NO_DISPATCHER. The transport ACKs each
    ///          heartbeat, so a peer that only ACKs still counts as alive.
    ///          Checked every monitor period (Start()'s `monitorPeriod`).
    /// @param interval Zero turns heartbeats off (the default).
    /// @param timeout  Zero means 3 x interval. Both are capped at about
    ///                 12.4 days (INT32_MAX / 2 milliseconds).
    void SetHeartbeat(dmq::Duration interval, dmq::Duration timeout = dmq::Duration::zero())
    {
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        const auto ivMs = std::chrono::duration_cast<std::chrono::milliseconds>(interval).count();
        const auto toMs = std::chrono::duration_cast<std::chrono::milliseconds>(timeout).count();
        m_hbIntervalMs = detail::ClampHeartbeatMs(ivMs);
        m_hbTimeoutMs = detail::ClampHeartbeatMs((toMs > 0) ? static_cast<long long>(toMs) : 3LL * m_hbIntervalMs);
    }

    /// @brief Reopen the transport while the link is down, every `retryInterval`.
    /// @details `reopen` calls the transport's Create() again (the LinkNode keeps
    ///          running; topics, services and pending retries carry over: a
    ///          retry whose send fails while the link is down waits for the
    ///          next timeout instead of being abandoned, see
    ///          RetryMonitor::SetRetryOnSendFailure()) and
    ///          returns 0 on success, e.g. a TCP client reconnecting:
    ///          `link.SetReconnect(dmq::MakeDelegate(std::function<int()>(
    ///              [&]{ return link.GetTransport().Create(Tcp::Type::CLIENT, ip, port); })));`
    ///          Attempts start as soon as the link goes down. Use it on the side
    ///          that connects (a TCP client, a serial port), not on a TCP server,
    ///          which accepts a new client on its own.
    /// @note `reopen` runs on the link's send thread, which sends nothing
    ///       while it runs: a blocking connect (lwIP, Winsock: up to about 20 s
    ///       to an unreachable host) delays retries and request timeouts too.
    ///       Pass an empty delegate to turn reconnecting off.
    /// @note With a watchdog (Start()), a `reopen` that can block longer than
    ///       the watchdog timeout faults the send thread as hung: give the
    ///       connect a shorter timeout, or call dmq::ThisThread::ThreadCheck()
    ///       between its attempts. The send thread's heartbeat is refreshed
    ///       before and after each call.
    void SetReconnect(dmq::UnicastDelegate<int()> reopen,
                      dmq::Duration retryInterval = std::chrono::seconds(1))
    {
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        m_reopen = std::move(reopen);
        // Retries outlive a short outage only while something reopens the link
        m_retry.SetRetryOnSendFailure(!m_reopen.Empty());
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(retryInterval).count();
        m_retryIntervalMs = (ms > 0) ? static_cast<uint32_t>(ms) : 1000u;
    }

    /// @brief Wire the reliability stack, register with DataBus, and start link threads.
    /// @param peerName        Name of the remote peer, passed to status signals and logs.
    /// @param mode            Receive mode (INTERNAL_THREAD, INTERNAL_BLOCKING or EXTERNAL_POLL).
    /// @param watchdog        Optional watchdog timeout for the link threads. In
    ///                        INTERNAL_BLOCKING mode only the send thread is
    ///                        watched: the receive thread blocks in Receive().
    /// @param recvPollPeriod  Poll interval for INTERNAL_THREAD mode (ignored in EXTERNAL_POLL).
    /// @param monitorPeriod   Interval for TransportMonitor::Process() and ServiceLink timeout sweeps.
    /// @return true if the link is running.
    /// @note Restartable: calling Start() again while running returns true; calling it
    ///       while Stop() is still in progress returns false. After Stop() returns (or
    ///       after a failed Start()), re-open the transport via GetTransport().Create(...)
    ///       and call Start() again to reconnect — all Send()/Receive() topics and
    ///       Services() registrations are preserved and re-applied automatically.
    ///       If Start() fails, partial registrations are unwound and the underlying
    ///       transport is closed.
    /// @note The link needs dmq::util::Timer::ProcessTimers(): retries, timeouts
    ///       and (INTERNAL_THREAD) receive polling run on Timer ticks. When the
    ///       monitor tick stops arriving for DMQ_TIMER_STALL_TIMEOUT, the link
    ///       reports TIMER/NOT_DRIVEN (see TickSupervisor.h). That check is the
    ///       send thread's idle handler: Start() replaces one set on GetSendThread().
    bool Start(const char* peerName,
               RecvMode mode,
               std::optional<dmq::Duration> watchdog = std::nullopt,
               dmq::Duration recvPollPeriod = DEFAULT_RECV_POLL_PERIOD,
               dmq::Duration monitorPeriod  = DEFAULT_MONITOR_PERIOD)
    {
        bool startFailed = false;
        {
            dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            if (m_running) return true;
            if (m_stoppingInProgress) return false;

            m_peerName = peerName ? peerName : "";
            m_stopping.store(false, std::memory_order_release);

            // Reliability stack: raw transport <- TransportMonitor <- RetryMonitor <- ReliableTransport.
            // Clear any leftover state from a previous session before wiring.
            (void)m_retry.Clear();
            (void)m_monitor.Clear();
            m_monitor.SetName(m_peerName.c_str());
            m_retry.SetName(m_peerName.c_str());
            m_services.SetName(m_peerName.c_str());
            m_transport.SetTransportMonitor(&m_monitor);
            m_retry.Init(m_transport, m_monitor);
            m_reliable.Init(m_transport, m_retry);

            m_capConn = m_monitor.OnCapExceeded.Connect(
                dmq::MakeDelegate(this, &LinkNode::HandleCapExceeded));
            m_pendingConn = m_monitor.OnPendingExceeded.Connect(
                dmq::MakeDelegate(this, &LinkNode::HandlePendingExceeded));
            m_sendStatusConn = m_monitor.OnSendStatus.Connect(
                dmq::MakeDelegate(this, &LinkNode::HandleSendStatus));
            m_deliveryFailedConn = m_retry.OnDeliveryFailed.Connect(
                dmq::MakeDelegate(this, &LinkNode::HandleDeliveryFailed));

            // One inbound participant (all incoming topics) and one outbound
            // participant per reliability tier -- all sharing the one transport.
            // The receive Participant reads through m_rxTap (frame times,
            // heartbeats, quiet errors while disconnected)
            m_rxTap.Init(&m_transport, &LinkNode::TransportConnectedThunk, this);
            m_linkUp.store(false, std::memory_order_release);
            m_hbDispatcher.SetTransport(&m_transport);
            m_lastHbSentMs = detail::LinkNowMs() - m_hbIntervalMs;   // first heartbeat at once
            m_hbFailing = false;
            m_reopenAttempts = 0;
            // The link starts down and nothing marks it down again, so time
            // the first reconnect from here: a connected transport gets a
            // heartbeat timeout to hear the peer before it is reopened, one
            // that isn't connected is reopened at once
            m_lastReopenMs = detail::LinkNowMs();
            m_reopenWaitMs = TransportConnected()
                ? ((m_hbTimeoutMs > m_retryIntervalMs) ? m_hbTimeoutMs : m_retryIntervalMs)
                : 0u;
            m_rxParticipant         = detail::MakeNodeParticipant(m_rxTap);
            m_reliableParticipant   = detail::MakeNodeParticipant(m_reliable);
            m_unreliableParticipant = detail::MakeNodeParticipant(m_transport);

            m_rxErrorConn = DataBus::ForwardParticipantErrors(*m_rxParticipant);
            m_dupDroppedConn = m_rxParticipant->OnDuplicateDropped.Connect(
                dmq::MakeDelegate(this, &LinkNode::HandleDuplicateDropped));

            for (size_t i = 0; i < m_inCount; ++i) {
                m_inTopics[i].adder(m_inTopics[i].serializer, m_inTopics[i].topic,
                                    m_inTopics[i].remoteId, *m_rxParticipant,
                                    m_inTopics[i].delivery);
            }

            // Request/reply: in on the receive participant, out (to the one peer) reliable.
            m_services.Attach(*m_rxParticipant);
            m_services.AddRoute(0, m_reliable);
            const bool ownRecv = (mode == RecvMode::INTERNAL_THREAD || mode == RecvMode::INTERNAL_BLOCKING);
            if (ownRecv)
                m_services.SetReceiveThread(&m_recvThread);

            for (size_t i = 0; i < m_outCount; ++i)
                ApplyOutgoing(m_outTopics[i]);

            m_sendThread.SetDroppedHandler(dmq::MakeDelegate(this, &LinkNode::HandleSendDropped));
            // Report a monitor tick that stops arriving (no Timer::ProcessTimers())
            const dmq::Duration stallLimit = dmq::util::TickSupervisor::LimitFor(monitorPeriod);
            m_tickSupervisor.Arm(stallLimit, m_peerName.c_str());
            if (m_tickSupervisor.Enabled())
                m_sendThread.SetIdleHandler(dmq::MakeDelegate(&m_tickSupervisor, &dmq::util::TickSupervisor::Check),
                                            dmq::util::TickSupervisor::CheckInterval(stallLimit));
            if (!m_sendThread.CreateThread(watchdog)) {
                CleanupStartFailure(false);
                startFailed = true;
            } else if (ownRecv) {
                // A blocking loop never returns to the thread's queue, which is
                // what feeds the watchdog: that thread runs without one
                const std::optional<dmq::Duration> recvWatchdog =
                    (mode == RecvMode::INTERNAL_BLOCKING) ? std::nullopt : watchdog;
                if (!m_recvThread.CreateThread(recvWatchdog)) {
                    CleanupStartFailure(true);
                    startFailed = true;
                } else {
                    m_ownRecvThread = true;
                }
            }

            if (!startFailed) {
                m_reliableParticipant->SetSendThread(&m_sendThread);
                m_unreliableParticipant->SetSendThread(&m_sendThread);
                DataBus::AddParticipant(m_reliableParticipant);
                DataBus::AddParticipant(m_unreliableParticipant);

                // Publish running state before timers start so immediate ticks see m_running == true.
                m_running = true;

                // Retry/timeout bookkeeping runs on the send thread.
                m_monitorConn = m_monitorTimer.OnExpired.Connect(
                    dmq::util::MakeTimerDelegate(this, &LinkNode::ProcessMonitor, m_sendThread));
                m_monitorTimer.Start(monitorPeriod);

                if (m_ownRecvThread && mode == RecvMode::INTERNAL_BLOCKING) {
                    // One message that loops until Stop()
                    auto loop = dmq::MakeDelegate(this, &LinkNode::BlockingRecvLoop, m_recvThread);
                    loop();
                } else if (m_ownRecvThread) {
                    m_recvConn = m_recvTimer.OnExpired.Connect(
                        dmq::util::MakeTimerDelegate(this, &LinkNode::PollTick, m_recvThread));
                    m_recvTimer.Start(recvPollPeriod);
                }
            }
        }

        if (startFailed) {
            m_transport.Close();
            return false;
        }
        return true;
    }

    /// @brief Stop threads, unregister from DataBus, and close the transport.
    /// @details Safe to call repeatedly. Pending retries/unacked messages are
    ///          discarded, logged via DMQ_LOG_WRN, and reported via
    ///          dmq::ReportError() (ReliabilityError::DISCARDED with aux =
    ///          dropped count). After Stop() returns, the link may be restarted
    ///          by re-opening GetTransport() and calling Start() again.
    ///          A Stop() while another thread's Stop() is running waits for it
    ///          to finish, so a destructor that follows can't free the node
    ///          under it; one called from a handler that Stop() itself runs,
    ///          on the link's threads or inside a Poll() returns at once. The
    ///          wait is bounded by DMQ_NODE_STOP_WAIT_TIMEOUT (5 s): a Stop() in
    ///          a handler on another thread that the first Stop() waits for (an
    ///          inline send's callback, a Services() handler or cancelled
    ///          request) would otherwise deadlock. It then logs, reports
    ///          RELIABILITY/STOP_WAIT_TIMEOUT and returns with the other Stop()
    ///          still running: destroying the link then is unsafe. Start()
    ///          returns false until Stop() returns, also from the
    ///          OnLinkStateChanged(false) handler Stop() fires.
    /// @note With RecvMode::INTERNAL_BLOCKING, Stop() waits for the receive
    ///       loop's current Receive() to return: up to the transport's receive
    ///       timeout (the transport is closed only after that thread exits).
    ///       With EXTERNAL_POLL it waits for a Poll() in progress on another
    ///       thread; Close() wakes some transports' Receive() sooner there. A
    ///       transport whose Receive() has no timeout (waits forever for data)
    ///       hangs Stop() on a silent link: give it a finite one.
    void Stop()
    {
        const uintptr_t self = dmq::ThisThread::CurrentKey();
        const dmq::TimePoint waitStart = dmq::Clock::now();
        // Ends the claim last, after the handlers below have run (an exception
        // included): a Stop() waiting on another thread returns only then, so
        // its caller can't destroy the link under this one
        struct StopExit {
            LinkNode& node;
            bool claimed = false;
            ~StopExit() {
                if (!claimed) return;
                dmq::LockGuard<dmq::RecursiveMutex> lock(node.m_mutex);
                node.m_stoppingInProgress = false;
                node.m_stopper = 0;
            }
        } stopExit{ *this };

        std::shared_ptr<Participant> reliablePart;
        std::shared_ptr<Participant> unreliablePart;
        bool ownRecv = false;
        dmq::xstring waitedPeer;
        for (;;) {
            {
                dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
                if (!m_stoppingInProgress) {
                    if (!m_running) return;
                    m_running = false;
                    m_stoppingInProgress = true;
                    m_stopper = self;
                    m_stopping.store(true, std::memory_order_release);
                    if (m_rxParticipant)
                        m_rxParticipant->SetStopping(true);
                    m_recvTimer.Stop();
                    m_monitorTimer.Stop();
                    reliablePart   = m_reliableParticipant;
                    unreliablePart = m_unreliableParticipant;
                    ownRecv        = m_ownRecvThread;
                    m_ownRecvThread = false;
                    stopExit.claimed = true;
                    break;
                }
                // The other Stop() waits for this thread: it is the stopping
                // thread itself (a handler Stop() runs), one of the link's
                // threads (ExitThread() joins them), or a Poll() caller
                // GetCurrent(): one pointer compare covers the threads and
                // the stopper alike
                dmq::IThread* const current = dmq::ThisThread::GetCurrent();
                const bool onLinkThread = current != nullptr &&
                    (current == static_cast<dmq::IThread*>(&m_sendThread) ||
                     current == static_cast<dmq::IThread*>(&m_recvThread));
                if (m_stopper == self || onLinkThread ||
                    (m_pollsInFlight > 0 && m_pollOwner == self))
                    return;
                if (dmq::Clock::now() - waitStart >= dmq::NODE_STOP_WAIT_TIMEOUT) {
                    waitedPeer = m_peerName;
                    break;
                }
            }
            dmq::ThisThread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!stopExit.claimed) {
            // Logged and reported with m_mutex released
            const unsigned ms = static_cast<unsigned>(dmq::NODE_STOP_WAIT_TIMEOUT.count());
            DMQ_LOG_ERR("LinkNode", "[%s] Stop() gave up after %u ms waiting for another thread's Stop()",
                        waitedPeer.c_str(), ms);
            dmq::ReportError(dmq::ErrorSource::RELIABILITY,
                             static_cast<int>(dmq::ReliabilityError::STOP_WAIT_TIMEOUT),
                             static_cast<int>(ms), 0, 0, waitedPeer.empty() ? nullptr : waitedPeer.c_str());
            return;
        }

        // Detach services with no lock held (waits for an active handler
        // and completes in-flight requests with CANCELLED).
        m_services.Detach();
        m_services.ClearRoutes();

        // Publishes racing Stop() send nothing from here on (no lock held: this
        // waits for an inline send, whose callbacks may call this node)
        if (reliablePart)
            reliablePart->StopSending();
        if (unreliablePart)
            unreliablePart->StopSending();

        // Remove outbound participants from DataBus before exiting m_sendThread
        // so new Publish() calls stop queueing work while the send thread drains.
        DataBus::RemoveParticipant(reliablePart);
        DataBus::RemoveParticipant(unreliablePart);

        // Exit threads with no lock held: an already-queued PollTick/ProcessMonitor
        // may still run to completion inside ExitThread() (see NetworkNode::Stop()).
        if (ownRecv)
            m_recvThread.ExitThread();
        m_sendThread.ExitThread();

        // Disconnect timer signals after the threads have drained their queues.
        m_recvConn.Disconnect();
        m_monitorConn.Disconnect();

        dmq::xstring peerName;
        size_t droppedRetries = 0;
        size_t droppedPending = 0;
        {
            dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            if (m_reliableParticipant)
                m_reliableParticipant->SetSendThread(nullptr);
            if (m_unreliableParticipant)
                m_unreliableParticipant->SetSendThread(nullptr);
            m_rxErrorConn.Disconnect();
            m_dupDroppedConn.Disconnect();
            m_capConn.Disconnect();
            m_pendingConn.Disconnect();
            m_sendStatusConn.Disconnect();
            m_deliveryFailedConn.Disconnect();
            droppedRetries = m_retry.Clear();
            droppedPending = m_monitor.Clear();
            peerName = m_peerName;
            m_rxParticipant.reset();
            m_reliableParticipant.reset();
            m_unreliableParticipant.reset();
        }

        // Close outside m_mutex: Close() may wake or synchronize with an in-flight
        // Receive() on an EXTERNAL_POLL caller without risking lock inversion.
        m_transport.Close();

        // An EXTERNAL_POLL caller's Poll() still inside (Close() above ends its
        // Receive()) finishes before this returns: it uses this node and its
        // transport, and the application may destroy them next. Not when
        // Stop() runs inside that Poll() (a handler on the polling task).
        // Bounded: faults after dmq::HANG_TIMEOUT with no Poll() leaving
        // (HangWait::IDLE_WAIT, see HangGuard.h)
        dmq::detail::HangDeadline deadline;
        for (;;) {
            uint32_t progress;
            {
                dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
                if (m_pollsInFlight == 0 || (m_pollsInFlight == 1 && m_pollOwner == self))
                    break;
                progress = static_cast<uint32_t>(m_pollsInFlight);
            }
            // Outside m_mutex: the error and log handlers may publish
            if (deadline.Expired(progress))
                DMQ_HUNG_WAIT("LinkNode", dmq::HangWait::IDLE_WAIT);
            dmq::ThisThread::sleep_for(std::chrono::milliseconds(1));
        }


        // The send thread (the only other writer) has exited: a plain
        // load/store, no atomic read-modify-write (none on Cortex-M0)
        if (m_linkUp.load(std::memory_order_acquire)) {
            m_linkUp.store(false, std::memory_order_release);
            OnLinkStateChanged(peerName, false);
        }

        if (droppedRetries > 0 || droppedPending > 0)
            detail::ReportDiscardedReliable("LinkNode", peerName.c_str(), droppedRetries, droppedPending, "stop");
    }

    /// @brief Process up to `maxFrames` incoming frames.
    /// @details Call repeatedly from a dedicated task when started with
    ///          `RecvMode::EXTERNAL_POLL`. Blocks inside the transport's `Receive()`
    ///          for as long as that transport blocks.
    /// @return Number of frames successfully processed (`>= 0`; `0` means idle /
    ///         no data), or `-1` if the link is not running (before `Start()` or
    ///         after `Stop()`). An `EXTERNAL_POLL` loop should check for `< 0`
    ///         (or `IsRunning()`) instead of busy-spinning: sleep and retry if
    ///         the link will be restarted, or exit and restart the polling task
    ///         along with the next `Start()`.
    int Poll(int maxFrames = dmq::NETWORK_NODE_MAX_WORK)
    {
        std::shared_ptr<Participant> rxParticipant;
        {
            dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            if (!m_running) return -1;
            rxParticipant = m_rxParticipant;
            if (!rxParticipant) return -1;
            // Stop() waits for this Poll() to return
            ++m_pollsInFlight;
            m_pollOwner = dmq::ThisThread::CurrentKey();
        }
        struct PollExit {
            LinkNode& node;
            ~PollExit() {
                dmq::LockGuard<dmq::RecursiveMutex> lock(node.m_mutex);
                --node.m_pollsInFlight;
            }
        } pollExit{ *this };

        static constexpr int MAX_CONSECUTIVE_RECV_ERRORS = 4;
        int n = 0;
        int consecutiveErrors = 0;
        for (int i = 0; i < maxFrames; ++i) {
            if (m_stopping.load(std::memory_order_acquire))
                break;
            const int res = rxParticipant->ProcessIncoming();
            if (res == dmq::transport::ITransport::RECEIVE_NO_DATA)
                break;
            if (res < 0) {
                if (++consecutiveErrors >= MAX_CONSECUTIVE_RECV_ERRORS)
                    break;
            } else {
                consecutiveErrors = 0;
                ++n;
            }
        }
        return n;
    }

    /// @brief Register a topic this node publishes to the peer.
    /// @details May be called before or after Start().
    template <typename T>
    void Send(const dmq::xstring& topic, dmq::DelegateRemoteId remoteId,
              dmq::ISerializer<void(T)>& serializer,
              Reliability rel = Reliability::UNRELIABLE)
    {
        // Here, not later at AddPeer()/Start(): a reserved ID faults at the bad call
        DMQ_ASSERT_TRUE(!Participant::IsReservedRemoteId(remoteId));
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        DMQ_ASSERT_TRUE(m_outCount < MaxTopics);
        DataBus::RegisterSerializer<T>(topic, serializer);
        m_outTopics[m_outCount] = { topic, remoteId, rel };
        if (m_reliableParticipant && m_unreliableParticipant)
            ApplyOutgoing(m_outTopics[m_outCount]);
        m_outCount++;
    }

    /// @brief Register a topic this node receives from the peer.
    /// @details May be called before or after Start().
    /// @param topic      DataBus topic string.
    /// @param remoteId   Wire ID embedded in the serialized frame.
    /// @param serializer Serializer instance for type T.
    /// @param delivery   LOCAL (default) or RELAY, as for NetworkNode::Receive().
    template <typename T>
    void Receive(const dmq::xstring& topic, dmq::DelegateRemoteId remoteId,
                 dmq::ISerializer<void(T)>& serializer,
                 Delivery delivery = Delivery::LOCAL)
    {
        // Here, not later at AddPeer()/Start(): a reserved ID faults at the bad call
        DMQ_ASSERT_TRUE(!Participant::IsReservedRemoteId(remoteId));
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        DMQ_ASSERT_TRUE(m_inCount < MaxTopics);
        m_inTopics[m_inCount++] = {
            topic, remoteId, static_cast<void*>(&serializer),
            &detail::AddReceivedTopic<T>, delivery
        };
        if (m_rxParticipant)
            detail::AddReceivedTopic<T>(&serializer, topic, remoteId, *m_rxParticipant, delivery);
    }

private:
    static constexpr size_t THREAD_NAME_LEN = 32;

    static std::array<char, THREAD_NAME_LEN> MakeThreadName(const char* prefix, const char* suffix)
    {
        std::array<char, THREAD_NAME_LEN> buf{};
        const char* base = (prefix && *prefix) ? prefix : "Link";
        std::snprintf(buf.data(), buf.size(), "%s%s", base, suffix);
        return buf;
    }

    struct OutgoingTopic {
        dmq::xstring          topic;
        dmq::DelegateRemoteId remoteId    = 0;
        Reliability           reliability = Reliability::UNRELIABLE;
    };

    using TopicAdder = void(*)(void*, const dmq::xstring&, dmq::DelegateRemoteId, Participant&, Delivery);

    struct IncomingTopic {
        dmq::xstring          topic;
        dmq::DelegateRemoteId remoteId   = 0;
        void*                 serializer = nullptr;
        TopicAdder            adder      = nullptr;
        Delivery              delivery   = Delivery::LOCAL;
    };

    void ApplyOutgoing(const OutgoingTopic& out)
    {
        if (out.reliability == Reliability::RELIABLE)
            m_reliableParticipant->AddRemoteTopic(out.topic, out.remoteId);
        else
            m_unreliableParticipant->AddRemoteTopic(out.topic, out.remoteId);
    }

    void CleanupStartFailure(bool sendThreadCreated)
    {
        if (sendThreadCreated)
            m_sendThread.ExitThread();
        m_services.Detach();
        m_services.ClearRoutes();
        m_rxErrorConn.Disconnect();
        m_dupDroppedConn.Disconnect();
        m_capConn.Disconnect();
        m_pendingConn.Disconnect();
        m_sendStatusConn.Disconnect();
        m_deliveryFailedConn.Disconnect();
        (void)m_retry.Clear();
        (void)m_monitor.Clear();
        m_rxParticipant.reset();
        m_reliableParticipant.reset();
        m_unreliableParticipant.reset();
        m_ownRecvThread = false;
    }

    /// @brief RecvMode::INTERNAL_BLOCKING: sleep in Receive() until data, until Stop().
    /// @details The receive thread has no watchdog in this mode (Start()): this
    /// one message never returns to the thread's queue, and Receive() may block
    /// for as long as the peer is quiet. The heartbeat call below costs nothing
    /// then, and refreshes a watchdog if one is ever added.
    void BlockingRecvLoop()
    {
        while (!m_stopping.load(std::memory_order_acquire)) {
            dmq::ThisThread::ThreadCheck();
            const auto t0 = dmq::Clock::now();
            const int n = Poll();
            if (n < 0)
                break;   // not running
            // A transport whose Receive() returns at once when idle would spin:
            // sleep a moment after an idle pass that didn't block
            if (n == 0 && (dmq::Clock::now() - t0) < std::chrono::milliseconds(1))
                dmq::ThisThread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    void PollTick()
    {
        if (m_stopping.load(std::memory_order_acquire))
            return;
        Poll();
    }

    void ProcessMonitor()
    {
        m_tickSupervisor.Tick();
        if (m_stopping.load(std::memory_order_acquire))
            return;
        m_monitor.Process();
        m_services.ProcessTimeouts();
        SuperviseLink();
    }

    static bool TransportConnectedThunk(void* self)
    {
        return static_cast<LinkNode*>(self)->TransportConnected();
    }

    bool TransportConnected()
    {
        if constexpr (detail::HasIsConnected<Transport>::value) {
            return m_transport.IsConnected();
        } else {
            return true;   // no connection concept (UART, CAN, shared memory): heartbeats tell
        }
    }

    /// @brief Heartbeats, link state and reconnects. Send thread, every monitor period.
    void SuperviseLink()
    {
        uint32_t hbIntervalMs = 0;
        uint32_t hbTimeoutMs = 0;
        uint32_t retryMs = 0;
        dmq::UnicastDelegate<int()> reopen;
        {
            dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            hbIntervalMs = m_hbIntervalMs;
            hbTimeoutMs = m_hbTimeoutMs;
            retryMs = m_retryIntervalMs;
            reopen = m_reopen;
        }
        uint32_t now = detail::LinkNowMs();

        if (hbIntervalMs > 0u && static_cast<uint32_t>(now - m_lastHbSentMs) >= hbIntervalMs) {
            m_lastHbSentMs = now;
            const int rc = m_hbDispatcher.Dispatch(m_hbWriter, LINK_HEARTBEAT_REMOTE_ID);   // unreliable; numbered from the shared Dispatcher sequence
            // Reported once when sending starts failing, not every interval
            if (rc != 0 && !m_hbFailing)
                detail::ReportHeartbeatFailed("LinkNode", m_peerName.c_str(), rc);
            m_hbFailing = (rc != 0);
        }

        const bool connected = TransportConnected();
        bool fresh = true;
        if (hbIntervalMs > 0u) {
            // Signed age: the receive thread can stamp a frame after `now` was
            // read (the heartbeat send above takes time). Unsigned, that newer
            // stamp wraps to ~49 days and a busy link looks silent.
            // RxSeen() first: the receive thread stores the time, then the
            // flag, so a flag seen set comes with at least that frame's time
            const bool seen = m_rxTap.RxSeen();
            now = detail::LinkNowMs();
            const int32_t age = static_cast<int32_t>(now - m_rxTap.LastRxMs());
            fresh = seen && age <= static_cast<int32_t>(hbTimeoutMs);
        }
        const bool up = connected && fresh;

        if (up != m_linkUp.load(std::memory_order_acquire)) {
            m_linkUp.store(up, std::memory_order_release);
            if (up) {
                DMQ_LOG_INF("LinkNode", "[%s] link up", m_peerName.c_str());
                m_reopenAttempts = 0;
            } else if (!connected) {
                DMQ_LOG_WRN("LinkNode", "[%s] link down: transport disconnected", m_peerName.c_str());
            } else {
                DMQ_LOG_WRN("LinkNode", "[%s] link down: nothing received for %u ms",
                            m_peerName.c_str(), static_cast<unsigned>(hbTimeoutMs));
            }
            if (!up) {
                m_lastReopenMs = now;
                m_reopenWaitMs = 0;               // first reconnect attempt at once
                // Up again only once a new frame arrives: the 32-bit age of the
                // last one wraps after ~24.8 days of silence and would look fresh
                m_rxTap.ResetRx();
            }
            OnLinkStateChanged(m_peerName, up);
        }

        if (!up && reopen && static_cast<uint32_t>(now - m_lastReopenMs) >= m_reopenWaitMs) {
            ++m_reopenAttempts;
            // A connect may block for a while: it gets the full watchdog
            // timeout, and so does the rest of this pass after it
            dmq::ThisThread::ThreadCheck();
            const int rc = reopen();
            dmq::ThisThread::ThreadCheck();
            now = detail::LinkNowMs();
            m_lastReopenMs = now;
            if (rc == 0) {
                DMQ_LOG_INF("LinkNode", "[%s] transport reopened (attempt %u)",
                            m_peerName.c_str(), static_cast<unsigned>(m_reopenAttempts));
                m_rxTap.ResetRx();                        // up again once the peer is heard
                m_lastHbSentMs = now - hbIntervalMs;      // and greet it at once
                // Give the new connection a heartbeat timeout to hear the peer
                // before tearing it down for another attempt
                m_reopenWaitMs = (hbTimeoutMs > retryMs) ? hbTimeoutMs : retryMs;
            } else {
                m_reopenWaitMs = retryMs;
            }
            if (rc != 0 && (m_reopenAttempts == 1u || (m_reopenAttempts % 30u) == 0u)) {
                // Rate-limited: the first failure, then every 30th
                DMQ_LOG_WRN("LinkNode", "[%s] reopen failed (rc=%d, attempt %u), retrying every %u ms",
                            m_peerName.c_str(), rc, static_cast<unsigned>(m_reopenAttempts),
                            static_cast<unsigned>(retryMs));
            }
        }
    }

    void HandleCapExceeded(size_t n)
    {
        DMQ_LOG_WRN("LinkNode", "[%s] cap exceeded (%lu unacked messages)",
                    m_peerName.c_str(), static_cast<unsigned long>(n));
        OnPeerCapExceeded(m_peerName, n);
    }

    void HandlePendingExceeded(size_t n)
    {
        DMQ_LOG_WRN("LinkNode", "[%s] pending exceeded (%lu entries remain)",
                    m_peerName.c_str(), static_cast<unsigned long>(n));
        OnPeerPendingExceeded(m_peerName, n);
    }

    void HandleSendStatus(dmq::DelegateRemoteId id, uint16_t seq, TransportMonitor::Status status)
    {
        if (status == TransportMonitor::Status::TIMEOUT) {
            DMQ_LOG_WRN("LinkNode", "[%s] send TIMEOUT id=%u seq=%u (retry pending)",
                        m_peerName.c_str(), static_cast<unsigned>(id), static_cast<unsigned>(seq));
        }
        OnPeerSendStatus(m_peerName, id, seq, status);
    }

    void HandleDeliveryFailed(dmq::DelegateRemoteId id, uint16_t seq)
    {
        DMQ_LOG_ERR("LinkNode", "[%s] delivery failed id=%u seq=%u (retries exhausted)",
                    m_peerName.c_str(), static_cast<unsigned>(id), static_cast<unsigned>(seq));
        OnDeliveryFailed(m_peerName, id, seq);
    }

    void HandleDuplicateDropped(dmq::DelegateRemoteId id, uint16_t seq, uint8_t nodeId)
    {
        OnDuplicateDropped(id, seq, nodeId);
    }

    void HandleSendDropped(size_t depth)
    {
        OnSendDropped(depth);
    }

    Transport                       m_transport;
    detail::LinkRxTap               m_rxTap;       // m_rxParticipant reads through it
    TransportMonitor                m_monitor;
    RetryMonitor                    m_retry;       // Init(m_transport, m_monitor)
    ReliableTransport               m_reliable;    // Init(m_transport, m_retry)

    std::shared_ptr<Participant>    m_rxParticipant;
    std::shared_ptr<Participant>    m_reliableParticipant;
    std::shared_ptr<Participant>    m_unreliableParticipant;
    std::atomic<bool>               m_stopping{ false };

    std::array<IncomingTopic, MaxTopics> m_inTopics{};
    size_t m_inCount = 0;
    std::array<OutgoingTopic, MaxTopics> m_outTopics{};
    size_t m_outCount = 0;

    // Declared before m_sendThread/m_recvThread so their buffers outlive the threads.
    std::array<char, THREAD_NAME_LEN> m_txName{};
    std::array<char, THREAD_NAME_LEN> m_rxName{};
    dmq::os::Thread         m_sendThread;
    dmq::os::Thread         m_recvThread;
    bool                    m_ownRecvThread = false;
    dmq::util::Timer        m_recvTimer;
    dmq::util::Timer        m_monitorTimer;
    dmq::util::TickSupervisor m_tickSupervisor;   // on m_sendThread only
    dmq::ScopedConnection   m_recvConn;
    dmq::ScopedConnection   m_monitorConn;
    dmq::ScopedConnection   m_rxErrorConn;
    dmq::ScopedConnection   m_dupDroppedConn;
    dmq::ScopedConnection   m_capConn;
    dmq::ScopedConnection   m_pendingConn;
    dmq::ScopedConnection   m_sendStatusConn;
    dmq::ScopedConnection   m_deliveryFailedConn;

    dmq::xstring            m_peerName;

    // Link supervision. Settings guarded by m_mutex; the rest is touched only
    // on the send thread (SuperviseLink()) or in Start() before it runs.
    std::atomic<bool>           m_linkUp{ false };
    uint32_t                    m_hbIntervalMs = 0;
    uint32_t                    m_hbTimeoutMs = 0;
    uint32_t                    m_retryIntervalMs = 1000;
    dmq::UnicastDelegate<int()> m_reopen;
    dmq::Dispatcher             m_hbDispatcher;    // heartbeats share the global sequence counter
    dmq::ByteWriter             m_hbWriter;        // empty payload
    uint32_t                    m_lastHbSentMs = 0;
    bool                        m_hbFailing = false;        // send thread only
    uint32_t                    m_lastReopenMs = 0;
    uint32_t                    m_reopenWaitMs = 0;
    uint32_t                    m_reopenAttempts = 0;

    bool                    m_running = false;
    bool                    m_stoppingInProgress = false;
    uintptr_t               m_stopper = 0;               // under m_mutex: the thread (CurrentKey()) in Stop()
    int                     m_pollsInFlight = 0;         // under m_mutex: Poll() calls in progress
    uintptr_t               m_pollOwner = 0;             // under m_mutex: the last caller's ThisThread::CurrentKey()
    mutable dmq::RecursiveMutex m_mutex;

    // Last: destroyed first, while the participants and transports it uses exist.
    ServiceLink             m_services;
};

} // namespace dmq::databus

#endif // DMQ_LINK_NODE_H
