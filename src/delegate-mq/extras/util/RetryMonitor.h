#ifndef DMQ_RETRY_MONITOR_H
#define DMQ_RETRY_MONITOR_H

/// @file RetryMonitor.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2025.
///
/// @brief Automatic retransmission manager for DelegateMQ remote calls.

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/delegate/DelegateRemote.h"
#include "delegate-mq/port/transport/common/ITransport.h"
#include "delegate-mq/port/transport/common/DmqHeader.h"
#include "TransportMonitor.h"
#include <atomic>
#include <cstdint>

namespace dmq::util {

/// @brief Automatic retransmission manager for DelegateMQ remote calls.
///
/// @details
/// The RetryMonitor acts as a reliability decorator for any ITransport implementation.
/// It bridges the gap between detection (TransportMonitor) and recovery (Physical Transport).
///
/// ### Core Responsibilities
/// 1. **Data Persistence**: Stores the fully serialized binary payload of every outgoing
///    remote delegate call, indexed by its Sequence Number (alone, as TransportMonitor:
///    an ACK carries no remote ID).
/// 2. **Timeout Handling**: Subscribes to the `TransportMonitor::OnSendStatus` signal.
/// 3. **Automatic Recovery**: If a TIMEOUT status is received, it decrements the retry 
///    counter and re-submits the exact binary packet to the transport.
/// 4. **Cleanup**: Discards stored packets upon SUCCESS (ACK received) or when 
///    `maxRetries` is exhausted.
///
/// ### Sequence Number Integrity
/// Retries use the **original** sequence number. This allows the Receiver to perform
/// idempotency checks (filtering out duplicate calls if an ACK was lost but the
/// function was already executed).
///
/// @note DataBus Participant (and NetworkNode/LinkNode), RemoteDispatcher and the
/// interop DLL filter duplicates (dmq::util::DuplicateFilter). A receive loop an
/// application runs itself for a plain remote delegate or RemoteChannel delivers a
/// retry whose ACK was lost a second time, unless it checks the header with a
/// DuplicateFilter before invoking the endpoint.
///
/// ### Reentrancy Note
/// This class calls `ITransport::Send()`. If the underlying transport (e.g., SerialTransport)
/// routes its high-level `Send()` back into this monitor, the transport MUST implement 
/// a reentrancy guard to prevent infinite recursion.
///
/// ### Send failures
/// A failed first send (TransportMonitor::Add() or ITransport::Send()) abandons the
/// message at once: SendWithRetry() returns -1 and OnDeliveryFailed fires. A failed
/// retry send does the same by default. With SetRetryOnSendFailure(true) (LinkNode
/// sets it when reconnecting is on) a failed retry send uses up its attempt and the
/// message waits for the next timeout, so a short outage (a TCP reconnect, a full
/// buffer) doesn't lose it while retries remain.
class RetryMonitor 
{
    XALLOCATOR
public:
    /// @brief Name sent as ErrorEvent::name with this monitor's reports
    ///        (NetworkNode and LinkNode set the peer name). Call before use.
    void SetName(const char* name) { m_name.Set(name); }

    /// @brief Storage for a message that might need retransmission.
    struct RetryEntry {
        dmq::xstring packetData;    ///< The raw serialized arguments
        dmq::transport::DmqHeader header;           ///< Original metadata (ID, SeqNum, etc.)
        int attemptsRemaining = 0;  ///< Counter for retry budget
        bool isSent = false;        ///< Flag to prevent TOCTOU races
    };

    /// Signal emitted when a message is permanently abandoned: a send attempt
    /// failed (TransportMonitor::Add() or ITransport::Send(); a failed retry send
    /// only without SetRetryOnSendFailure()) or the message exhausted its retry
    /// budget without being ACKed. Once per message. A send rejected because its sequence
    /// number is still in use by an earlier in-flight message is reported only by
    /// SendWithRetry()'s -1 return. Subscribers receive: (remoteId, seqNum);
    /// no further retries or status callbacks will occur for this seqNum.
    /// Fired outside the internal lock so subscribers may call back into RetryMonitor safely.
    dmq::Signal<void(dmq::DelegateRemoteId, uint16_t)> OnDeliveryFailed;

    RetryMonitor() = default;

    /// @brief Constructor
    /// @param transport The underlying transport to use for re-sending.
    /// @param monitor The monitor that detects the timeouts.
    /// @param maxRetries Number of retries before giving up.
    ///        Default is dmq::RETRY_MONITOR_MAX_RETRIES (DMQ_RETRY_MONITOR_MAX_RETRIES,
    ///        DelegateMQConfig_Default.h).
    RetryMonitor(dmq::transport::ITransport& transport, TransportMonitor& monitor,
                 int maxRetries = dmq::RETRY_MONITOR_MAX_RETRIES)
    {
        Init(transport, monitor, maxRetries);
    }

    void Init(dmq::transport::ITransport& transport, TransportMonitor& monitor,
              int maxRetries = dmq::RETRY_MONITOR_MAX_RETRIES)
    {
        m_transport  = &transport;
        m_monitor    = &monitor;
        m_maxRetries = maxRetries;
        m_connection = m_monitor->OnSendStatus.Connect(dmq::MakeDelegate(this, &RetryMonitor::OnStatusChanged));
    }

    ~RetryMonitor() {
        m_connection.Disconnect();

        const dmq::LockGuard<dmq::RecursiveMutex> lock(m_lock);
        m_retryStore.clear();
    }

    /// @brief Discard all stored retry entries without firing OnDeliveryFailed.
    /// @return Number of stored retry entries discarded.
    size_t Clear()
    {
        const dmq::LockGuard<dmq::RecursiveMutex> lock(m_lock);
        const size_t count = m_retryStore.size();
        m_retryStore.clear();
        return count;
    }

    /// @brief Resends after the first attempt before a message is abandoned.
    int GetMaxRetries() const { return m_maxRetries; }

    /// @brief Keep a message whose retry send fails, until the next timeout,
    ///        instead of abandoning it (see the class notes). Off by default.
    ///        The first send still fails at once.
    void SetRetryOnSendFailure(bool enable) { m_retryOnSendFailure.store(enable); }
    bool GetRetryOnSendFailure() const { return m_retryOnSendFailure.load(); }

    /// @brief Sends a message and tracks it for potential retries.
    /// @return 0 on success, -1 on immediate transport failure.
    int SendWithRetry(const dmq::ByteWriter& os, const dmq::transport::DmqHeader& header)
    {
        DMQ_ASSERT_TRUE(m_transport != nullptr);
        // Critical Section: Store the packet for retry before sending.
        // If Send() fails we remove the entry immediately so it doesn't leak.
        const uint16_t key = header.GetSeqNum();
        bool collision = false;
        {
            dmq::LockGuard<dmq::RecursiveMutex> lock(m_lock);

            // The 16-bit sequence number wrapped while an earlier message with the
            // same number (any remote ID) is still awaiting its ACK. Reject the new send and leave the
            // earlier entry alone: overwriting it would lose its retry data.
            collision = m_retryStore.find(key) != m_retryStore.end();
            if (!collision) {
                RetryEntry entry;
                entry.attemptsRemaining = m_maxRetries;
                entry.header = header;
                entry.packetData.assign(os.data(), os.size()); // Copy data
                entry.isSent = false;        // Mark as NOT yet sent to physical transport
                m_retryStore[key] = entry;
            }
        }
        if (collision) {
            // Reported only through the -1 return (the sender's delegate raises
            // ERR_DISPATCH) and dmq::ReportError(). Not through OnDeliveryFailed:
            // that is keyed by (remoteId, seqNum), which here names the earlier
            // message, still in flight. Firing it would report that message as failed.
            DMQ_LOG_ERR("RetryMonitor", "seq number wraparound collision for seq %u", static_cast<unsigned>(header.GetSeqNum()));
            dmq::ReportError(dmq::ErrorSource::RELIABILITY, static_cast<int>(dmq::ReliabilityError::SEQ_COLLISION), 0, header.GetId(), header.GetSeqNum(), m_name.Get());
            return -1;
        }

        // Non-Critical Section: Send via Transport.
        // We must NOT hold m_lock while calling TransportMonitor::Add() or
        // Send(): they report and log, and Send() may block.
        bool added = true;
        if (m_monitor)
            added = m_monitor->Add(header.GetSeqNum(), header.GetId());

        if (!added) {
            size_t erased = 0;
            {
                dmq::LockGuard<dmq::RecursiveMutex> lock(m_lock);
                erased = EraseLocked(key, header.GetId());
            }
            // erased == 0: Clear() discarded it meanwhile (and reported that)
            if (erased > 0) {
                DMQ_LOG_ERR("RetryMonitor", "TransportMonitor::Add() failed for seq %u", static_cast<unsigned>(header.GetSeqNum()));
                ReportDeliveryFailed(header.GetId(), header.GetSeqNum());
            }
            return -1;
        }

        int result = m_transport->Send(os, header);

        // If the send failed, TransportMonitor::Add() already succeeded above, so
        // this entry is sitting in TransportMonitor's pending map. Cancel() frees
        // that slot immediately (silently -- no false SUCCESS/TIMEOUT signal) instead
        // of leaving it to occupy a slot until TRANSPORT_TIMEOUT expires naturally.
        // Report the failure now so it isn't silently lost.
        if (result != 0)
        {
            // Erase first, then cancel: a re-register in OnStatusChanged() that
            // races this either runs before the Cancel() (which removes it) or
            // finds the entry gone and cancels itself
            size_t erased = 0;
            {
                dmq::LockGuard<dmq::RecursiveMutex> lock(m_lock);
                erased = EraseLocked(key, header.GetId());
            }
            if (m_monitor)
                m_monitor->Cancel(header.GetSeqNum(), header.GetId());
            // erased == 0: OnStatusChanged() already abandoned the entry and
            // reported it (failed re-register while this Send() was running).
            if (erased > 0) {
                DMQ_LOG_ERR("RetryMonitor", "Send() failed for seq %u", static_cast<unsigned>(header.GetSeqNum()));
                ReportDeliveryFailed(header.GetId(), header.GetSeqNum());
            }
        }
        else
        {
            // SUCCESS: Mark the entry as sent so OnStatusChanged can retry if needed.
            dmq::LockGuard<dmq::RecursiveMutex> lock(m_lock);
            auto it = m_retryStore.find(key);
            if (it != m_retryStore.end() && it->second.header.GetId() == header.GetId()) {
                it->second.isSent = true;
            }
        }

        return result;
    }

private:
    void OnStatusChanged(dmq::DelegateRemoteId id, uint16_t seqNum, TransportMonitor::Status status)
    {
        // Variables to hold data for the retry OUTSIDE the lock
        bool shouldRetry = false;
        bool shouldReregister = false;
        bool shouldReportFailure = false;
        dmq::xstring retryPayload;
        dmq::transport::DmqHeader retryHeader;
        const uint16_t key = seqNum;

        {
            // 1. Critical Section: Read/Modify Map ONLY
            const dmq::LockGuard<dmq::RecursiveMutex> lock(m_lock);

            auto it = m_retryStore.find(key);
            if (it == m_retryStore.end() || it->second.header.GetId() != id) return;

            if (status == TransportMonitor::Status::SUCCESS)
            {
                // Message arrived safely, we can forget about the data now
                m_retryStore.erase(it);
                return; // Done
            }
            else if (status == TransportMonitor::Status::TIMEOUT)
            {
                // ONLY retry if the message has actually finished its first physical send.
                // If isSent is false, it means SendWithRetry is still executing m_transport->Send().
                if (it->second.attemptsRemaining > 0 && it->second.isSent)
                {
                    // Decrement counter
                    it->second.attemptsRemaining--;

                    // COPY data to local variables so we can use them after unlocking
                    retryPayload = it->second.packetData;
                    retryHeader = it->second.header;
                    shouldRetry = true;
                }
                else if (it->second.attemptsRemaining > 0 && !it->second.isSent)
                {
                    // TIMEOUT fired while the initial Send() is still executing.
                    // TransportMonitor has already erased its pending entry, so no
                    // further callbacks will fire unless we re-register. Re-add to
                    // TransportMonitor so monitoring continues; do not decrement
                    // attemptsRemaining — the first send has not completed yet.
                    retryHeader = it->second.header;
                    shouldReregister = true;
                }
                else if (it->second.attemptsRemaining <= 0)
                {
                    // Max retries exceeded. Clean up.
                    m_retryStore.erase(it);
                    shouldReportFailure = true;
                }
            }
        } // <--- LOCK IS RELEASED HERE

        // 2. Non-Critical Section: Perform blocking network operations
        if (shouldRetry && m_transport)
        {
            dmq::ByteWriter os;
            os.write(retryPayload.data(), retryPayload.size());

            bool added = true;
            if (m_monitor)
                added = m_monitor->Add(retryHeader.GetSeqNum(), retryHeader.GetId());

            // Abandoned meanwhile (an ACK, Clear(), a failed first send): undo
            // the Add() and don't send
            if (added && !StillStored(key, id)) {
                if (m_monitor)
                    m_monitor->Cancel(retryHeader.GetSeqNum(), retryHeader.GetId());
            } else if (added) {
                int result = m_transport->Send(os, retryHeader);
                if (result != 0 && m_retryOnSendFailure.load()) {
                    // Keep the message and its TransportMonitor entry: the next
                    // TIMEOUT retries it (this attempt is used up), or abandons it
                    // when none are left
                    DMQ_LOG_WRN("RetryMonitor", "Send() failed retrying seq %u: retrying after the next timeout", static_cast<unsigned>(seqNum));
                } else if (result != 0) {
                    // Same reasoning as SendWithRetry's immediate-failure path:
                    // erase, then cancel the Add() silently rather than leave the
                    // slot occupied until TRANSPORT_TIMEOUT expires naturally.
                    size_t erased = 0;
                    {
                        dmq::LockGuard<dmq::RecursiveMutex> lock(m_lock);
                        erased = EraseLocked(key, id);
                    }
                    if (m_monitor)
                        m_monitor->Cancel(retryHeader.GetSeqNum(), retryHeader.GetId());
                    // erased == 0: an ACK or Clear() got there first; it reported (or
                    // discarded) the message, so don't report a failure on top
                    if (erased > 0) {
                        DMQ_LOG_ERR("RetryMonitor", "Send() failed retrying seq %u", static_cast<unsigned>(seqNum));
                        ReportDeliveryFailed(id, seqNum);
                    }
                }
            } else {
                size_t erased = 0;
                {
                    dmq::LockGuard<dmq::RecursiveMutex> lock(m_lock);
                    erased = EraseLocked(key, id);
                }
                if (erased > 0) {
                    DMQ_LOG_ERR("RetryMonitor", "TransportMonitor::Add() failed retrying seq %u", static_cast<unsigned>(seqNum));
                    ReportDeliveryFailed(id, seqNum);
                }
            }
        }

        if (shouldReregister && m_monitor)
        {
            const bool added = m_monitor->Add(retryHeader.GetSeqNum(), retryHeader.GetId());
            if (added && !StillStored(key, id)) {
                // SendWithRetry()'s Send() failed, or Clear() ran, meanwhile:
                // nothing to monitor, so don't leave a ghost entry
                m_monitor->Cancel(retryHeader.GetSeqNum(), retryHeader.GetId());
            } else if (!added) {
                // Nothing is tracking this message any more, so no further status
                // will arrive for it. Abandon it now rather than leak the entry.
                // SendWithRetry() may still be inside Send(); it finds the entry
                // gone and doesn't report again.
                size_t erased = 0;
                {
                    dmq::LockGuard<dmq::RecursiveMutex> lock(m_lock);
                    erased = EraseLocked(key, id);
                }
                if (erased > 0) {
                    DMQ_LOG_ERR("RetryMonitor", "TransportMonitor::Add() failed re-registering seq %u", static_cast<unsigned>(seqNum));
                    ReportDeliveryFailed(id, seqNum);
                }
            }
        }

        if (shouldReportFailure)
        {
            DMQ_LOG_ERR("RetryMonitor", "max retries exceeded for seq %u", static_cast<unsigned>(seqNum));
            ReportDeliveryFailed(id, seqNum);
        }
    }

    /// Erase the entry for key if it belongs to remote id. Caller holds m_lock.
    size_t EraseLocked(uint16_t key, dmq::DelegateRemoteId id)
    {
        auto it = m_retryStore.find(key);
        if (it == m_retryStore.end() || it->second.header.GetId() != id)
            return 0;
        m_retryStore.erase(it);
        return 1;
    }

    /// True if the message is still waiting for its ACK
    bool StillStored(uint16_t key, dmq::DelegateRemoteId id)
    {
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_lock);
        auto it = m_retryStore.find(key);
        return it != m_retryStore.end() && it->second.header.GetId() == id;
    }

    void ReportDeliveryFailed(dmq::DelegateRemoteId id, uint16_t seqNum)
    {
        dmq::ReportError(dmq::ErrorSource::RELIABILITY, static_cast<int>(dmq::ReliabilityError::DELIVERY_FAILED), 0, id, seqNum, m_name.Get());
        OnDeliveryFailed(id, seqNum);
    }

    dmq::transport::ITransport* m_transport = nullptr;
    TransportMonitor*           m_monitor   = nullptr;
    int                         m_maxRetries = dmq::RETRY_MONITOR_MAX_RETRIES;
    dmq::xmap<uint16_t, RetryEntry> m_retryStore;     // keyed by seqNum (see TransportMonitor)
    dmq::RecursiveMutex m_lock;
    dmq::ScopedConnection m_connection;
    dmq::ErrorName m_name;          // SetName(): ErrorEvent::name of its reports
    std::atomic<bool> m_retryOnSendFailure{false};
};

} // namespace dmq::util


#endif // DMQ_RETRY_MONITOR_H
