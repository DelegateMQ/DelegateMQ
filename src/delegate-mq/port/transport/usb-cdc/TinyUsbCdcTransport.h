#ifndef DMQ_TINYUSB_CDC_TRANSPORT_H
#define DMQ_TINYUSB_CDC_TRANSPORT_H

/// @file TinyUsbCdcTransport.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief TinyUSB CDC (`tud_cdc_n_*`) `FramedStreamTransport` adapter for
/// RP2040/RP2350, ESP32-S2/S3 (esp_tinyusb), nRF52, STM32, and SAMD targets.
/// Interoperates directly with `SerialTransport` on the PC host.
///
/// @details
/// Requires TinyUSB (`tusb.h`) with `CFG_TUD_CDC >= 1`.
/// - `Write()` streams bytes into TinyUSB's CDC TX FIFO (waiting up to
///   `txTimeoutMs` if the FIFO is momentarily full), and `EndWrite()` calls
///   `tud_cdc_n_write_flush()` once per complete DelegateMQ frame.
/// - `Read()` drains `tud_cdc_n_read()`. Call `OnRxCallback()` from TinyUSB's
///   `tud_cdc_rx_cb(uint8_t itf)` to wake `Receive()` immediately via
///   `dmq::Semaphore` on RTOS ports (optional; without it, `Read()` polls at
///   1 ms intervals).

#include "tusb.h"
#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/port/transport/framed-stream/FramedStreamTransport.h"
#if defined(DMQ_HAS_SEMAPHORE)
#include "delegate-mq/delegate/Semaphore.h"
#include <optional>
#endif

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>

namespace dmq::transport {

/// @brief TinyUSB CDC transport built on `FramedStreamTransport`.
/// @tparam MaxPayload Maximum DelegateMQ payload bytes per frame.
template <size_t MaxPayload = dmq::UART_MAX_PAYLOAD>
class TinyUsbCdcTransport : public FramedStreamTransport<MaxPayload>, private IByteStream
{
public:
    TinyUsbCdcTransport()
    {
        this->SetReportName("TinyUsbCdcTransport");
#if defined(DMQ_HAS_SEMAPHORE)
        // Here, not in Create(): tud_cdc_rx_cb() may call OnRxCallback() at any time
        m_rxSem.emplace();
#endif
    }
    ~TinyUsbCdcTransport() { Close(); }

    TinyUsbCdcTransport(const TinyUsbCdcTransport&) = delete;
    TinyUsbCdcTransport& operator=(const TinyUsbCdcTransport&) = delete;

    /// @brief Attach to TinyUSB CDC interface `itf` (0..CFG_TUD_CDC-1).
    /// @param itf          TinyUSB CDC interface index (default 0).
    /// @param txTimeoutMs  Max time (ms) `Write()` waits for TX FIFO space.
    /// @param requireConn  If true, `Write()` fails when host DTR is not asserted (`!tud_cdc_n_connected`).
    /// @return 0 on success, -1 if `itf` is not below `CFG_TUD_CDC`.
    int Create(uint8_t itf = 0u,
               uint32_t txTimeoutMs = static_cast<uint32_t>(dmq::UART_TX_TIMEOUT.count()),
               bool requireConn = false)
    {
        Close();
        if (itf >= CFG_TUD_CDC) {
            return -1;   // TinyUSB indexes its interfaces without a check
        }
        m_itf = itf;
        m_txTimeoutMs = txTimeoutMs;
        m_requireConn = requireConn;
#if defined(DMQ_HAS_SEMAPHORE)
        while (m_rxSem->Wait(std::chrono::milliseconds(0))) {}   // stale wake-ups
#endif
        m_open.store(true, std::memory_order_release);
        this->SetStream(this);
        return 0;
    }

    /// @brief Detach from TinyUSB CDC and wake any blocked Receive().
    void Close()
    {
        m_open.store(false, std::memory_order_release);
#if defined(DMQ_HAS_SEMAPHORE)
        if (m_rxSem.has_value()) {
            (void)m_rxSem->Signal();
        }
#endif
        this->SetStream(nullptr);
    }

    /// @brief Optional: call from `tud_cdc_rx_cb(uint8_t itf)` to wake `Receive()`
    /// immediately instead of waiting for the 1 ms poll step.
    void OnRxCallback(uint8_t itf = 0u)
    {
        if (itf != m_itf) {
            return;
        }
#if defined(DMQ_HAS_SEMAPHORE)
        if (m_rxSem.has_value()) {
            (void)m_rxSem->Signal();
        }
#endif
    }

private:
    bool Write(const uint8_t* data, size_t len) override
    {
        if (!m_open.load(std::memory_order_acquire)) {
            return false;
        }
        if (m_requireConn && !tud_cdc_n_connected(m_itf)) {
            return false;
        }

        size_t offset = 0u;
        const auto deadline = dmq::Clock::now() + std::chrono::milliseconds(m_txTimeoutMs);
        while (offset < len) {
            if (!m_open.load(std::memory_order_acquire)) {
                return false;
            }
            if (m_requireConn && !tud_cdc_n_connected(m_itf)) {
                return false;
            }

            const uint32_t avail = tud_cdc_n_write_available(m_itf);
            if (avail > 0u) {
                const size_t rem = len - offset;
                const uint32_t toWrite = (rem < static_cast<size_t>(avail))
                    ? static_cast<uint32_t>(rem)
                    : avail;
                const uint32_t wrote = tud_cdc_n_write(m_itf, data + offset, toWrite);
                offset += wrote;
                if (offset < len) {
                    // The return is the bytes queued for the host; none is no failure
                    (void)tud_cdc_n_write_flush(m_itf);
                }
                if (wrote > 0u) {
                    continue;
                }
            } else {
                (void)tud_cdc_n_write_flush(m_itf);
            }
            // No room, or nothing taken: wait, within the frame's deadline
            if (dmq::Clock::now() >= deadline) {
                return false;
            }
            dmq::ThisThread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    }

    bool EndWrite() override
    {
        if (!m_open.load(std::memory_order_acquire)) {
            return false;
        }
        (void)tud_cdc_n_write_flush(m_itf);
        return true;
    }

    int Read(uint8_t* buf, size_t len, dmq::Duration timeout) override
    {
        if (!m_open.load(std::memory_order_acquire)) {
            return -1;
        }
        if (len == 0u) {
            return 0;
        }

        uint32_t avail = tud_cdc_n_available(m_itf);
        if (avail > 0u) {
            const uint32_t n = tud_cdc_n_read(m_itf, buf, static_cast<uint32_t>(len));
            return static_cast<int>(n);
        }

        const auto deadline = dmq::Clock::now() + timeout;
        for (;;) {
            if (!m_open.load(std::memory_order_acquire)) {
                return -1;
            }
            avail = tud_cdc_n_available(m_itf);
            if (avail > 0u) {
                const uint32_t n = tud_cdc_n_read(m_itf, buf, static_cast<uint32_t>(len));
                return static_cast<int>(n);
            }
            const auto now = dmq::Clock::now();
            if (now >= deadline) {
                return 0;
            }
            // Short steps: without OnRxCallback() nothing else wakes this
            const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
            const auto step = (rem.count() >= 2) ? std::chrono::milliseconds(2) : std::chrono::milliseconds(1);
#if defined(DMQ_HAS_SEMAPHORE)
            if (m_rxSem.has_value()) {
                (void)m_rxSem->Wait(step);
            } else {
                dmq::ThisThread::sleep_for(step);
            }
#else
            dmq::ThisThread::sleep_for(step);
#endif
        }
    }

    uint8_t           m_itf = 0u;
    uint32_t          m_txTimeoutMs = static_cast<uint32_t>(dmq::UART_TX_TIMEOUT.count());
    bool              m_requireConn = false;
    std::atomic<bool> m_open{ false };
#if defined(DMQ_HAS_SEMAPHORE)
    std::optional<dmq::Semaphore> m_rxSem;
#endif
};

} // namespace dmq::transport

#endif // DMQ_TINYUSB_CDC_TRANSPORT_H
