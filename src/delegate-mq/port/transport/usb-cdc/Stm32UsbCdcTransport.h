#ifndef DMQ_STM32_USB_CDC_TRANSPORT_H
#define DMQ_STM32_USB_CDC_TRANSPORT_H

/// @file Stm32UsbCdcTransport.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief STM32 USB Device CDC (VCP) `FramedStreamTransport` adapter for
/// PC <-> STM32 links (interoperates directly with `SerialTransport` on PC).
///
/// @details
/// Works with CubeMX's `USBD_CDC` middleware (`CDC_Transmit_FS` /
/// `CDC_Transmit_HS` and `CDC_Receive_FS` / `CDC_Receive_HS`) on any STM32
/// family (F4, H7, G4, L4, U5) without hard-coding a CubeMX-generated header
/// name:
///
/// @code
/// // In usbd_cdc_if.c:
/// static int8_t CDC_Receive_FS(uint8_t* Buf, uint32_t* Len) {
///     if (g_cdcTransport) g_cdcTransport->OnRxFromIsr(Buf, *Len);
///     USBD_CDC_SetRxBuffer(&hUsbDeviceFS, &Buf[0]);
///     USBD_CDC_ReceivePacket(&hUsbDeviceFS);
///     return USBD_OK;
/// }
///
/// // In application init:
/// dmq::transport::Stm32UsbCdcTransport cdc;
/// cdc.Create([](uint8_t* buf, uint16_t len, void*) -> uint8_t {
///     return CDC_Transmit_FS(buf, len);
/// });
/// @endcode
///
/// Returns `0` (`USBD_OK`), `1` (`USBD_BUSY` — retried up to `txTimeoutMs`),
/// or `2` (`USBD_FAIL` — aborts immediately). Coalesces each frame into one
/// USB transfer via `BeginWrite()` / `EndWrite()` for minimal USB packet count.
///
/// `CDC_Transmit_FS()` returns `USBD_OK` as soon as the transfer starts; the
/// USB peripheral reads the buffer afterwards. Frames are therefore built in
/// two buffers in turn: the next frame goes into the other one, and is handed
/// over only once `USBD_BUSY` clears, so a buffer is never rewritten while the
/// USB still sends it. The last frame's buffer stays in use until its transfer
/// ends: destroy the transport only once the USB is idle (or stopped). With USB
/// HS DMA on a Cortex-M7 with the D-cache on, the transmit function must clean
/// the cache over the buffer it is given (or the transport must live in
/// non-cacheable RAM).

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/port/transport/framed-stream/FramedStreamTransport.h"
#include "delegate-mq/port/transport/framed-stream/IsrByteStream.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace dmq::transport {

/// @brief STM32 USB Device CDC transport built on `FramedStreamTransport`.
/// @tparam MaxPayload Maximum DelegateMQ payload bytes per frame.
/// @tparam RxRingSize Power-of-2 software RX ring size in bytes.
template <size_t MaxPayload = dmq::UART_MAX_PAYLOAD,
          uint32_t RxRingSize = static_cast<uint32_t>(dmq::UART_RX_RING_SIZE)>
class Stm32UsbCdcTransport : public FramedStreamTransport<MaxPayload>, private IByteStream
{
public:
    static constexpr size_t MAX_WIRE_FRAME =
        sizeof(FrameEnvelope::header) + MaxPayload + sizeof(FrameEnvelope::crc);

    /// Matches STM32 CubeMX `USBD_StatusTypeDef`: 0 = USBD_OK, 1 = USBD_BUSY, 2 = USBD_FAIL.
    static constexpr uint8_t STATUS_OK   = 0u;
    static constexpr uint8_t STATUS_BUSY = 1u;

    using TransmitFn = uint8_t (*)(uint8_t* buf, uint16_t len, void* ctx);

    Stm32UsbCdcTransport() { this->SetReportName("Stm32UsbCdcTransport"); }
    ~Stm32UsbCdcTransport() { Close(); }

    Stm32UsbCdcTransport(const Stm32UsbCdcTransport&) = delete;
    Stm32UsbCdcTransport& operator=(const Stm32UsbCdcTransport&) = delete;

    /// @brief Attach the CubeMX CDC transmit function (e.g. `CDC_Transmit_FS`).
    /// @param txFn        Transmit callback returning USBD_OK (0), USBD_BUSY (1), or USBD_FAIL (2).
    /// @param ctx         Optional opaque context pointer passed to `txFn`.
    /// @param txTimeoutMs Max time (ms) to retry while USB IN endpoint reports `USBD_BUSY`.
    /// @return 0 on success, -1 if `txFn == nullptr`.
    int Create(TransmitFn txFn,
               void* ctx = nullptr,
               uint32_t txTimeoutMs = static_cast<uint32_t>(dmq::UART_TX_TIMEOUT.count()))
    {
        Close();
        if (txFn == nullptr) {
            return -1;
        }
        m_txFn = txFn;
        m_ctx = ctx;
        m_txTimeoutMs = txTimeoutMs;
        m_txLen = 0u;
        m_txOverflow = false;
        m_rx.Clear();
        this->SetStream(this);
        return 0;
    }

    /// @brief Stop the transport and wait for any active Send()/Receive().
    void Close()
    {
        this->SetStream(nullptr);
        m_txFn = nullptr;
        m_ctx = nullptr;
        m_txLen = 0u;
        m_txOverflow = false;
    }

    /// @brief Call from `CDC_Receive_FS()` / `CDC_Receive_HS()` (USB ISR context).
    void OnRxFromIsr(const uint8_t* buf, size_t len)
    {
        if (buf != nullptr && len > 0u) {
            m_rx.PutFromIsr(buf, len);
        }
    }

    /// @brief Bytes dropped because the internal RX ring overflowed.
    uint32_t GetRxOverflowCount() const { return m_rx.GetOverflowCount(); }

private:
    void BeginWrite() override
    {
        // Not the buffer the USB last took: it may still be going out. (A
        // failed frame's buffer is reused: the USB never took it)
        m_txIndex = static_cast<uint8_t>(m_txSent ^ 1u);
        m_txLen = 0u;
        m_txOverflow = false;
    }

    bool Write(const uint8_t* data, size_t len) override
    {
        if (m_txFn == nullptr || m_txOverflow) {
            return false;
        }
        if (len > (MAX_WIRE_FRAME - m_txLen)) {
            m_txOverflow = true;
            return false;
        }
        if (len > 0u) {
            std::memcpy(m_txBuf[m_txIndex] + m_txLen, data, len);
            m_txLen += len;
        }
        return true;
    }

    bool EndWrite() override
    {
        if (m_txFn == nullptr || m_txOverflow) {
            m_txLen = 0u;
            m_txOverflow = false;
            return false;
        }
        if (m_txLen == 0u) {
            return true;
        }

        const size_t total = m_txLen;
        m_txLen = 0u;

        uint8_t* const frame = m_txBuf[m_txIndex];
        size_t offset = 0u;
        const auto deadline = dmq::Clock::now() + std::chrono::milliseconds(m_txTimeoutMs);
        while (offset < total) {
            const size_t rem = total - offset;
            const uint16_t chunk = (rem > 0xFFFFu) ? 0xFFFFu : static_cast<uint16_t>(rem);
            for (;;) {
                // USBD_BUSY until the previous transfer (the other buffer, or this
                // frame's previous chunk) is out
                const uint8_t rc = m_txFn(frame + offset, chunk, m_ctx);
                if (rc == STATUS_OK) {
                    m_txSent = m_txIndex;
                    offset += chunk;
                    break;
                }
                if (rc != STATUS_BUSY) {
                    return false;
                }
                if (dmq::Clock::now() >= deadline) {
                    return false;
                }
                dmq::ThisThread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        return true;
    }

    int Read(uint8_t* buf, size_t len, dmq::Duration timeout) override
    {
        return m_rx.Read(buf, len, timeout);
    }

    // Bytes the ring dropped, reported by FramedStreamTransport outside its locks
    bool TakeError(StreamFault& fault) override { return m_rx.TakeError(fault); }

    TransmitFn m_txFn = nullptr;
    void*      m_ctx = nullptr;
    uint32_t   m_txTimeoutMs = static_cast<uint32_t>(dmq::UART_TX_TIMEOUT.count());
    size_t     m_txLen = 0u;
    bool       m_txOverflow = false;
    uint8_t    m_txBuf[2][MAX_WIRE_FRAME]{};   ///< Used in turn (see the file comment)
    uint8_t    m_txIndex = 0u;                 ///< The buffer of the frame being built
    uint8_t    m_txSent = 1u;                  ///< The buffer the USB last took (may be sending)
    IsrByteStream<RxRingSize> m_rx{ "Stm32UsbCdcTransport" };
};

} // namespace dmq::transport

#endif // DMQ_STM32_USB_CDC_TRANSPORT_H
