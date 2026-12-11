#ifndef DMQ_TRANSPORT_MONITOR_H
#define DMQ_TRANSPORT_MONITOR_H

/// @file TransportMonitor.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2025.
///
/// @brief TransportMonitor: tracks sent remote messages by sequence number and reports each one's ACK
/// or timeout.

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/delegate/Signal.h"
#include "delegate-mq/port/transport/common/ITransportMonitor.h"
#include <cstdint>
#include <array>
#include <chrono>

namespace dmq::util {

/// @brief A thread-safe monitor for tracking outgoing remote messages and detecting timeouts.
/// 
/// @details 
/// The TransportMonitor implements the reliability layer for remote delegate invocations. 
/// It tracks "in-flight" messages by their sequence number and timestamps them upon sending.
///
/// **Key Responsibilities:**
/// * **Timeout Detection:** Identifies messages that have not been acknowledged within the 
///   configured `TRANSPORT_TIMEOUT` duration.
/// * **Status Reporting:** Invokes the `SendStatusCb` delegate with `Status::SUCCESS` (upon ACK) 
///   or `Status::TIMEOUT` (upon expiration) to notify the application.
/// * **Thread Safety:** Internal state is protected by a recursive mutex, allowing safe access 
///   from multiple threads (e.g., sending thread vs. ACK receiving thread).
///
/// **Usage Note:**
/// This class relies on a cooperative polling model. The `Process()` method must be called 
/// periodically (typically by a background timer or the network thread loop) to scan for 
/// and handle expired messages.
class TransportMonitor : public dmq::transport::ITransportMonitor
{
    XALLOCATOR
public:
    /// @brief Name sent as ErrorEvent::name with this monitor's reports
    ///        (NetworkNode and LinkNode set the peer name). Call before use.
    void SetName(const char* name) { m_name.Set(name); }

    enum class Status
    {
        SUCCESS,  // Message received by remote
        TIMEOUT   // Message timeout
    };

    /// Signal emitted when a message status is determined.
    /// Subscribers receive: (remoteId, seqNum, status)
    dmq::Signal<void(dmq::DelegateRemoteId, uint16_t, Status)> OnSendStatus;

    /// Signal emitted when the pending map hits MAX_TRANSPORT_MONITOR_PENDING.
    /// Subscribers receive: (currentSize) — the number of unacknowledged messages at the time of rejection.
    /// Fired outside the internal lock so subscribers may call back into TransportMonitor safely.
    dmq::Signal<void(size_t)> OnCapExceeded;

    /// Signal emitted when Process() fills its batch buffer before emptying m_pending.
    /// Subscribers receive: (remaining) — number of entries still in m_pending after the current pass.
    /// Indicates that expired messages are accumulating faster than Process() is being called.
    /// Fired outside the internal lock so subscribers may call back into TransportMonitor safely.
    dmq::Signal<void(size_t)> OnPendingExceeded;

    /// @param timeout Per-message ACK timeout. Default is dmq::TRANSPORT_MONITOR_TIMEOUT
    ///        (DMQ_TRANSPORT_MONITOR_TIMEOUT_SEC in delegatemqconfig.h).
    TransportMonitor(const dmq::Duration timeout = dmq::TRANSPORT_MONITOR_TIMEOUT) : TRANSPORT_TIMEOUT(timeout) {}

    ~TransportMonitor()
    {
        const dmq::LockGuard<dmq::RecursiveMutex> lock(m_lock);
        m_pending.clear();
    }

    /// Add a sequence number
    /// @param[in] seqNum - the delegate message sequence number
    /// @param[in] remoteId - the remote ID
    /// @return true if added; false otherwise.
    virtual bool Add(uint16_t seqNum, dmq::DelegateRemoteId remoteId) override
    {
        size_t capSize = 0;
        bool collision = false;
        uint32_t key = (static_cast<uint32_t>(remoteId) << 16) | seqNum;
        {
            const dmq::LockGuard<dmq::RecursiveMutex> lock(m_lock);

            if (m_pending.size() >= dmq::MAX_TRANSPORT_MONITOR_PENDING) {
                capSize = m_pending.size();
            } else if (m_pending.find(key) != m_pending.end()) {
                // Collision: 16-bit sequence wrapped before the old message timed out.
                // Reject the send rather than silently clobbering the old message's tracking.
                // Logged below, outside the lock: a log handler may block or lock.
                collision = true;
            } else {
                TimeoutData d;
                d.timeStamp = dmq::Clock::now();
                d.remoteId = remoteId;
                d.seqNum = seqNum;
                m_pending[key] = d;
            }
        }

        if (collision) {
            DMQ_LOG_ERR("TransportMonitor", "seq number wraparound collision for seq %u", static_cast<unsigned>(seqNum));
            dmq::ReportError(dmq::ErrorSource::RELIABILITY, static_cast<int>(dmq::ReliabilityError::SEQ_COLLISION), 0, remoteId, seqNum, m_name.Get());
            return false;
        }
        if (capSize > 0) {
            DMQ_LOG_ERR("TransportMonitor", "pending map full (%lu entries): check ACK logic or the link", static_cast<unsigned long>(capSize));
            dmq::ReportError(dmq::ErrorSource::RELIABILITY, static_cast<int>(dmq::ReliabilityError::CAP_EXCEEDED), static_cast<int>(capSize), remoteId, seqNum, m_name.Get());
            OnCapExceeded(capSize);
            return false;
        }

        return true;
    }

    /// Remove a sequence number. Invokes SendStatusCb callback to notify 
    /// registered client of removal.
    /// @param[in] seqNum - the delegate message sequence number
    /// @param[in] remoteId - the remote ID (default 0 for backwards compatibility, but strongly recommended)
    virtual void Remove(uint16_t seqNum, dmq::DelegateRemoteId remoteId = 0)
    {
        bool found = false;
        TimeoutData d;
        uint32_t key = (static_cast<uint32_t>(remoteId) << 16) | seqNum;
        
        {
            const dmq::LockGuard<dmq::RecursiveMutex> lock(m_lock);
            
            if (remoteId != 0) {
                // Exact composite key lookup
                auto it = m_pending.find(key);
                if (it != m_pending.end()) {
                    d = it->second;
                    m_pending.erase(it);
                    found = true;
                }
            } else {
                // Backwards compatibility: linear scan for seqNum if remoteId is unknown
                for (auto it = m_pending.begin(); it != m_pending.end(); ++it) {
                    if (it->second.seqNum == seqNum) {
                        d = it->second;
                        m_pending.erase(it);
                        found = true;
                        break;
                    }
                }
            }
        }

        if (found)
        {
            OnSendStatus(d.remoteId, seqNum, Status::SUCCESS);
        }
    }

    // Standard ITransportMonitor override (uses default remoteId 0)
    virtual void Remove(uint16_t seqNum) override { Remove(seqNum, 0); }

    /// @brief Silently remove a sequence number without signaling SUCCESS.
    /// @details Use this instead of Remove() when the entry must be freed because
    /// the send itself is known to have failed (e.g. a synchronous ITransport::Send()
    /// error right after Add() succeeded) -- Remove() fires OnSendStatus(..., SUCCESS),
    /// which would misreport a failed send as an acknowledged one. Frees the pending
    /// slot immediately instead of leaving it to expire via Process()/TRANSPORT_TIMEOUT.
    /// @return true if an entry was found and removed.
    bool Cancel(uint16_t seqNum, dmq::DelegateRemoteId remoteId)
    {
        const dmq::LockGuard<dmq::RecursiveMutex> lock(m_lock);
        uint32_t key = (static_cast<uint32_t>(remoteId) << 16) | seqNum;
        auto it = m_pending.find(key);
        if (it == m_pending.end())
            return false;
        m_pending.erase(it);
        return true;
    }

    /// @brief Discard all pending unacknowledged entries without firing status callbacks.
    /// @return Number of pending entries discarded.
    size_t Clear()
    {
        const dmq::LockGuard<dmq::RecursiveMutex> lock(m_lock);
        const size_t count = m_pending.size();
        m_pending.clear();
        return count;
    }

    /// @brief The ACK timeout: how long a message waits for its ACK before
    /// TIMEOUT is reported.
    dmq::Duration GetTimeout() const { return TRANSPORT_TIMEOUT; }

    /// Call periodically to process message timeouts.
    /// Drains all expired entries across multiple passes so a single call always
    /// fully clears the backlog, regardless of how many entries have timed out.
    void Process()
    {
        size_t expiredCount = 0;

        do {
            expiredCount = 0;
            size_t remaining = 0;

            // Local, not a member: it's read after the lock is released, when a
            // concurrent Process() on another thread could overwrite a member.
            std::array<ExpiredItem, dmq::MAX_TIMER_EXPIRED> expiredItems;

            {
                // Lock ONLY while reading/modifying the map
                const dmq::LockGuard<dmq::RecursiveMutex> lock(m_lock);

                if (m_pending.empty())
                    return;

                auto now = dmq::Clock::now();
                auto it = m_pending.begin();

                while (it != m_pending.end())
                {
                    auto elapsed = std::chrono::duration_cast<dmq::Duration>(now - (*it).second.timeStamp);

                    if (elapsed > TRANSPORT_TIMEOUT)
                    {
                        if (expiredCount >= dmq::MAX_TIMER_EXPIRED) {
                            remaining = m_pending.size();
                            break;
                        }
                        expiredItems[expiredCount++] = { (*it).second.remoteId, (*it).second.seqNum };
                        it = m_pending.erase(it);
                    }
                    else
                    {
                        // map is sorted by key, not time — must scan all entries
                        ++it;
                    }
                }
            } // Lock is RELEASED here

            // Fire timeout callbacks without holding the lock
            for (size_t i = 0; i < expiredCount; ++i)
            {
                OnSendStatus(expiredItems[i].remoteId, expiredItems[i].seq, Status::TIMEOUT);
            }

            // Notify app if a full pass still left entries; loop to drain them
            if (remaining > 0) {
                DMQ_LOG_WRN("TransportMonitor", "cleanup cap reached, %lu entries remain: continuing", static_cast<unsigned long>(remaining));
                dmq::ReportError(dmq::ErrorSource::RELIABILITY, static_cast<int>(dmq::ReliabilityError::PENDING_EXCEEDED), static_cast<int>(remaining), 0, 0, m_name.Get());
                OnPendingExceeded(remaining);
            }

        } while (expiredCount == dmq::MAX_TIMER_EXPIRED);
    }

private:
    struct TimeoutData
    {
        dmq::DelegateRemoteId remoteId = 0;
        uint16_t seqNum = 0;
        dmq::TimePoint timeStamp;
    };

    struct ExpiredItem { dmq::DelegateRemoteId remoteId; uint16_t seq; };

    // Key is (remoteId << 16) | seqNum
    dmq::xmap<uint32_t, TimeoutData> m_pending;
    const dmq::Duration TRANSPORT_TIMEOUT;
    dmq::RecursiveMutex m_lock;
    dmq::ErrorName m_name;          // SetName(): ErrorEvent::name of its reports
};

} // namespace dmq::util


#endif
