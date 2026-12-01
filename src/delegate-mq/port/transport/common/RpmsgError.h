#ifndef DMQ_RPMSG_ERROR_H
#define DMQ_RPMSG_ERROR_H

/// @file RpmsgError.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Failure codes shared by OpenAmpRpmsgTransport (MCU) and
/// LinuxRpmsgTransport (Linux rpmsg_char host).
///
/// A failed remote call carries one as the `DelegateErrorAux` of
/// `DelegateError::ERR_DISPATCH`; receive/overflow errors also surface as
/// `ErrorEvent::code` under `ErrorSource::TRANSPORT`.

namespace dmq::transport {

enum RpmsgError : int
{
    RPMSG_ERR_CLOSED      = -1,   ///< Not open (never created/attached, or closed)
    RPMSG_ERR_SEND_FAILED = -2,   ///< Send(): rpmsg_trysend()/rpmsg_send()/write() failed
    RPMSG_ERR_TOO_LARGE   = -3,   ///< Send(): payload exceeds MaxPayload
    RPMSG_ERR_BUFFER      = -4,   ///< Send(): ByteWriter is in a failed state
    RPMSG_ERR_BAD_PACKET  = -5,   ///< Receive(): malformed packet (short, bad header, or length mismatch)
    RPMSG_ERR_RX_OVERFLOW = -6,   ///< Receive callback: RX SpscRing full, incoming packet dropped
    RPMSG_ERR_READ_FAILED = -7    ///< Receive(): underlying OS read()/poll() error
};

} // namespace dmq::transport

#endif // DMQ_RPMSG_ERROR_H
