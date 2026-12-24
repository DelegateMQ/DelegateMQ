#ifndef DMQ_TRANSPORT_ERROR_H
#define DMQ_TRANSPORT_ERROR_H

/// @file TransportError.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Codes for what a transport handles on its own and no return value
/// shows: a server dropping one client's connection, a failed accept(), a
/// frame dropped from a full receive ring, an ACK that couldn't be sent.
/// Interrupt-side drops are counted in the interrupt and reported later, from
/// the task that reads the data. Reported to the global error hook
/// as `dmq::ReportError(ErrorSource::TRANSPORT, code, aux, 0, 0, "<Transport>")`.
///
/// `ErrorEvent::name` names the transport (e.g. "ArmLwipTcpTransport"); decode
/// `code` against that transport's own list. Transports with their own codes
/// (`CanError`, `RpmsgError`, `ShmRingError`, `MqttError`, `StreamError`) keep
/// them; these start at -101 so they don't collide with those either.
///
/// Errors a caller already sees are not repeated here: a failed `Create()` or
/// `Send()` returns -1 (a remote delegate reports that as
/// `REMOTE/ERR_DISPATCH`), and a `Receive()` that returns < 0 is reported by
/// `Participant`/`RemoteDispatcher` as `ERR_TRANSPORT_RECEIVE`.

#include <cstdint>

namespace dmq::transport {

enum TransportError : int
{
    TRANSPORT_ERR_FRAME_STALLED   = -101,  ///< A started frame didn't finish within DMQ_TCP_FRAME_TIMEOUT_MS; connection dropped
    TRANSPORT_ERR_BAD_FRAME       = -102,  ///< Invalid frame header, or a payload over the receive buffer; connection dropped
    TRANSPORT_ERR_RECV_FAILED     = -103,  ///< recv() failed (aux = errno); connection dropped
    TRANSPORT_ERR_SEND_STALLED    = -104,  ///< The peer took no data for DMQ_TCP_SEND_TIMEOUT_MS; connection dropped (aux = connections)
    TRANSPORT_ERR_SEND_FAILED     = -105,  ///< send() failed (aux = errno); connection dropped
    TRANSPORT_ERR_ACCEPT_FAILED   = -106,  ///< accept() failed (aux = errno); retried every 100 ms
    TRANSPORT_ERR_CLIENT_REJECTED = -107,  ///< SERVER refused a connection: DMQ_TCP_MAX_CLIENTS reached (aux 0) or SO_RCVTIMEO refused (aux = errno)
    TRANSPORT_ERR_CONN_REPLACED   = -108,  ///< 1:1 SERVER: a new peer replaced the connected one (aux = replacements so far)
    TRANSPORT_ERR_RX_DROPPED      = -109,  ///< Received frames dropped: receive ring full (aux = drops so far, or since the last report)
    TRANSPORT_ERR_RX_OVERFLOW     = -110,  ///< Received bytes dropped: the interrupt's byte ring was full (aux = bytes since the last report)
    TRANSPORT_ERR_RX_HW_ERROR     = -111,  ///< Receive hardware errors: UART noise/framing/overrun, CAN controller overrun
                                           ///< or lost frames (aux = errors since the last report)
    TRANSPORT_ERR_ACK_FAILED      = -112,  ///< Sending an ACK for a received RELIABLE message failed: the sender
                                           ///< will retry, then give up (aux = the send's result or errno, seq = the message's)
    TRANSPORT_ERR_ECHO_MISSING    = -113   ///< RS-485 with discardLocalEcho: sent bytes didn't echo back in time
                                           ///< (aux = bytes given up on): the transceiver isn't echoing
};

/// A receive problem a byte stream counted inside its Read(), which runs under
/// FramedStreamTransport's receive lock: handed back by IByteStream::TakeError()
/// and reported by FramedStreamTransport once it has released its locks, so an
/// error handler may call back into the transport (Close(), Send()).
struct StreamFault
{
    int code = 0;                   ///< A TransportError code, e.g. TRANSPORT_ERR_RX_OVERFLOW
    uint32_t count = 0;             ///< How many since the last report (`ErrorEvent::aux`)
    const char* name = nullptr;     ///< The transport (`ErrorEvent::name`): a string literal
    const char* what = nullptr;     ///< If set, also logged as a warning: the first report of a kind
};

} // namespace dmq::transport

#endif // DMQ_TRANSPORT_ERROR_H
