#ifndef DMQ_CAN_ERROR_H
#define DMQ_CAN_ERROR_H

/// @file CanError.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Failure codes shared by CAN / ISO-TP transports.
///
/// A failed remote call carries one as the `DelegateErrorAux` of
/// `DelegateError::ERR_DISPATCH`; receive/protocol errors also surface as
/// `ErrorEvent::code` under `ErrorSource::TRANSPORT`.

namespace dmq::transport {

enum CanError : int
{
    CAN_ERR_CLOSED       = -1,   ///< Not open (never created/attached, or closed)
    CAN_ERR_SEND_FAILED  = -2,   ///< Send(): underlying ICanBus::SendFrame() failed; Receive(): a Flow Control frame couldn't be sent
    CAN_ERR_TOO_LARGE    = -3,   ///< Send(): payload exceeds MaxPayload
    CAN_ERR_BUFFER       = -4,   ///< Send(): ByteWriter is in a failed state
    CAN_ERR_BAD_FRAME    = -5,   ///< Receive(): malformed PCI, invalid DmqHeader, or length mismatch
    CAN_ERR_SEQ_MISMATCH = -6,   ///< Receive(): Consecutive Frame sequence number out of order / lost
    CAN_ERR_FC_TIMEOUT   = -7,   ///< Send(): Flow Control (N_Bs) timeout or N_WFTmax WAIT limit exceeded
    CAN_ERR_CF_TIMEOUT   = -8,   ///< Receive(): Consecutive Frame (N_Cr) timeout mid-message
    CAN_ERR_OVERFLOW     = -9,   ///< Peer sent FC OVFLW, or incoming First Frame exceeds MaxPayload
    CAN_ERR_RX_QUEUE_FULL = -10, ///< Receive(): a message completed while DMQ_CAN_RX_QUEUE_DEPTH messages awaited Receive(); dropped
    CAN_ERR_RX_ABORTED   = -11,  ///< A new SF/FF arrived mid-reassembly: the half-received message was dropped (N_UNEXP_PDU); aux = messages dropped
    CAN_ERR_BUS          = -12   ///< ICanBus::RecvFrame() failed (bus off, driver or HAL error); reported once per run of failures, counted every time
};

} // namespace dmq::transport

#endif // DMQ_CAN_ERROR_H
