#ifndef DMQ_TRANSPORT_ACK_H
#define DMQ_TRANSPORT_ACK_H

/// @file TransportAck.h
/// @see https://github.com/DelegateMQ/DelegateMQ
///
/// @brief The ACK step every transport runs after it receives a message, in
/// one place so the transports can't drift apart:
/// - A received ACK clears its sequence number in the TransportMonitor, if one
///   is set (the sender's RetryMonitor stops retrying it).
/// - Any other message is ACKed back whenever a send path exists, whether or
///   not this transport tracks its own sends: a receive-only transport (e.g.
///   NetworkNode's SUB) has no monitor but must still ACK the sender's
///   RELIABLE messages.
///
/// Most transports ACK through an ITransport (AckReceived()). One that must
/// write the ACK to a particular peer itself (a UDP sendto() back to the
/// sender, a TCP server's client socket) calls HandleAck() and writes
/// EncodeAck()'s bytes.

#include "DmqHeader.h"
#include "ITransport.h"
#include "ITransportMonitor.h"
#include "TransportError.h"
#include "delegate-mq/delegate/IDispatcher.h"
#include <cstdint>

namespace dmq::transport {

/// If header is an ACK, clear its sequence number in monitor (if any).
/// @return true if it was an ACK: nothing more to do with it
inline bool HandleAck(const DmqHeader& header, ITransportMonitor* monitor)
{
    if (header.GetId() != dmq::ACK_REMOTE_ID)
        return false;
    if (monitor)
        monitor->Remove(header.GetSeqNum());
    return true;
}

/// Send the ACK for sequence number seqNum through transport: an empty
/// message with id ACK_REMOTE_ID. A failed send is the transport's to report;
/// the sender's TransportMonitor then times the message out.
/// @return transport.Send()'s result: 0 on success
inline int SendAck(ITransport& transport, uint16_t seqNum)
{
    const dmq::ByteWriter empty;
    const DmqHeader ack(dmq::ACK_REMOTE_ID, seqNum);
    return transport.Send(empty, ack);
}

/// Report an ACK that couldn't be sent: `TRANSPORT/TRANSPORT_ERR_ACK_FAILED`
/// (aux = the send's result, seq = the message's). The sender retries, then
/// gives up, on its side; this tells the receiving side why. Call outside locks.
inline void ReportAckFailed(uint16_t seqNum, int result, const char* name)
{
    dmq::ReportError(dmq::ErrorSource::TRANSPORT, TRANSPORT_ERR_ACK_FAILED, result,
                     dmq::ACK_REMOTE_ID, seqNum, name);
}

/// The whole ACK step for a transport that ACKs through an ITransport.
/// @param header the received message's header
/// @param monitor the transport's monitor, told when an ACK arrives; may be nullptr
/// @param sendTransport the send path (often the transport itself); nullptr
/// to send no ACKs
/// @param name the transport, for a failed ACK's report (`ErrorEvent::name`)
inline void AckReceived(const DmqHeader& header, ITransportMonitor* monitor, ITransport* sendTransport,
                        const char* name = nullptr)
{
    if (!HandleAck(header, monitor) && sendTransport) {
        const int rc = SendAck(*sendTransport, header.GetSeqNum());
        if (rc != 0)
            ReportAckFailed(header.GetSeqNum(), rc, name);
    }
}

/// The bytes of the ACK for seqNum (a header only), for a transport that
/// writes it to the peer itself.
inline void EncodeAck(uint16_t seqNum, char (&buf)[DmqHeader::HEADER_SIZE])
{
    const DmqHeader ack(dmq::ACK_REMOTE_ID, seqNum);
    ack.Encode(buf);
}

/// The same, into a byte buffer.
inline void EncodeAck(uint16_t seqNum, uint8_t (&buf)[DmqHeader::HEADER_SIZE])
{
    const DmqHeader ack(dmq::ACK_REMOTE_ID, seqNum);
    ack.Encode(buf);
}

} // namespace dmq::transport

#endif // DMQ_TRANSPORT_ACK_H
