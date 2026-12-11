#ifndef ITRANSPORT_MONITOR_H
#define ITRANSPORT_MONITOR_H

/// @file ITransportMonitor.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2025.
///
/// @brief ITransportMonitor: the interface for tracking sent messages until their ACK or timeout.

#include "delegate-mq/delegate/IDispatcher.h"   // dmq::DelegateRemoteId
#include <cstdint>

namespace dmq::transport {

/// @TODO Implement the ITransportMonitor interface if necessary.
/// @brief DelegateMQ transport monitor interface. 
class ITransportMonitor
{
public:
    virtual ~ITransportMonitor() = default;
    /// Add a sequence number
    /// @param[in] seqNum - the message sequence number
    /// @param[in] remoteId - the remote ID
    /// @return true if added; false otherwise.
    virtual bool Add(uint16_t seqNum, dmq::DelegateRemoteId remoteId) = 0;

    /// Remove a sequence number
    /// @param[in] seqNum - the message sequence number
    virtual void Remove(uint16_t seqNum) = 0;
};

} // namespace dmq::transport


#endif