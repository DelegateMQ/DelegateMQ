#ifndef STM32_UART_TRANSPORT_H
#define STM32_UART_TRANSPORT_H

/// @file Stm32UartTransport.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief STM32 HAL UART transport for DelegateMQ, on any RTOS port.
///
/// @details
/// An adapter: the frame, the locking, the ACKs and the timeouts are
/// FramedStreamTransport's (port/transport/framed-stream), shared with every
/// other stream link. This file only moves bytes through the STM32 HAL:
/// - **Receive:** the UART receive interrupt hands each byte to an
///   IsrByteStream ring (HAL_UART_RxCpltCallback() calls OnRxCplt()), and
///   Receive() sleeps on a semaphore until bytes arrive, so an idle link costs
///   nothing. A full ring drops the byte and counts it (GetRxOverflowCount()).
/// - **Send:** HAL_UART_Transmit_IT(), and the sending thread sleeps until the
///   frame is out (at most DMQ_UART_TX_TIMEOUT_MS), so other tasks run while
///   the UART shifts bytes. HAL_UART_TxCpltCallback() -> OnTxCplt() wakes it at
///   once; without that hook it sees the transfer end within 1 ms (the HAL's
///   state, checked every 1 ms). Bare metal (no semaphore): HAL_UART_Transmit(),
///   polled.
/// - **DMA (optional):** CreateDma() receives by DMA into a buffer the
///   application supplies, with one interrupt per burst (the line going idle,
///   or half/all of the buffer filled: HAL_UARTEx_ReceiveToIdle_DMA()) instead
///   of one per byte; HAL_UARTEx_RxEventCallback() -> OnRxEvent(). A UART with a
///   TX DMA stream linked (huart->hdmatx) also sends by DMA. Needs a HAL with
///   receive-to-idle (HAL_UART_RECEPTION_TOIDLE: STM32Cube F4 1.26+, H7 1.10+).
///   On a Cortex-M7 with the D-cache on, the transport keeps the DMA buffers
///   coherent; the receive buffer must be 32-byte aligned and a multiple of 32
///   bytes, in RAM the DMA can reach (not DTCM). With TX DMA, the DMA reads the
///   frame where Send() finds it: the header and CRC on the sending task's
///   stack and the payload in the ByteWriter's buffer, so task stacks and the
///   heap must be in RAM the DMA can reach too (on an STM32H7, not DTCM for
///   DMA1/DMA2); otherwise leave hdmatx unlinked and send by interrupt.
///   Keep the DMA half-transfer interrupt on, and its latency under the time
///   half the buffer takes to fill: a missed half-transfer event looks the
///   same as no new data, and a whole buffer of bytes is lost uncounted.
/// - **Reception never stays off:** if re-arming the receive interrupt fails
///   (HAL_BUSY: the interrupt landed while a Transmit call held the HAL's
///   handle lock), the next Receive() re-arms it.
///
/// Receive() returns RECEIVE_NO_DATA after DMQ_UART_RECV_TIMEOUT_MS with no
/// frame (SetRecvTimeout()). Sizes and timeouts: DMQ_UART_* in
/// DelegateMQConfig.h. Frame errors are counted and reported
/// (SetRecvErrorHandler()).
///
/// Wiring, in the application:
/// @code
/// dmq::transport::Stm32UartTransport* g_uartTransportInstance = nullptr;
/// extern "C" void HAL_UART_RxCpltCallback(UART_HandleTypeDef* h)
///     { if (g_uartTransportInstance) g_uartTransportInstance->OnRxCplt(); }
/// extern "C" void HAL_UART_ErrorCallback(UART_HandleTypeDef* h)
///     { if (g_uartTransportInstance) g_uartTransportInstance->OnRxError(); }
/// // Optional: wakes Send() the moment a frame is out
/// extern "C" void HAL_UART_TxCpltCallback(UART_HandleTypeDef* h)
///     { if (g_uartTransportInstance) g_uartTransportInstance->OnTxCplt(); }
/// // With CreateDma():
/// extern "C" void HAL_UARTEx_RxEventCallback(UART_HandleTypeDef* h, uint16_t size)
///     { if (g_uartTransportInstance) g_uartTransportInstance->OnRxEvent(size); }
/// @endcode
/// (check `h` against the transport's UART if other UARTs use these callbacks).

// STM32 HAL for the chip family: the first family HAL on the include path, or
// the header named by DMQ_STM32_HAL_HEADER (e.g. -DDMQ_STM32_HAL_HEADER=\"stm32g4xx_hal.h\").
// The UART calls used here are the same across the families' HALs.
#if defined(DMQ_STM32_HAL_HEADER)
    #include DMQ_STM32_HAL_HEADER
#elif __has_include("stm32h7xx_hal.h")
    #include "stm32h7xx_hal.h"
#elif __has_include("stm32f4xx_hal.h")
    #include "stm32f4xx_hal.h"
#elif __has_include("stm32f7xx_hal.h")
    #include "stm32f7xx_hal.h"
#elif __has_include("stm32g4xx_hal.h")
    #include "stm32g4xx_hal.h"
#elif __has_include("stm32l4xx_hal.h")
    #include "stm32l4xx_hal.h"
#else
    #error "Stm32UartTransport: no STM32 HAL found; define DMQ_STM32_HAL_HEADER"
#endif
#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/port/transport/framed-stream/FramedStreamTransport.h"
#include "delegate-mq/port/transport/framed-stream/IsrByteStream.h"
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace dmq::transport {
class Stm32UartTransport;
}

// The active transport, for the C HAL callbacks to reach it (see above).
// Defined by the application.
extern dmq::transport::Stm32UartTransport* g_uartTransportInstance;

namespace dmq::transport {

class Stm32UartTransport : public FramedStreamTransport<dmq::UART_MAX_PAYLOAD>, private IByteStream
{
public:
    Stm32UartTransport() { SetReportName("Stm32UartTransport"); }
    explicit Stm32UartTransport(UART_HandleTypeDef* huart) : m_huart(huart) { SetReportName("Stm32UartTransport"); }

    ~Stm32UartTransport() { Close(); }

    /// @brief Start interrupt-driven reception on a UART the HAL has
    /// initialized (HAL_UART_Init()), and hook the HAL callbacks to this.
    /// @param huart the UART handle (e.g. &huart6)
    /// @return 0, or -1 (no handle, or reception didn't start)
    int Create(UART_HandleTypeDef* huart)
    {
        Close();    // a second Create() stops the first session before starting another
        if (huart == nullptr)
            return -1;
        m_huart = huart;

        // Startup noise may have left error flags set
        __HAL_UART_CLEAR_OREFLAG(m_huart);
        __HAL_UART_CLEAR_NEFLAG(m_huart);
        __HAL_UART_CLEAR_FEFLAG(m_huart);

        m_rx.Clear();   // reception is off: no producer running
        m_dmaBuf = nullptr;
        m_dmaLen = 0;
        g_uartTransportInstance = this;
        // One byte at a time: OnRxCplt() re-arms for the next
        if (StartRx() != HAL_OK) {
            g_uartTransportInstance = nullptr;   // nothing hooked on failure
            m_huart = nullptr;
            return -1;
        }
        m_receiving = true;
        SetStream(this);
        return 0;
    }

#if defined(HAL_UART_RECEPTION_TOIDLE)
    /// @brief Start DMA reception: circular DMA into `dmaBuf`, an interrupt
    /// (OnRxEvent()) each time the line goes idle or half/all the buffer fills.
    /// @param huart  A UART with an RX DMA stream linked (huart->hdmarx,
    ///               __HAL_LINKDMA), preferably in DMA_CIRCULAR mode (normal
    ///               mode works: reception restarts after each event).
    /// @param dmaBuf Receive buffer, owned by the application, alive until
    ///               Close(); size it for the bytes between two events (half of
    ///               it fills at most per interrupt). Cortex-M7 with D-cache:
    ///               32-byte aligned, a multiple of 32 bytes, not in DTCM.
    /// @param dmaLen The size of dmaBuf in bytes (at least 2).
    /// @return 0, or -1 (no handle or RX DMA, a cache-misaligned buffer, or
    ///         reception didn't start)
    int CreateDma(UART_HandleTypeDef* huart, uint8_t* dmaBuf, uint16_t dmaLen)
    {
        Close();
        if (huart == nullptr || huart->hdmarx == nullptr || dmaBuf == nullptr || dmaLen < 2)
            return -1;
#if defined(__DCACHE_PRESENT) && (__DCACHE_PRESENT == 1U)
        if ((SCB->CCR & SCB_CCR_DC_Msk) != 0U &&
            ((reinterpret_cast<uintptr_t>(dmaBuf) % 32u) != 0u || (dmaLen % 32u) != 0u))
            return -1;   // invalidating it would discard neighbouring data
#endif
        m_huart = huart;
        __HAL_UART_CLEAR_OREFLAG(m_huart);
        __HAL_UART_CLEAR_NEFLAG(m_huart);
        __HAL_UART_CLEAR_FEFLAG(m_huart);

        m_rx.Clear();
        m_dmaBuf = dmaBuf;
        m_dmaLen = dmaLen;
        g_uartTransportInstance = this;
        if (StartRx() != HAL_OK) {
            g_uartTransportInstance = nullptr;
            m_huart = nullptr;
            m_dmaBuf = nullptr;
            return -1;
        }
        m_receiving = true;
        SetStream(this);
        return 0;
    }

    /// @brief From HAL_UARTEx_RxEventCallback(huart, size): DMA reception
    /// moved on (idle line, half or full buffer). Interrupt context. Copies
    /// the new bytes into the receive ring.
    /// @details The position comes from the DMA stream's counter, not `size`:
    /// the idle-line event (UART interrupt) and the half/full events (DMA
    /// interrupt) can arrive out of order around a wrap, and a late "full"
    /// event's `size` would copy the whole buffer again. The UART and DMA
    /// interrupts must share one preemption priority (neither may interrupt
    /// the other: the receive ring has one producer).
    void OnRxEvent(uint16_t size)
    {
        if (!m_huart || !m_dmaBuf || !m_huart->hdmarx || size > m_dmaLen)
            return;
        const uint16_t remaining = static_cast<uint16_t>(__HAL_DMA_GET_COUNTER(m_huart->hdmarx));
        if (remaining > m_dmaLen)
            return;
        TakeDmaBytes(static_cast<uint16_t>(m_dmaLen - remaining));
        // DMA in normal (not circular) mode stops after an event: restart it
        if (m_huart->RxState == HAL_UART_STATE_READY && StartRx() != HAL_OK)
            m_rxRearm.store(true, std::memory_order_release);
    }
#endif

    /// @brief Stop: Send() and Receive() fail from here on, and reception
    /// stops. Waits for a Send() or Receive() in progress. Does nothing to a
    /// UART this transport never started (a handle given only to the constructor).
    /// Task context: waits for the DMA stream to stop, so a Create() right
    /// after finds the UART ready.
    void Close()
    {
        SetStream(nullptr);
        if (m_receiving && m_huart) {
            // Blocking abort: with DMA, the _IT variant leaves RxState busy until
            // its callback, and an immediate CreateDma() would get HAL_BUSY.
            // Its only failure is a DMA abort timeout, after which the HAL has
            // still reset the UART's receive state
            (void)HAL_UART_AbortReceive(m_huart);
        }
        m_receiving = false;
        m_rxRearm.store(false, std::memory_order_release);
        if (g_uartTransportInstance == this)
            g_uartTransportInstance = nullptr;
    }

    /// @brief From HAL_UART_RxCpltCallback(): a byte arrived. Interrupt context.
    void OnRxCplt()
    {
        if (!m_huart)
            return;
        m_rx.PutFromIsr(m_rxByte);   // wakes Receive()
        if (HAL_UART_Receive_IT(m_huart, &m_rxByte, 1) != HAL_OK) {
            m_rxRearm.store(true, std::memory_order_release);   // the next Receive() retries it
        }
    }

    /// @brief From HAL_UART_TxCpltCallback(): a transmit finished. Interrupt
    /// context. Optional: without it, Send() notices within 1 ms.
    void OnTxCplt()
    {
#if defined(DMQ_HAS_SEMAPHORE)
        m_txDone.Signal();
#endif
    }

    /// @brief From HAL_UART_ErrorCallback(). Interrupt context.
    /// @details A blocking UART error (e.g. overrun) makes the HAL abort the
    /// interrupt-driven receive, so no further bytes would ever arrive. Clear
    /// the error flags and re-arm single-byte reception. For non-blocking
    /// errors (noise/framing/parity) the HAL keeps receiving, RxState stays
    /// busy, and re-arming is skipped. A frame the error corrupted fails its
    /// CRC in Receive().
    void OnRxError()
    {
        if (!m_huart)
            return;
#if defined(HAL_UART_RECEPTION_TOIDLE)
        // With DMA, the HAL treats every error (noise and framing too) as
        // blocking and aborts reception. Keep what arrived since the last
        // event before restarting at the buffer's start; the stream's counter
        // still holds where it stopped.
        if (m_dmaBuf && m_huart->hdmarx) {
            const uint16_t remaining = static_cast<uint16_t>(__HAL_DMA_GET_COUNTER(m_huart->hdmarx));
            if (remaining <= m_dmaLen)
                TakeDmaBytes(static_cast<uint16_t>(m_dmaLen - remaining));
        }
#endif
#if defined(DMQ_HAS_SEMAPHORE)
        // A transmit DMA error also ends here, with the transmit over (gState
        // READY): latch it for Write() before a receive restart clears ErrorCode
        if ((m_huart->ErrorCode & HAL_UART_ERROR_DMA) != 0U && m_txDmaBusy.load(std::memory_order_acquire) &&
            m_huart->gState == HAL_UART_STATE_READY) {
            m_txDmaError.store(true, std::memory_order_release);
            m_txDone.Signal();
        }
#endif
        m_uartErrors.store(m_uartErrors.load(std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
        __HAL_UART_CLEAR_OREFLAG(m_huart);
        __HAL_UART_CLEAR_NEFLAG(m_huart);
        __HAL_UART_CLEAR_FEFLAG(m_huart);
        if (m_huart->RxState == HAL_UART_STATE_READY && StartRx() != HAL_OK) {
            m_rxRearm.store(true, std::memory_order_release);
        }
    }

    /// @brief Received bytes dropped because the receive ring was full.
    /// Non-zero means DMQ_UART_RX_RING_SIZE is too small for the traffic, or
    /// Receive() isn't called often enough.
    uint32_t GetRxOverflowCount() const { return m_rx.GetOverflowCount(); }

    /// @brief UART errors reported to OnRxError() (noise, framing, overrun).
    /// With CreateDma() each one aborts and restarts the DMA reception (the
    /// bytes received so far are kept); the byte in error may fail its frame.
    /// Each new error is also reported to the error hook by the next Receive()
    /// (`TRANSPORT/TRANSPORT_ERR_RX_HW_ERROR`, aux = errors since the last report).
    uint32_t GetUartErrorCount() const { return m_uartErrors.load(std::memory_order_relaxed); }

private:
    // IByteStream
    bool Write(const uint8_t* data, size_t len) override
    {
#if defined(DMQ_HAS_SEMAPHORE)
        const auto deadline = dmq::Clock::now() + dmq::UART_TX_TIMEOUT;
        while (len > 0) {
            const uint16_t chunk = static_cast<uint16_t>(len > 0xFFFF ? 0xFFFF : len);
            while (m_txDone.Wait(std::chrono::milliseconds(0))) {}   // a stale completion
            HAL_StatusTypeDef rc;
            const bool dma = (m_huart->hdmatx != nullptr);
            if (dma) {
                CleanTxCache(data, chunk);
                m_txDmaError.store(false, std::memory_order_relaxed);
                m_txDmaBusy.store(true, std::memory_order_release);
                rc = HAL_UART_Transmit_DMA(m_huart, const_cast<uint8_t*>(data), chunk);
            } else {
                rc = HAL_UART_Transmit_IT(m_huart, const_cast<uint8_t*>(data), chunk);
            }
            if (rc != HAL_OK) {
                m_txDmaBusy.store(false, std::memory_order_release);
                return false;
            }
            // Sleep until the frame is out: OnTxCplt() wakes this at once;
            // without it, the HAL's state is checked every 1 ms
            while (m_huart->gState != HAL_UART_STATE_READY) {
                if (dmq::Clock::now() >= deadline) {
                    // Gives up anyway: the frame is reported lost either way
                    (void)HAL_UART_AbortTransmit(m_huart);
                    m_txDmaBusy.store(false, std::memory_order_release);
                    return false;
                }
                (void)m_txDone.Wait(std::chrono::milliseconds(1));
            }
            // A DMA error also ends the transfer with gState READY: not sent.
            // OnRxError() latched it (a receive restart may since have cleared
            // ErrorCode)
            m_txDmaBusy.store(false, std::memory_order_release);
            if (dma && (m_txDmaError.load(std::memory_order_acquire) ||
                        (m_huart->ErrorCode & HAL_UART_ERROR_DMA) != 0U))
                return false;
            data += chunk;
            len -= chunk;
        }
        return true;
#else
        // Bare metal: no semaphore to sleep on, so the HAL's polled transmit
        const uint32_t timeout = static_cast<uint32_t>(dmq::UART_TX_TIMEOUT.count());
        while (len > 0) {
            const uint16_t chunk = static_cast<uint16_t>(len > 0xFFFF ? 0xFFFF : len);
            const HAL_StatusTypeDef rc = HAL_UART_Transmit(m_huart, const_cast<uint8_t*>(data), chunk, timeout);
            if (rc != HAL_OK)
                return false;
            data += chunk;
            len -= chunk;
        }
        return true;
#endif
    }

    int Read(uint8_t* buf, size_t len, dmq::Duration timeout) override
    {
        RearmRxIfNeeded();
        return m_rx.Read(buf, len, timeout);
    }

    // The receiving thread, outside the transport's locks: bytes the ring
    // dropped, then the UART errors OnRxError() counted since the last call
    bool TakeError(StreamFault& fault) override
    {
        if (m_rx.TakeError(fault))
            return true;
        const uint32_t errors = m_uartErrors.load(std::memory_order_relaxed);
        if (errors == m_uartErrorsReported)
            return false;
        fault.code = TRANSPORT_ERR_RX_HW_ERROR;
        fault.count = errors - m_uartErrorsReported;
        fault.name = "Stm32UartTransport";
        m_uartErrorsReported = errors;
        return true;
    }

    /// @brief Re-arm reception that an interrupt couldn't (HAL_BUSY). The
    /// receiving thread only (Read()), so two tasks never arm it at once.
    void RearmRxIfNeeded()
    {
        if (m_rxRearm.load(std::memory_order_acquire) && m_receiving && m_huart) {
            m_rxRearm.store(false, std::memory_order_release);
            if (m_huart->RxState == HAL_UART_STATE_READY && StartRx() != HAL_OK) {
                m_rxRearm.store(true, std::memory_order_release);   // try again next time
            }
        }
    }

    /// @brief Arm reception in the active mode: one byte by interrupt, or DMA
    /// from the start of the buffer.
    HAL_StatusTypeDef StartRx()
    {
#if defined(HAL_UART_RECEPTION_TOIDLE)
        if (m_dmaBuf) {
            m_dmaPos = 0;
            return HAL_UARTEx_ReceiveToIdle_DMA(m_huart, m_dmaBuf, m_dmaLen);
        }
#endif
        return HAL_UART_Receive_IT(m_huart, &m_rxByte, 1);
    }

    /// @brief Move the DMA buffer's new bytes, up to `pos`, into the receive ring.
    /// Interrupt context.
    void TakeDmaBytes(uint16_t pos)
    {
        if (pos == m_dmaPos)
            return;
        InvalidateRxCache();
        if (pos > m_dmaPos) {
            m_rx.PutFromIsr(m_dmaBuf + m_dmaPos, static_cast<size_t>(pos - m_dmaPos));
        } else {   // wrapped around the circular buffer
            m_rx.PutFromIsr(m_dmaBuf + m_dmaPos, static_cast<size_t>(m_dmaLen - m_dmaPos));
            if (pos > 0)
                m_rx.PutFromIsr(m_dmaBuf, pos);
        }
        m_dmaPos = (pos == m_dmaLen) ? 0 : pos;
    }

    /// @brief Cortex-M7 D-cache: drop stale lines over the DMA receive buffer.
    void InvalidateRxCache()
    {
#if defined(__DCACHE_PRESENT) && (__DCACHE_PRESENT == 1U)
        if ((SCB->CCR & SCB_CCR_DC_Msk) != 0U)
            SCB_InvalidateDCache_by_Addr(reinterpret_cast<uint32_t*>(m_dmaBuf), static_cast<int32_t>(m_dmaLen));
#endif
    }

    /// @brief Cortex-M7 D-cache: write the frame to RAM before the DMA reads it.
    static void CleanTxCache(const uint8_t* data, uint16_t len)
    {
#if defined(__DCACHE_PRESENT) && (__DCACHE_PRESENT == 1U)
        if ((SCB->CCR & SCB_CCR_DC_Msk) != 0U) {
            // Cleaning whole 32-byte lines around the frame only writes back
            const uintptr_t start = reinterpret_cast<uintptr_t>(data) & ~static_cast<uintptr_t>(31u);
            const uintptr_t end = (reinterpret_cast<uintptr_t>(data) + len + 31u) & ~static_cast<uintptr_t>(31u);
            SCB_CleanDCache_by_Addr(reinterpret_cast<uint32_t*>(start), static_cast<int32_t>(end - start));
        }
#else
        (void)data;
        (void)len;
#endif
    }

    UART_HandleTypeDef* m_huart = nullptr;
    bool m_receiving = false;  ///< Create() started reception; Close() stops it
    uint8_t m_rxByte = 0;      ///< The HAL's one-byte receive target
    IsrByteStream<> m_rx{ "Stm32UartTransport" };      ///< Interrupt -> Receive()
    std::atomic<bool> m_rxRearm{ false };   ///< An interrupt couldn't re-arm reception
    uint8_t* m_dmaBuf = nullptr;   ///< CreateDma(): the application's receive buffer
    uint16_t m_dmaLen = 0;
    uint16_t m_dmaPos = 0;         ///< Where the next new byte starts (interrupt context only)
    std::atomic<uint32_t> m_uartErrors{ 0 };   ///< OnRxError() calls (written in the interrupt only)
    uint32_t m_uartErrorsReported = 0;          ///< m_uartErrors at the last report (Read() only)
#if defined(DMQ_HAS_SEMAPHORE)
    dmq::Semaphore m_txDone;   ///< OnTxCplt() -> Write()
    std::atomic<bool> m_txDmaBusy{ false };    ///< Write() has a DMA transmit going
    std::atomic<bool> m_txDmaError{ false };   ///< OnRxError() saw it end in a DMA error
#endif
};

} // namespace dmq::transport

#endif // STM32_UART_TRANSPORT_H
