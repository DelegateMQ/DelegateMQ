#ifndef DMQ_SPY_REPORTER_H
#define DMQ_SPY_REPORTER_H

/// @file SpyReporter.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Sends this node's DataBus traffic to dmq-spy through any DelegateMQ
/// transport, so an embedded target shows up in the spy as itself, with its
/// own clock, next to the desktop nodes.
///
/// @details Every message published on (or received into) this node's DataBus
/// reaches DataBus::Monitor() as a SpyPacket: topic, stringified value
/// (DataBus::RegisterStringifier(), "?" without one) and timestamp. SpyReporter
/// queues each one to its own thread, adds this node's name and sends it as
/// one message with remote ID SPY_REMOTE_ID through the transport given to
/// Start() -- typically a UDP transport (the port's UdpTransport, Type::PUB)
/// aimed at dmq-spy's port (9999 by default). The desktop tools' SpyBridge
/// (tools/bridge/spy) is a front end to this class.
///
/// Usage:
/// @code
/// dmq::transport::UdpTransport spyTransport;
/// spyTransport.Create(dmq::transport::UdpTransport::Type::PUB, "192.168.0.123", 9999);
/// static dmq::databus::SpyReporter spy;
/// spy.GetThread().SetCoreAffinity(1u << 0);    // optional, before Start()
/// spy.Start(spyTransport, "Controller");
/// @endcode
///
/// Costs: while a bridge (any DataBus::Monitor() subscriber) is attached, each
/// publish stringifies its value on the publishing thread, then queues a copy
/// to the bridge's thread, which serializes and sends it. Nothing is ever
/// sent from the publishing thread.
///
/// Never stalls the application: the bridge's queue drops when full
/// (FullPolicy::DROP), and a failed send is dropped too. Every drop is counted
/// (GetDropped()) and reported (OnDropped). Packets are UNRELIABLE: no ACK,
/// no retry.
///
/// A topic, value or node name longer than DIAG_STRING_CAP (1024 bytes, or
/// DMQ_SERIALIZE_MAX_STRING_SIZE if smaller; SpyPacket.h) is cut to it and
/// ends "...": the consoles reject a longer string. Each cut is counted
/// (GetTruncated()) and reported (ReporterError::TRUNCATED).
///
/// One transport per bridge, used only by the bridge: Send() runs on the
/// bridge's thread. The bridge also numbers its messages with a counter of its
/// own, from 0, not the Dispatcher's. On a transport shared with application
/// traffic, an ACK from a receiver (every DelegateMQ node ACKs what it
/// receives) for one of its messages could clear the application's pending
/// reliable message with the same sequence number, reporting a delivery that
/// never happened (docs/WIRE-PROTOCOL.md section 2.4).
///
/// Lifetime: the DataBus::Monitor() connection calls the bridge through a raw
/// pointer, and Stop() can't wait for a publish already delivering to it on
/// another thread. Make it static (as in the example), or destroy it only once
/// nothing publishes.

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/extras/databus/DataBus.h"
#include "delegate-mq/extras/databus/SpyPacket.h"
#include "delegate-mq/port/os/OsThread.h"
#include "delegate-mq/port/transport/common/ITransport.h"
#include "delegate-mq/port/serialize/serialize/msg_serialize.h"
#include "delegate-mq/port/os/common/HangGuard.h"

#include <atomic>
#include <cstdint>
#include <optional>

#if !defined(DMQ_HAS_THREADING)
    #error "SpyReporter sends on its own thread: it needs a thread port (DMQ_THREAD_*)"
#endif

namespace dmq::databus {

class SpyReporter {
public:
    /// @param queueSize Messages that may wait to be sent; beyond it new ones
    ///        are dropped (default DMQ_SPY_REPORTER_QUEUE_SIZE).
    explicit SpyReporter(size_t queueSize = dmq::SPY_REPORTER_QUEUE_SIZE)
        : m_thread("SpyReporter", queueSize, dmq::os::FullPolicy::DROP)
    {
        m_thread.SetDroppedHandler(dmq::MakeDelegate(this, &SpyReporter::OnQueueFull));
    }

    ~SpyReporter() { Stop(); }

    SpyReporter(const SpyReporter&) = delete;
    SpyReporter& operator=(const SpyReporter&) = delete;

    /// @brief The bridge's thread, to set its priority, stack or core
    ///        (SetCoreAffinity()) before Start().
    dmq::os::Thread& GetThread() { return m_thread; }

    /// @brief Start sending this node's DataBus traffic through transport.
    /// @param transport A transport that sends to dmq-spy (e.g. a PUB UDP
    ///        transport to the PC's port 9999). Must outlive the bridge, or
    ///        Stop(); only the bridge's thread sends on it.
    /// @param nodeId This node's name, shown as the sender in dmq-spy.
    /// @param watchdog Optional watchdog timeout for the bridge's thread
    ///        (Thread::CreateThread()); none by default.
    /// @note With a watchdog, a bridge thread stuck in Send() (a transport that
    ///       blocks) for longer than the timeout is a hung thread, handled like
    ///       any other: Thread::WatchdogCheckAll() faults. Leave it off if a
    ///       diagnostic must never stop the system.
    /// @return false if the thread could not be created, or a Stop() is
    ///         still running on another thread. True at once if already
    ///         running, with every argument ignored: Stop() first to change one.
    /// @note A nodeId longer than DIAG_STRING_CAP is cut to it, and reported
    ///       (ReporterError::TRUNCATED).
    bool Start(dmq::transport::ITransport& transport, const char* nodeId,
               std::optional<dmq::Duration> watchdog = std::nullopt)
    {
        bool cut = false;
        {
            dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            if (m_running)
                return true;
            if (m_stopping)
                return false;   // its thread is still exiting
            m_transport = &transport;
            m_nodeId = nodeId ? nodeId : "";
            cut = CapDiagString(m_nodeId);
            if (!m_thread.CreateThread(watchdog))
                return false;
            m_monitorConn = DataBus::Monitor(dmq::MakeDelegate(this, &SpyReporter::OnPacket), &m_thread);
            m_running = true;
        }
        // Outside m_mutex: the error handler may call Stop() or Report()
        if (cut)
            Truncated(1u);
        return true;
    }

    /// @brief Stop sending: unsubscribe and exit the thread, which first sends
    ///        the packets already queued (ExitPolicy::DRAIN); packets reported
    ///        after this call are dropped and counted. Start() may be called
    ///        again afterwards.
    /// @note Waits for a Report() still dispatching on another thread, so not
    ///       from an OnDropped or error handler that a Report() runs: it would
    ///       wait for itself.
    void Stop()
    {
        bool otherStop = false;
        {
            dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            if (m_stopping) {
                otherStop = true;
            } else {
                if (!m_running)
                    return;
                // First, so a Report() after this point drops instead of dispatching
                // to a thread that is exiting (Report() takes m_mutex too)
                m_running = false;
                m_stopping = true;
                m_monitorConn.Disconnect();
            }
        }
        if (otherStop) {
            WaitForOtherStop();
            return;
        }
        // A Report() past its check dispatches with m_mutex released: let it
        // finish before the thread exits
        // Bounded: faults after dmq::HANG_TIMEOUT with no Report() leaving
        // (HangWait::IDLE_WAIT, see HangGuard.h)
        dmq::detail::HangDeadline deadline;
        for (;;) {
            uint32_t progress;
            {
                dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
                if (m_reportsInFlight == 0)
                    break;
                progress = static_cast<uint32_t>(m_reportsInFlight);
            }
            // Outside m_mutex: the error and log handlers may report here
            if (deadline.Expired(progress))
                DMQ_HUNG_WAIT("SpyReporter", dmq::HangWait::IDLE_WAIT);
            dmq::ThisThread::sleep_for(std::chrono::milliseconds(1));
        }
        // Outside m_mutex: the thread may be in a drop's error handler
        // (dmq::ReportError()), which must not wait on a Report() or Start()
        // blocked on m_mutex while this waits for the thread
        m_thread.ExitThread();
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        m_stopping = false;
    }

    /// @brief Send one message that isn't DataBus traffic, e.g. a log line
    ///        (SpyLogSink): shown in dmq-spy like any message, on topic, from
    ///        this node. Any thread (not an interrupt). Queued to the bridge's
    ///        thread like DataBus traffic, and dropped and counted if the queue
    ///        is full, the bridge isn't running, or it comes from the bridge's
    ///        own thread.
    /// @param topic e.g. "log/ERR/Pump"
    /// @param value the text shown in dmq-spy's value column
    /// @param timestampUs when it happened, microseconds of dmq::Clock (as
    ///        DataBus stamps its messages, so the two sort together)
    void Report(const char* topic, const char* value, uint64_t timestampUs)
    {
        // From the bridge's own thread (a log line from inside Send()): dropped.
        // Sending it would queue a packet behind the one being sent, and its own
        // send could log again: a loop.
        if (OnOwnThread()) {
            Drop();
            return;
        }
        bool running = false;
        {
            dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            running = m_running.load();
            if (running)
                ++m_reportsInFlight;    // Stop() waits for it before exiting the thread
        }
        // Dropped, and dispatched, with m_mutex released: a full queue runs
        // Drop() here (dmq::ReportError(), OnDropped), whose handlers may take
        // the application's own locks. The dispatch never blocks (FullPolicy::DROP).
        if (!running) {
            Drop();
            return;
        }
        dmq::MakeDelegate(this, &SpyReporter::OnPacket, m_thread)(
            SpyPacket(topic ? topic : "", value ? value : "", timestampUs));
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        --m_reportsInFlight;
    }

    /// @brief Packets sent so far.
    uint32_t GetSent() const { return m_sent.load(); }

    /// @brief Packets dropped so far: queue full, or the send failed.
    uint32_t GetDropped() const { return m_dropped.load(); }

    /// @brief Strings cut to DIAG_STRING_CAP so far (topics, values, the node
    ///        name), each sent ending "...".
    uint32_t GetTruncated() const { return m_truncated.load(); }

    /// @brief Fired on every dropped packet with the total dropped so far.
    /// @note Fires on the publishing thread when the queue is full, on the
    ///       bridge's thread when a send fails. Keep handlers short; rate-limit
    ///       any logging.
    dmq::Signal<void(uint32_t)> OnDropped;

private:
    // Another thread's Stop() is waiting for the thread to exit: return once
    // it has, so the caller (a destructor) may free what the thread uses. Not
    // on the reporter's own thread, which that Stop() is waiting for.
    // Not bounded here: that Stop()'s ExitThread() is (DMQ_HANG_TIMEOUT_MS,
    // restarting while the thread finishes messages), so this ends once that
    // does. A second limit, with no view of the thread's progress, could fault
    // during an ExitPolicy::DRAIN that is still moving.
    void WaitForOtherStop()
    {
        if (OnOwnThread())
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

    // True on the bridge's thread
    bool OnOwnThread() const
    {
        return dmq::ThisThread::GetCurrent() == static_cast<const dmq::IThread*>(&m_thread);
    }

    // Bridge thread: add the node name, serialize, send as one message
    void OnPacket(const SpyPacket& packet)
    {
        SpyPacket out = packet;
        out.nodeId = m_nodeId;     // already cut, by Start()
        const uint32_t cuts = (CapDiagString(out.topic) ? 1u : 0u) + (CapDiagString(out.value) ? 1u : 0u);
        if (cuts != 0u)
            Truncated(cuts);

        m_writer.reset();
        m_serialize.write(m_writer, out);
        if (!m_writer.good()) {
            Drop();
            return;
        }

        dmq::transport::DmqHeader header;
        header.SetId(SPY_REMOTE_ID);
        header.SetSeqNum(m_seqNum++);
        if (m_transport->Send(m_writer, header) != 0) {
            Drop();
            return;
        }
        dmq::detail::LockedAdd<SpyReporter>(m_sent, 1u);
    }

    // Publishing thread: the bridge's queue was full (FullPolicy::DROP)
    void OnQueueFull(size_t /*queueDepth*/) { Drop(); }

    void Drop() {
        const uint32_t total = dmq::detail::LockedAdd<SpyReporter>(m_dropped, 1u);
        dmq::ReportError(dmq::ErrorSource::REPORTER, static_cast<int>(dmq::ReporterError::DROPPED), static_cast<int>(total), 0, 0, "SpyReporter");
        OnDropped(total);
    }

    // Any thread, no lock held: count and report strings cut to DIAG_STRING_CAP
    void Truncated(uint32_t count) {
        const uint32_t total = dmq::detail::LockedAdd<SpyReporter>(m_truncated, count);
        dmq::ReportError(dmq::ErrorSource::REPORTER, static_cast<int>(dmq::ReporterError::TRUNCATED), static_cast<int>(total), 0, 0, "SpyReporter");
    }

    dmq::os::Thread m_thread;
    dmq::ScopedConnection m_monitorConn;
    dmq::transport::ITransport* m_transport = nullptr;
    dmq::xstring m_nodeId;
    ::serialize m_serialize;         // bridge thread only
    dmq::ByteWriter m_writer;        // bridge thread only; keeps its capacity
    uint16_t m_seqNum = 0;           // bridge thread only
    std::atomic<uint32_t> m_sent{0};
    std::atomic<uint32_t> m_dropped{0};
    std::atomic<uint32_t> m_truncated{0};
    std::atomic<bool> m_running{false};    // under m_mutex; also read by Report()
    bool m_stopping = false;               // under m_mutex: Stop() waiting for the thread to exit
    uint32_t m_reportsInFlight = 0;        // under m_mutex: Report() calls dispatching
    dmq::RecursiveMutex m_mutex;
};

} // namespace dmq::databus

#endif // DMQ_SPY_REPORTER_H
