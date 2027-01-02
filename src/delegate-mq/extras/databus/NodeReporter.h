#ifndef DMQ_NODE_REPORTER_H
#define DMQ_NODE_REPORTER_H

/// @file NodeReporter.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Reports this node to DelegateMQ's diagnostic consoles through any
/// DelegateMQ transport: heartbeats and health counters to dmq-monitor, thread
/// statistics to dmq-thread. An embedded target with a network shows up in
/// both as itself.
///
/// @details What it sends, each as one DelegateMQ message (NodePackets.h):
/// - Every heartbeat period (DMQ_NODE_REPORTER_HEARTBEAT_MS, 1 s by default):
///   a NodeInfoPacket (name, address, uptime, DataBus message count, topics
///   seen: as many as fit in DIAG_STRING_CAP, then "...+N" for
///   the N left out) and a NodeHealthPacket (DataBus errors, and the link problems of
///   whatever Watch() was given: ACK timeouts, abandoned messages, backlog
///   limits, with the most recent as text).
/// - With DMQ_DATABUS_TOOLS: every dmq::util::ThreadStatsPacket that
///   dmq::util::ThreadMonitor publishes (queue depth, dispatch latency per
///   registered thread). Register threads with ThreadMonitor::Register() and
///   call ThreadMonitor::Enable(); without DMQ_DATABUS_TOOLS there are none.
///
/// Usage:
/// @code
/// dmq::transport::UdpTransport transport;   // the port's UDP transport
/// transport.Create(dmq::transport::UdpTransport::Type::PUB, "239.1.1.1", 9998);
/// static dmq::databus::NodeReporter reporter;
/// reporter.Watch(networkNode);               // optional: its link health
/// reporter.Start(transport, "Controller", "192.168.0.241");
/// @endcode
/// dmq-monitor and dmq-thread share port 9998, each listening on the multicast
/// group 239.1.1.1: send to the group, not to one PC address, or only one of
/// the two receives it.
///
/// Costs: the DataBus message count and topic list come from
/// DataBus::Monitor(), so while a reporter (or any Monitor() subscriber) is
/// attached each publish stringifies its value; the reporter's part runs on
/// the publishing thread and is a counter and a set lookup under a mutex.
/// Sending happens on the reporter's own thread. Health counters are updated
/// on whichever thread reports the problem.
///
/// Never stalls the application: the reporter's queue (heartbeat ticks,
/// thread statistics) drops when full (FullPolicy::DROP), and a failed send is
/// dropped too. Every drop is counted (GetDropped()) and reported (OnDropped).
/// Messages are UNRELIABLE: no ACK, no retry. A lost heartbeat loses nothing,
/// since the counters are totals.
///
/// Every string it sends is at most DIAG_STRING_CAP bytes (1024, or
/// DMQ_SERIALIZE_MAX_STRING_SIZE if smaller; SpyPacket.h): the consoles reject
/// a longer one. A longer name is cut to it and ends "...", counted
/// (GetTruncated()) and reported (ReporterError::TRUNCATED).
///
/// One transport per reporter, used only by the reporter: Send() runs on the
/// reporter's thread. The reporter also numbers its messages with a counter of
/// its own, from 0, not the Dispatcher's. On a transport shared with
/// application traffic, an ACK from a receiver (every DelegateMQ node ACKs what
/// it receives) for one of its messages could clear the application's pending
/// reliable message with the same sequence number, reporting a delivery that
/// never happened (docs/WIRE-PROTOCOL.md section 2.4).
///
/// Lifetime: the reporter's DataBus, error and Watch() connections call it
/// through a raw pointer, and Stop() can't wait for a call already running on
/// a publishing or monitor thread. Make it static (as in the example), or
/// destroy it only once nothing publishes and the watched monitors are quiet.

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/extras/databus/DataBus.h"
#include "delegate-mq/extras/databus/NodePackets.h"
#include "delegate-mq/port/os/OsThread.h"
#include "delegate-mq/extras/util/Timer.h"
#include "delegate-mq/extras/util/TransportMonitor.h"
#include "delegate-mq/extras/util/RetryMonitor.h"
#if defined(DMQ_DATABUS_TOOLS)
#include "delegate-mq/extras/util/ThreadMonitor.h"
#include "delegate-mq/extras/util/ThreadMonitorSer.h"
#endif
#include "delegate-mq/port/transport/common/ITransport.h"
#include "delegate-mq/port/serialize/serialize/msg_serialize.h"

#include <array>
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <optional>

#if !defined(DMQ_HAS_THREADING)
    #error "NodeReporter sends on its own thread: it needs a thread port (DMQ_THREAD_*)"
#endif
#if defined(DMQ_DATABUS_TOOLS) && !defined(DMQ_DATABUS)
    #error "DMQ_DATABUS_TOOLS needs DMQ_DATABUS: NodeReporter and ThreadMonitor publish on the DataBus"
#endif

namespace dmq::databus {

#if defined(DMQ_ALLOCATOR)
namespace detail {
    /// @brief A static pool's blocks left at its peak
    inline uint32_t PoolBlocksLeft(const XallocPoolStats& p) {
        return p.capacity > p.peakBlocks ? p.capacity - p.peakBlocks : 0;
    }

    /// @brief A static pool dmq-monitor warns about (its PoolWarn()): 90% or
    /// more of its blocks at its peak, or one block or none left
    inline bool PoolNearFull(const XallocPoolStats& p) {
        if (p.capacity == 0)
            return false;
        return static_cast<uint64_t>(p.peakBlocks) * 10u >= static_cast<uint64_t>(p.capacity) * 9u ||
               (p.peakBlocks > 0 && PoolBlocksLeft(p) <= 1);
    }

    /// @brief Fill a health packet's pool fields from xalloc_get_pool_stats()
    /// entries: the peak bytes in all block sizes (clamped to 32 bits), and the
    /// static pool closest to faulting (a full pool faults on the next
    /// allocation): one dmq-monitor warns about (PoolNearFull()) first, then
    /// the highest peak against its size, then the fewest blocks left.
    /// Heap-backed entries (capacity 0) count toward the total only. No
    /// entries: the packet is left unchanged.
    inline void SelectPoolHealth(const XallocPoolStats* pools, size_t n, NodeHealthPacket& health)
    {
        if (pools == nullptr || n == 0)
            return;
        health.sources |= NodeHealthPacket::SRC_ALLOCATOR;
        uint64_t peakBytes = 0;
        const XallocPoolStats* fullest = nullptr;
        for (size_t i = 0; i < n; i++) {
            const XallocPoolStats& p = pools[i];
            peakBytes += static_cast<uint64_t>(p.peakBlocks) * p.blockSize;
            if (p.capacity == 0)
                continue;
            if (fullest == nullptr) {
                fullest = &p;
                continue;
            }
            // A pool dmq-monitor warns about comes first, then the higher
            // peak/capacity (compared without division: 32-bit values, no
            // overflow), then fewer blocks left
            const bool myWarn = PoolNearFull(p);
            const bool bestWarn = PoolNearFull(*fullest);
            const uint64_t mine = static_cast<uint64_t>(p.peakBlocks) * fullest->capacity;
            const uint64_t best = static_cast<uint64_t>(fullest->peakBlocks) * p.capacity;
            if (myWarn != bestWarn) {
                if (myWarn)
                    fullest = &p;
            } else if (mine > best || (mine == best && PoolBlocksLeft(p) < PoolBlocksLeft(*fullest))) {
                fullest = &p;
            }
        }
        health.poolPeakBytes = peakBytes > 0xFFFFFFFFu ? 0xFFFFFFFFu : static_cast<uint32_t>(peakBytes);
        if (fullest == nullptr)
            return;   // heap-backed: no fixed limit, the total only
        health.poolBlockSize = fullest->blockSize;
        health.poolPeak = fullest->peakBlocks;
        health.poolCapacity = fullest->capacity;
    }
} // namespace detail
#endif

class NodeReporter {
public:
    /// Signal connections Watch() can hold: a NetworkNode takes 4, a
    /// TransportMonitor 3, a RetryMonitor 1. Exceeding it faults
    /// (DMQ_NODE_REPORTER_MAX_WATCHES).
    static constexpr size_t MAX_WATCHES = dmq::NODE_REPORTER_MAX_WATCHES;

    /// @param queueSize Heartbeat ticks and thread statistics that may wait to
    ///        be sent; beyond it new ones are dropped (default
    ///        DMQ_NODE_REPORTER_QUEUE_SIZE).
    explicit NodeReporter(size_t queueSize = dmq::NODE_REPORTER_QUEUE_SIZE)
        : m_thread("NodeReporter", queueSize, dmq::os::FullPolicy::DROP)
    {
        m_thread.SetDroppedHandler(dmq::MakeDelegate(this, &NodeReporter::OnQueueFull));
    }

    ~NodeReporter() { Stop(); }

    NodeReporter(const NodeReporter&) = delete;
    NodeReporter& operator=(const NodeReporter&) = delete;

    /// @brief The reporter's thread, to set its priority, stack or core
    ///        (SetCoreAffinity()) before Start().
    dmq::os::Thread& GetThread() { return m_thread; }

    /// @brief Start reporting through transport.
    /// @param transport A transport that sends to the consoles (e.g. a PUB UDP
    ///        transport to 239.1.1.1:9998). Must outlive the reporter, or
    ///        Stop(); only the reporter's thread sends on it.
    /// @param nodeId This node's name in dmq-monitor and dmq-thread.
    /// @param ipAddress This node's address as text, shown by dmq-monitor and
    ///        part of its row key (with nodeId).
    /// @param hostname Shown by dmq-monitor; "" if the target has none.
    /// @param heartbeat Heartbeat period (default DMQ_NODE_REPORTER_HEARTBEAT_MS).
    ///        Needs Timer::ProcessTimers() running, as every Timer does.
    /// @param watchdog Optional watchdog timeout for the reporter's thread;
    ///        none by default. With one, a thread stuck in Send() faults like
    ///        any other hung thread (Thread::WatchdogCheckAll()).
    /// @return false if the thread could not be created, or a Stop() is
    ///         still running on another thread. True at once if already
    ///         running, with every argument ignored: Stop() first to change one.
    /// @note A nodeId, ipAddress or hostname longer than DIAG_STRING_CAP
    ///       (SpyPacket.h) is cut to it, and reported (ReporterError::TRUNCATED).
    bool Start(dmq::transport::ITransport& transport, const char* nodeId, const char* ipAddress,
               const char* hostname = "", dmq::Duration heartbeat = dmq::NODE_REPORTER_HEARTBEAT,
               std::optional<dmq::Duration> watchdog = std::nullopt)
    {
        uint32_t cuts = 0;
        bool started = false;
        {
            dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            started = StartLocked(transport, nodeId, ipAddress, hostname, heartbeat, watchdog, cuts);
        }
        // Outside m_mutex: the error handler may call Stop(). Only once
        // started: a failed Start() sends nothing
        if (started && cuts != 0u)
            Truncated(cuts);
        return started;
    }

    /// @brief Stop reporting: unsubscribe, drop all Watch() connections and
    ///        exit the thread. Start() may be called again afterwards.
    void Stop()
    {
        bool otherStop = false;
        {
            dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            otherStop = m_stopping;
            m_heartbeatTimer.Stop();
            m_timerConn.Disconnect();
            m_monitorConn.Disconnect();
            m_dataBusErrorConn.Disconnect();
#if defined(DMQ_DATABUS_TOOLS)
            m_threadStatsConn.Disconnect();
#endif
            for (size_t i = 0; i < m_watchCount; ++i)
                m_watchConns[i].Disconnect();
            m_watchCount = 0;
            AddSources(0, true);
            if (!otherStop) {
                if (!m_running)
                    return;
                m_running = false;
                m_stopping = true;
            }
        }
        if (otherStop) {
            WaitForOtherStop();
            return;
        }
        // Outside m_mutex: the thread may be in a drop's error handler
        // (dmq::ReportError()), which must not wait on a Watch() or Start()
        // blocked on m_mutex while this waits for the thread
        m_thread.ExitThread();
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        m_stopping = false;
    }

    /// @brief Report a TransportMonitor's ACK timeouts and limits in the health packet.
    /// @note May be called before or after Start(). The monitor must outlive
    ///       the reporter, or Stop().
    void Watch(dmq::util::TransportMonitor& monitor)
    {
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        AddSources(NodeHealthPacket::SRC_TRANSPORT);
        AddWatch(monitor.OnSendStatus.Connect(dmq::MakeDelegate(this, &NodeReporter::OnSendStatus)));
        AddWatch(monitor.OnCapExceeded.Connect(dmq::MakeDelegate(this, &NodeReporter::OnCapExceeded)));
        AddWatch(monitor.OnPendingExceeded.Connect(dmq::MakeDelegate(this, &NodeReporter::OnPendingExceeded)));
    }

    /// @brief Report a RetryMonitor's abandoned messages in the health packet.
    /// @note As Watch(TransportMonitor&).
    void Watch(dmq::util::RetryMonitor& monitor)
    {
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        AddSources(NodeHealthPacket::SRC_RETRY);
        AddWatch(monitor.OnDeliveryFailed.Connect(dmq::MakeDelegate(this, &NodeReporter::OnDeliveryFailed)));
    }

    /// @brief Report a dmq::databus::NetworkNode's link health, for all its peers.
    /// @details A template so this header doesn't need NetworkNode.h.
    /// @note As Watch(TransportMonitor&).
    template <typename NetworkNodeT>
    void Watch(NetworkNodeT& node)
    {
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        AddSources(NodeHealthPacket::SRC_TRANSPORT | NodeHealthPacket::SRC_RETRY);
        AddWatch(node.OnPeerSendStatus.Connect(dmq::MakeDelegate(this, &NodeReporter::OnPeerSendStatus)));
        AddWatch(node.OnDeliveryFailed.Connect(dmq::MakeDelegate(this, &NodeReporter::OnPeerDeliveryFailed)));
        AddWatch(node.OnPeerCapExceeded.Connect(dmq::MakeDelegate(this, &NodeReporter::OnPeerCapExceeded)));
        AddWatch(node.OnPeerPendingExceeded.Connect(dmq::MakeDelegate(this, &NodeReporter::OnPeerPendingExceeded)));
    }

    /// @brief Messages sent so far.
    uint32_t GetSent() const { return m_sent.load(); }

    /// @brief Messages dropped so far: queue full, serialization or send failed.
    uint32_t GetDropped() const { return m_dropped.load(); }

    /// @brief Strings cut to DIAG_STRING_CAP so far (the names given to
    ///        Start(), thread statistics' CPU and thread names), each sent
    ///        ending "...".
    uint32_t GetTruncated() const { return m_truncated.load(); }

    /// @brief Fired on every dropped message with the total dropped so far.
    /// @note Fires on the thread that queued (queue full) or on the reporter's
    ///       thread (send failed). Keep handlers short; rate-limit any logging.
    dmq::Signal<void(uint32_t)> OnDropped;

    /// DataBus topic ThreadMonitor publishes on (its default)
    static constexpr const char* THREAD_STATS_TOPIC = "ThreadStats";

private:
    using Status = dmq::util::TransportMonitor::Status;

    // Start()'s work, called with m_mutex held; cuts: how many of the names were cut to DIAG_STRING_CAP
    bool StartLocked(dmq::transport::ITransport& transport, const char* nodeId, const char* ipAddress,
                     const char* hostname, dmq::Duration heartbeat,
                     std::optional<dmq::Duration> watchdog, uint32_t& cuts)
    {
        if (m_running)
            return true;
        if (m_stopping)
            return false;   // its thread is still exiting
        m_transport = &transport;
        m_nodeId = nodeId ? nodeId : "";
        m_ipAddress = ipAddress ? ipAddress : "";
        m_hostname = hostname ? hostname : "";
        cuts = (CapDiagString(m_nodeId) ? 1u : 0u) + (CapDiagString(m_ipAddress) ? 1u : 0u)
             + (CapDiagString(m_hostname) ? 1u : 0u);
        m_start = dmq::Clock::now();
        m_msgCount = 0;
        m_dataBusErrors = m_sendTimeouts = m_deliveryFailures = m_capExceeded = m_pendingExceeded = 0;
        {
            dmq::LockGuard<dmq::Mutex> dataLock(m_dataMutex);
            m_topics.clear();
            m_lastEvent[0] = '\0';
        }

        if (!m_thread.CreateThread(watchdog))
            return false;

        // Message count and topics: on the publishing thread (no queueing)
        m_monitorConn = DataBus::Monitor(dmq::MakeDelegate(this, &NodeReporter::OnMonitor));
        // DataBus errors count toward health on every node, with no app code
        m_dataBusErrorConn = DataBus::SubscribeError(dmq::MakeDelegate(this, &NodeReporter::OnDataBusError));
#if defined(DMQ_DATABUS_TOOLS)
        // ThreadMonitor's statistics, forwarded on the reporter's thread. The
        // stringifier gives them readable values in dmq-spy too.
        // Owned by DataBus (a copy, not m_threadStatsSer): the process-wide bus
        // keeps it after this reporter is destroyed
        DataBus::RegisterSerializer<dmq::util::ThreadStatsPacket>(THREAD_STATS_TOPIC,
            std::shared_ptr<dmq::ISerializer<void(dmq::util::ThreadStatsPacket)>>(
                dmq::xmake_shared<dmq::util::ThreadStatsPacketSerializer>()));
        DataBus::RegisterStringifier<dmq::util::ThreadStatsPacket>(THREAD_STATS_TOPIC,
            dmq::MakeDelegate(&dmq::util::ThreadStatsPacketToString));
        m_threadStatsConn = DataBus::Subscribe<dmq::util::ThreadStatsPacket>(THREAD_STATS_TOPIC,
            dmq::MakeDelegate(this, &NodeReporter::OnThreadStats), &m_thread);
#endif
        m_timerConn = m_heartbeatTimer.OnExpired.Connect(
            dmq::MakeDelegate(this, &NodeReporter::OnHeartbeat, m_thread));
        m_heartbeatTimer.Start(heartbeat);
        m_running = true;
        return true;
    }

    // Another thread's Stop() is waiting for the thread to exit: return once
    // it has, so the caller (a destructor) may free what the thread uses. Not
    // on the reporter's own thread, which that Stop() is waiting for.
    // Not bounded here: that Stop()'s ExitThread() is (DMQ_HANG_TIMEOUT_MS,
    // restarting while the thread finishes messages), so this ends once that
    // does. A second limit, with no view of the thread's progress, could fault
    // during an ExitPolicy::DRAIN that is still moving.
    void WaitForOtherStop()
    {
        if (m_thread.IsCurrentThread())
            return;
        for (;;) {
            {
                dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
                if (!m_stopping)
                    return;
            }
            dmq::ThisThread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    // NodeHealthPacket::lastEvent with its NUL: 95 characters, or DIAG_STRING_CAP
    // if smaller (a longer one would lose the whole health packet)
    static constexpr size_t LAST_EVENT_SIZE = DIAG_STRING_CAP < 95 ? DIAG_STRING_CAP + 1 : 96;

    // --- Publishing thread ---------------------------------------------------

    void OnMonitor(const SpyPacket& packet)
    {
        dmq::detail::LockedAdd<NodeReporter>(m_msgCount, 1u);
        dmq::LockGuard<dmq::Mutex> lock(m_dataMutex);
        if (m_topics.find(packet.topic) == m_topics.end())
            m_topics.insert(packet.topic);
    }

    // --- Reporter thread -----------------------------------------------------

    void OnHeartbeat()
    {
        NodeInfoPacket info;
        info.nodeId = m_nodeId;
        info.hostname = m_hostname;
        info.ipAddress = m_ipAddress;
        info.totalMsgCount = m_msgCount.load();
        info.uptimeMs = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(dmq::Clock::now() - m_start).count());
        {
            // As many topics as fit in one diagnostic string, then ";...+N":
            // a longer one fails to serialize (or the consoles reject it), and
            // the whole packet is lost
            constexpr size_t BUDGET = DIAG_STRING_CAP;
            constexpr size_t TAIL_ROOM = 16;    // ";...+4294967295"
            static_assert(BUDGET > TAIL_ROOM, "DMQ_SERIALIZE_MAX_STRING_SIZE too small for the topic list");
            unsigned omitted = 0;
            dmq::LockGuard<dmq::Mutex> lock(m_dataMutex);
            for (const auto& topic : m_topics) {
                const size_t sep = info.topicsStr.empty() ? 0u : 1u;
                if (omitted == 0 && info.topicsStr.size() + sep + topic.size() + TAIL_ROOM <= BUDGET) {
                    if (sep != 0u)
                        info.topicsStr += ';';
                    info.topicsStr += topic;
                } else {
                    ++omitted;
                }
            }
            if (omitted != 0) {
                char tail[TAIL_ROOM];
                snprintf(tail, sizeof(tail), "%s...+%u", info.topicsStr.empty() ? "" : ";", omitted);
                info.topicsStr += tail;
            }
        }
        m_writer.reset();
        m_serialize.write(m_writer, info);
        Send(NODE_INFO_REMOTE_ID);

        NodeHealthPacket health;
        health.nodeId = m_nodeId;
        health.ipAddress = m_ipAddress;
        health.dataBusErrors = m_dataBusErrors.load();
        health.sendTimeouts = m_sendTimeouts.load();
        health.deliveryFailures = m_deliveryFailures.load();
        health.capExceeded = m_capExceeded.load();
        health.pendingExceeded = m_pendingExceeded.load();
        {
            dmq::LockGuard<dmq::Mutex> lock(m_dataMutex);
            health.sources = m_sources;
            health.lastEvent = m_lastEvent;
        }
#if defined(DMQ_ALLOCATOR)
        FillPoolHealth(health);
#endif
        m_writer.reset();
        m_serialize.write(m_writer, health);
        Send(NODE_HEALTH_REMOTE_ID);
    }

#if defined(DMQ_ALLOCATOR)
    /// The fixed-block allocator's peak use in bytes, and with static pools the
    /// fullest pool by its peak against its size: the one closest to faulting
    /// (a full pool faults on the next allocation)
    static void FillPoolHealth(NodeHealthPacket& health)
    {
        XallocPoolStats pools[dmq::XALLOC_MAX_POOLS];
        const size_t n = xalloc_get_pool_stats(pools, dmq::XALLOC_MAX_POOLS);
        detail::SelectPoolHealth(pools, n, health);
    }
#endif

#if defined(DMQ_DATABUS_TOOLS)
    void OnThreadStats(const dmq::util::ThreadStatsPacket& packet)
    {
        m_writer.reset();
        // A thread without a CPU name (the Thread constructor's cpuName,
        // and every thread the library creates itself: NetworkNode, the
        // reporters) is grouped under this node in dmq-thread
        const bool rename = packet.cpu_name.empty() && !m_nodeId.empty();
        if (rename || packet.cpu_name.size() > DIAG_STRING_CAP || packet.thread_name.size() > DIAG_STRING_CAP) {
            dmq::util::ThreadStatsPacket named = packet;
            if (rename)
                named.cpu_name = m_nodeId;      // already cut, by Start()
            const uint32_t cuts = (CapDiagString(named.cpu_name) ? 1u : 0u)
                                + (CapDiagString(named.thread_name) ? 1u : 0u);
            if (cuts != 0u)
                Truncated(cuts);
            m_threadStatsSer.Write(m_writer, named);
        } else {
            m_threadStatsSer.Write(m_writer, packet);
        }
        Send(THREAD_STATS_REMOTE_ID);
    }
#endif

    // m_writer holds the serialized packet
    void Send(uint16_t remoteId)
    {
        if (!m_writer.good()) {
            Drop();
            return;
        }
        dmq::transport::DmqHeader header;
        header.SetId(remoteId);
        header.SetSeqNum(m_seqNum++);
        if (m_transport->Send(m_writer, header) != 0) {
            Drop();
            return;
        }
        dmq::detail::LockedAdd<NodeReporter>(m_sent, 1u);
    }

    // --- Any thread ----------------------------------------------------------

    void OnQueueFull(size_t /*queueDepth*/) { Drop(); }
    void Drop() {
        const uint32_t total = dmq::detail::LockedAdd<NodeReporter>(m_dropped, 1u);
        dmq::ReportError(dmq::ErrorSource::REPORTER, static_cast<int>(dmq::ReporterError::DROPPED), static_cast<int>(total), 0, 0, "NodeReporter");
        OnDropped(total);
    }

    // Any thread, no lock held: count and report strings cut to DIAG_STRING_CAP
    void Truncated(uint32_t count) {
        const uint32_t total = dmq::detail::LockedAdd<NodeReporter>(m_truncated, count);
        dmq::ReportError(dmq::ErrorSource::REPORTER, static_cast<int>(dmq::ReporterError::TRUNCATED), static_cast<int>(total), 0, 0, "NodeReporter");
    }

    // What the health packet reports on (NodeHealthPacket::SRC_*)
    void AddSources(uint32_t bits, bool reset = false)
    {
        dmq::LockGuard<dmq::Mutex> lock(m_dataMutex);
        if (reset)
            m_sources = NodeHealthPacket::SRC_DATABUS;
        m_sources |= bits;
    }

    void AddWatch(dmq::ScopedConnection&& conn)
    {
        DMQ_ASSERT_TRUE(m_watchCount < MAX_WATCHES);    // see MAX_WATCHES
        m_watchConns[m_watchCount++] = std::move(conn);
    }

    void OnDataBusError(const dmq::xstring& topic, dmq::DelegateError error)
    {
        dmq::detail::LockedAdd<NodeReporter>(m_dataBusErrors, 1u);
        SetLastEvent("DataBus error %d on %s", static_cast<int>(error), topic.c_str());
    }

    void OnSendStatus(dmq::DelegateRemoteId id, uint16_t seq, Status status)
    {
        if (status == Status::TIMEOUT)
            RecordTimeout("", id, seq);
    }
    void OnPeerSendStatus(const dmq::xstring& peer, dmq::DelegateRemoteId id, uint16_t seq, Status status)
    {
        if (status == Status::TIMEOUT)
            RecordTimeout(peer.c_str(), id, seq);
    }
    void OnDeliveryFailed(dmq::DelegateRemoteId id, uint16_t seq) { RecordDeliveryFailure("", id, seq); }
    void OnPeerDeliveryFailed(const dmq::xstring& peer, dmq::DelegateRemoteId id, uint16_t seq)
    {
        RecordDeliveryFailure(peer.c_str(), id, seq);
    }
    void OnCapExceeded(size_t count) { RecordCapExceeded("", count); }
    void OnPeerCapExceeded(const dmq::xstring& peer, size_t count) { RecordCapExceeded(peer.c_str(), count); }
    void OnPendingExceeded(size_t remaining) { RecordPendingExceeded("", remaining); }
    void OnPeerPendingExceeded(const dmq::xstring& peer, size_t remaining)
    {
        RecordPendingExceeded(peer.c_str(), remaining);
    }

    void RecordTimeout(const char* peer, dmq::DelegateRemoteId id, uint16_t seq)
    {
        dmq::detail::LockedAdd<NodeReporter>(m_sendTimeouts, 1u);
        SetLastEvent("ACK timeout,%s%s id=%u seq=%u, retrying", *peer ? " " : "", peer,
                     static_cast<unsigned>(id), static_cast<unsigned>(seq));
    }
    void RecordDeliveryFailure(const char* peer, dmq::DelegateRemoteId id, uint16_t seq)
    {
        dmq::detail::LockedAdd<NodeReporter>(m_deliveryFailures, 1u);
        SetLastEvent("delivery failed,%s%s id=%u seq=%u, retries exhausted", *peer ? " " : "", peer,
                     static_cast<unsigned>(id), static_cast<unsigned>(seq));
    }
    void RecordCapExceeded(const char* peer, size_t count)
    {
        dmq::detail::LockedAdd<NodeReporter>(m_capExceeded, 1u);
        SetLastEvent("send rejected,%s%s %u messages unacknowledged", *peer ? " " : "", peer,
                     static_cast<unsigned>(count));
    }
    void RecordPendingExceeded(const char* peer, size_t remaining)
    {
        dmq::detail::LockedAdd<NodeReporter>(m_pendingExceeded, 1u);
        SetLastEvent("retry backlog,%s%s %u expired messages waiting", *peer ? " " : "", peer,
                     static_cast<unsigned>(remaining));
    }

#if defined(__GNUC__) || defined(__clang__)
    void SetLastEvent(const char* format, ...) __attribute__((format(__printf__, 2, 3)))
#else
    void SetLastEvent(const char* format, ...)
#endif
    {
        dmq::LockGuard<dmq::Mutex> lock(m_dataMutex);
        va_list args;
        va_start(args, format);
        vsnprintf(m_lastEvent, sizeof(m_lastEvent), format, args);
        va_end(args);
    }

    dmq::os::Thread m_thread;
    dmq::util::Timer m_heartbeatTimer;
    dmq::ScopedConnection m_timerConn;
    dmq::ScopedConnection m_monitorConn;
    dmq::ScopedConnection m_dataBusErrorConn;
#if defined(DMQ_DATABUS_TOOLS)
    dmq::ScopedConnection m_threadStatsConn;
    dmq::util::ThreadStatsPacketSerializer m_threadStatsSer;
#endif
    std::array<dmq::ScopedConnection, MAX_WATCHES> m_watchConns;
    size_t m_watchCount = 0;                            // m_mutex
    dmq::transport::ITransport* m_transport = nullptr;
    dmq::xstring m_nodeId;
    dmq::xstring m_ipAddress;
    dmq::xstring m_hostname;
    dmq::TimePoint m_start{};

    // Reporter thread only
    ::serialize m_serialize;
    dmq::ByteWriter m_writer;
    uint16_t m_seqNum = 0;

    // Any thread
    std::atomic<uint32_t> m_msgCount{0};
    std::atomic<uint32_t> m_dataBusErrors{0};
    std::atomic<uint32_t> m_sendTimeouts{0};
    std::atomic<uint32_t> m_deliveryFailures{0};
    std::atomic<uint32_t> m_capExceeded{0};
    std::atomic<uint32_t> m_pendingExceeded{0};
    std::atomic<uint32_t> m_sent{0};
    std::atomic<uint32_t> m_dropped{0};
    std::atomic<uint32_t> m_truncated{0};

    dmq::Mutex m_dataMutex;                             // m_topics, m_sources, m_lastEvent
    dmq::xset<dmq::xstring> m_topics;
    uint32_t m_sources = NodeHealthPacket::SRC_DATABUS;
    char m_lastEvent[LAST_EVENT_SIZE] = {};

    bool m_running = false;                             // m_mutex
    bool m_stopping = false;                            // m_mutex: Stop() waiting for the thread to exit
    dmq::RecursiveMutex m_mutex;                        // Start/Stop/Watch
};

} // namespace dmq::databus

#endif // DMQ_NODE_REPORTER_H
