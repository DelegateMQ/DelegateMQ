#ifndef DMQ_CAN_FRAME_H
#define DMQ_CAN_FRAME_H

/// @file CanFrame.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Raw CAN / CAN-FD frame type, ISO-TP configuration, and minimal
/// hardware-agnostic `ICanBus` driver interface.
///
/// Platform adapters (Linux SocketCAN, STM32 FDCAN, STM32 bxCAN, ESP32 TWAI,
/// or in-memory test mocks) implement `ICanBus`; `IsoTpTransport`
/// layers ISO 15765-2 segmentation/reassembly and DelegateMQ `ITransport`
/// semantics on top with zero OS or HAL dependencies.

#include "delegate-mq/delegate/DelegateOpt.h"
#include <cstddef>
#include <cstdint>

namespace dmq::transport {

/// @brief One raw Classic CAN (up to 8 bytes) or CAN-FD (up to 64 bytes) frame.
struct CanFrame
{
    static constexpr uint8_t CLASSIC_MAX_LEN = 8u;
    static constexpr uint8_t FD_MAX_LEN      = 64u;

    uint32_t id         = 0u;     ///< 11-bit standard or 29-bit extended identifier
    bool     isExtended = false;  ///< false = 11-bit standard ID, true = 29-bit extended ID
    bool     isFd       = false;  ///< false = Classic CAN, true = CAN-FD
    uint8_t  len        = 0u;     ///< Payload length in bytes (0..8 Classic, 0..64 FD)
    uint8_t  data[FD_MAX_LEN]{};  ///< Raw frame bytes
};

/// @brief Round a byte length up to the nearest valid ISO 11898-1 CAN-FD DLC
/// payload length (0..8, 12, 16, 20, 24, 32, 48, 64).
constexpr uint8_t CanFdRoundLen(size_t len) noexcept
{
    if (len <= 8u)  return static_cast<uint8_t>(len);
    if (len <= 12u) return 12u;
    if (len <= 16u) return 16u;
    if (len <= 20u) return 20u;
    if (len <= 24u) return 24u;
    if (len <= 32u) return 32u;
    if (len <= 48u) return 48u;
    return 64u;
}

/// @brief Convert a CAN / CAN-FD byte length to its 4-bit DLC code (0..15).
constexpr uint8_t CanLenToDlc(uint8_t len) noexcept
{
    if (len <= 8u)  return len;
    if (len <= 12u) return 9u;
    if (len <= 16u) return 10u;
    if (len <= 20u) return 11u;
    if (len <= 24u) return 12u;
    if (len <= 32u) return 13u;
    if (len <= 48u) return 14u;
    return 15u;
}

/// @brief Convert a 4-bit CAN / CAN-FD DLC code (0..15) to byte length (0..64).
constexpr uint8_t CanDlcToLen(uint8_t dlc) noexcept
{
    constexpr uint8_t kTable[16] = {
        0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u,
        8u, 12u, 16u, 20u, 24u, 32u, 48u, 64u
    };
    return (dlc < 16u) ? kTable[dlc] : 64u;
}

/// @brief Received frames an `ICanBus` lost, counted by the driver and handed
/// to its caller by `ICanBus::TakeFault()`.
struct CanBusFault
{
    int         code  = 0;        ///< `TRANSPORT_ERR_RX_DROPPED` (software ring full) or `TRANSPORT_ERR_RX_HW_ERROR` (controller overrun, kernel drop)
    uint32_t    count = 0u;       ///< Frames lost since the last fault of this kind (at least 1)
    const char* name  = nullptr;  ///< Adapter that counted it, a string literal
};

/// @brief Minimal hardware-agnostic CAN bus driver interface.
/// @details Implementations are expected to be safe for concurrent `SendFrame()`
/// and `RecvFrame()` calls (or serialize hardware access internally).
///
/// A driver never reports or logs from `RecvFrame()`: its caller may hold
/// locks an error handler needs (`IsoTpTransport` does). It counts lost frames
/// instead, and the caller collects them with `TakeFault()` and reports them
/// once its locks are released.
class ICanBus
{
public:
    virtual ~ICanBus() = default;

    /// @brief Transmit one raw CAN / CAN-FD frame.
    /// @return 0 on success, negative on error (bus off, TX queue full, closed).
    virtual int SendFrame(const CanFrame& frame) = 0;

    /// @brief Receive one raw CAN / CAN-FD frame, waiting up to `timeoutMs`.
    /// @param[out] frame Populated on success.
    /// @param[in]  timeoutMs 0 = non-blocking poll; >0 = wait up to timeoutMs.
    /// @return 0 if a frame was received, `ITransport::RECEIVE_NO_DATA` (1) on
    ///         timeout/empty, or negative on error.
    virtual int RecvFrame(CanFrame& frame, uint32_t timeoutMs) = 0;

    /// @brief Maximum raw frame length supported by this bus (8 for Classic CAN,
    /// up to 64 for CAN-FD).
    virtual uint8_t MaxFrameLen() const { return CanFrame::CLASSIC_MAX_LEN; }

    /// @brief Take one count of lost received frames, if any.
    /// @details Called by `RecvFrame()`'s caller after `RecvFrame()`, on the
    /// same thread or serialized with it (`IsoTpTransport` calls it under its
    /// receive lock), until it returns false. It must not block, log, report or
    /// call back. Code that uses an `ICanBus` directly calls it too, or lost
    /// frames are counted and never reported.
    /// @param[out] fault Set when it returns true.
    /// @return true if `fault` holds a loss not taken before.
    virtual bool TakeFault(CanBusFault& fault) { (void)fault; return false; }
};

/// @brief Point-to-point ISO 15765-2 (ISO-TP) channel configuration.
struct IsoTpConfig
{
    uint32_t txId          = 0x100u;                  ///< CAN ID we transmit on (peer's rxId)
    uint32_t rxId          = 0x101u;                  ///< CAN ID we receive on (peer's txId)
    bool     isExtended    = false;                   ///< false = 11-bit ID, true = 29-bit extended ID
    bool     useFd         = false;                   ///< true = use CAN-FD frames (requires bus MaxFrameLen() > 8)
    uint8_t  padByte       = 0xCCu;                   ///< Padding byte for unused frame bytes
    bool     padFrames     = true;                    ///< Pad Classic frames to 8 B and FD frames to valid DLC
    uint8_t  blockSize     = dmq::CAN_BLOCK_SIZE;     ///< Flow Control BS sent to peer (0 = unlimited)
    uint8_t  stMin         = dmq::CAN_STMIN_MS;       ///< Flow Control STmin sent to peer (0..127 ms, or 0xF1..0xF9 = 100..900 us)
    uint8_t  maxWaitFrames = dmq::CAN_MAX_WAIT_FRAMES;  ///< N_WFTmax: max consecutive FC WAIT frames before timeout
    uint32_t fcTimeoutMs   = dmq::CAN_FC_TIMEOUT_MS;  ///< N_Bs: max wait for Flow Control from peer
    uint32_t cfTimeoutMs   = dmq::CAN_CF_TIMEOUT_MS;  ///< N_Cr: max gap between Consecutive Frames from peer
};

} // namespace dmq::transport

#endif // DMQ_CAN_FRAME_H
