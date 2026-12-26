#ifndef DISPATCHER_H
#define DISPATCHER_H

/// @file Dispatcher.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2025.
/// 
/// @brief The bridge between the serialization layer and the physical transport layer.
/// 
/// @details
/// The `Dispatcher` class is responsible for packaging serialized function arguments 
/// into a valid DelegateMQ message and handing it off to the transport.
/// 
/// **Key Responsibilities:**
/// 1. **Message Construction:** Creates the protocol header (`DmqHeader`) containing 
///    the Remote ID and a monotonic Sequence Number.
/// 2. **Buffer Handling:** Takes the serialized arguments in a `ByteWriter`
///    and resets it after sending.
/// 3. **Dispatch:** Forwards the header and the serialized payload (the `ByteWriter`'s bytes) to the 
///    registered `ITransport::Send()` method.
/// 
/// **Usage:**
/// This class is typically used internally by `DelegateRemote` to finalize a remote 
/// procedure call before transmission.

#include "delegate-mq/delegate/IDispatcher.h"
#include "delegate-mq/port/transport/common/DmqHeader.h"
#include "delegate-mq/port/transport/common/ITransport.h"

namespace dmq {

/// @brief Dispatcher sends data to the transport for transmission to the endpoint.
class Dispatcher : public dmq::IDispatcher
{
    XALLOCATOR
public:
    Dispatcher() = default;
    ~Dispatcher() override = default;

    void SetTransport(transport::ITransport* transport)
    {
        m_transport = transport;
    }

    // Send argument data to the transport
    int Dispatch(dmq::ByteWriter& os, dmq::DelegateRemoteId id, uint16_t* outSeqNum = nullptr) override
    {
        if (m_transport)
        {
            uint16_t seq;
            {
                const dmq::LockGuard<dmq::CriticalSection> lock(
                    dmq::detail::ImmortalLock<dmq::CriticalSection, Dispatcher>::Get());
                seq = m_seqNum++;
            }
            if (outSeqNum) *outSeqNum = seq;
            transport::DmqHeader header(id, seq);
            int err = m_transport->Send(os, header);

            // Empty the buffer for the next message, keeping its capacity.
            // No log here: the caller holds its send lock, which a log handler
            // that sends could take; a failure reaches it as ERR_DISPATCH.
            os.reset();
            return err;
        }
        os.reset();   // nothing sent: don't carry the message into the next one
        return -1;
    }

private:
    transport::ITransport* m_transport = nullptr;
    // Guarded by ImmortalLock<dmq::CriticalSection, Dispatcher> instead of
    // std::atomic<uint16_t>::fetch_add so Armv6-M (Cortex-M0) needs no libatomic RMW.
    inline static uint16_t m_seqNum = 0;
};

} // namespace dmq


#endif