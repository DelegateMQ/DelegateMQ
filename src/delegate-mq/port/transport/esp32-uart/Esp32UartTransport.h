#ifndef DMQ_ESP32_UART_TRANSPORT_H
#define DMQ_ESP32_UART_TRANSPORT_H

/// @file Esp32UartTransport.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief ESP-IDF UART (`driver/uart.h`) `IByteStream` and `FramedStreamTransport`
/// adapter for ESP32, ESP32-S3, ESP32-C3, ESP32-C6, and ESP32-H2.
///
/// @details
/// The application installs and configures the ESP-IDF UART driver once
/// (`uart_driver_install` with an RX ring buffer, `uart_param_config`,
/// `uart_set_pin`, and optionally `uart_set_mode(port, UART_MODE_RS485_HALF_DUPLEX)`
/// for hardware RS-485 DE control), then attaches `Esp32UartTransport::Create(port)`.
///
/// ESP-IDF's UART driver already uses an ISR-driven FreeRTOS RX ring buffer, so
/// `Read()` blocks cleanly inside `uart_read_bytes()` with zero extra software
/// ring overhead. Also exposes `Esp32UartByteStream` for composing with
/// `Rs485Transport` when software DE/RE GPIO control is needed.
///
/// **Receive errors.** ESP-IDF reports dropped bytes (hardware FIFO overflow,
/// full ring buffer) and framing/parity errors only on the driver's event
/// queue. Pass that queue (from `uart_driver_install()`) to Create() and the
/// transport takes the events and reports them by the next Receive()
/// (`TRANSPORT/TRANSPORT_ERR_RX_OVERFLOW` and `TRANSPORT_ERR_RX_HW_ERROR`, aux =
/// events since the last report); the application must not read that queue
/// as well. Without it, lost bytes show only as frames failing their CRC.
///
/// **Send.** `uart_write_bytes()` waits, without a timeout, for room in the TX
/// ring buffer (or the FIFO, without one). With hardware flow control and a
/// peer that holds CTS, Send() waits until it releases it.

#include "driver/uart.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/port/transport/framed-stream/FramedStreamTransport.h"
#include "delegate-mq/port/transport/common/TransportError.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>

namespace dmq::transport {

/// @brief ESP-IDF UART `IByteStream` (usable directly or wrapped in `Rs485Transport`).
class Esp32UartByteStream : public IByteStream
{
public:
    Esp32UartByteStream() = default;

    /// @param port          An ESP-IDF UART port with the driver installed
    /// @param txTimeoutMs   WaitTxDone()'s limit
    /// @param flushInputOnAttach Drop bytes received before attaching
    /// @param events        Optional: the driver's event queue
    ///                      (`uart_driver_install()`), to report receive errors
    ///                      (see the file comment). Not read by anyone else.
    /// @return 0, or -1: an invalid port, the driver not installed, or the flush failed
    int Attach(uart_port_t port,
               uint32_t txTimeoutMs = static_cast<uint32_t>(dmq::UART_TX_TIMEOUT.count()),
               bool flushInputOnAttach = true,
               QueueHandle_t events = nullptr)
    {
        if (port < UART_NUM_0 || port >= UART_NUM_MAX || !uart_is_driver_installed(port)) {
            return -1;
        }
        if (flushInputOnAttach && uart_flush_input(port) != ESP_OK) {
            return -1;
        }
        m_port = port;
        m_txTimeoutMs = txTimeoutMs;
        m_events = events;
        m_overflows = m_hwErrors = 0u;
        m_open.store(true, std::memory_order_release);
        return 0;
    }

    void Detach()
    {
        m_open.store(false, std::memory_order_release);
    }

    /// @brief Block until the hardware TX FIFO and shift register are empty
    /// (useful as `Rs485Config::flushTx`).
    bool WaitTxDone() const
    {
        if (!m_open.load(std::memory_order_acquire)) {
            return false;
        }
        return uart_wait_tx_done(m_port, MsToTicks(static_cast<int64_t>(m_txTimeoutMs))) == ESP_OK;
    }

    bool Write(const uint8_t* data, size_t len) override
    {
        if (!m_open.load(std::memory_order_acquire)) {
            return false;
        }
        size_t offset = 0u;
        while (offset < len) {
            if (!m_open.load(std::memory_order_acquire)) {
                return false;
            }
            const int wrote = uart_write_bytes(m_port, data + offset, len - offset);
            if (wrote < 0) {
                return false;
            }
            offset += static_cast<size_t>(wrote);
        }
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
        // Rounded up: a wait under 1 ms still waits
        const int64_t ms = std::chrono::ceil<std::chrono::milliseconds>(timeout).count();
        const int n = uart_read_bytes(m_port, buf, static_cast<uint32_t>(len), MsToTicks(ms));
        CountEvents();
        return (n < 0) ? -1 : n;
    }

    /// @brief Receive errors from the driver's event queue (Attach()), since
    /// the last call. FramedStreamTransport reports them outside its locks.
    bool TakeError(StreamFault& fault) override
    {
        if (m_overflows != 0u) {
            fault.code = TRANSPORT_ERR_RX_OVERFLOW;
            fault.count = m_overflows;
            fault.what = m_overflowLogged ? nullptr : "receive overflow: bytes dropped (bigger RX buffer, or flow control?)";
            m_overflowLogged = true;
            m_overflows = 0u;
        } else if (m_hwErrors != 0u) {
            fault.code = TRANSPORT_ERR_RX_HW_ERROR;
            fault.count = m_hwErrors;
            m_hwErrors = 0u;
        } else {
            return false;
        }
        fault.name = "Esp32UartTransport";
        return true;
    }

private:
    // The reading thread: take the driver's events without waiting
    void CountEvents()
    {
        if (m_events == nullptr) {
            return;
        }
        uart_event_t ev;
        for (int i = 0; i < 16 && xQueueReceive(m_events, &ev, 0) == pdTRUE; ++i) {
            switch (ev.type) {
            case UART_FIFO_OVF:
            case UART_BUFFER_FULL:
                ++m_overflows;
                break;
            case UART_FRAME_ERR:
            case UART_PARITY_ERR:
                ++m_hwErrors;
                break;
            default:
                break;   // data, break, pattern: nothing to report
            }
        }
    }

    static TickType_t MsToTicks(int64_t ms) noexcept
    {
        if (ms <= 0) {
            return 0;
        }
        const uint64_t ticks = (static_cast<uint64_t>(ms) * static_cast<uint64_t>(configTICK_RATE_HZ) + 999u) / 1000u;
        // Below portMAX_DELAY, which would mean "forever"
        const uint64_t maxTicks = static_cast<uint64_t>(portMAX_DELAY) - 1u;
        return (ticks == 0u) ? 1 : static_cast<TickType_t>(ticks > maxTicks ? maxTicks : ticks);
    }

    uart_port_t       m_port = UART_NUM_0;
    uint32_t          m_txTimeoutMs = static_cast<uint32_t>(dmq::UART_TX_TIMEOUT.count());
    std::atomic<bool> m_open{ false };
    QueueHandle_t     m_events = nullptr;   ///< The driver's event queue, or none
    uint32_t          m_overflows = 0u;     ///< Since the last TakeError() (reading thread only)
    uint32_t          m_hwErrors = 0u;
    bool              m_overflowLogged = false;
};

/// @brief ESP-IDF UART transport built on `FramedStreamTransport`.
/// @tparam MaxPayload Maximum DelegateMQ payload bytes per frame.
template <size_t MaxPayload = dmq::UART_MAX_PAYLOAD>
class Esp32UartTransport : public FramedStreamTransport<MaxPayload>
{
public:
    Esp32UartTransport() { this->SetReportName("Esp32UartTransport"); }
    ~Esp32UartTransport() { Close(); }

    Esp32UartTransport(const Esp32UartTransport&) = delete;
    Esp32UartTransport& operator=(const Esp32UartTransport&) = delete;

    /// @brief Attach an already-installed ESP-IDF UART port (e.g. `UART_NUM_1`).
    /// @param events Optional: the driver's event queue, to report receive
    /// errors (see the file comment).
    /// @return 0 on success, -1 if `port` is invalid or its driver isn't installed.
    int Create(uart_port_t port,
               uint32_t txTimeoutMs = static_cast<uint32_t>(dmq::UART_TX_TIMEOUT.count()),
               bool flushInput = true,
               QueueHandle_t events = nullptr)
    {
        Close();
        if (m_stream.Attach(port, txTimeoutMs, flushInput, events) != 0) {
            return -1;
        }
        this->SetStream(&m_stream);
        return 0;
    }

    /// @brief Detach from the UART (does not uninstall the ESP-IDF UART driver).
    void Close()
    {
        m_stream.Detach();
        this->SetStream(nullptr);
    }

    /// @brief Access the underlying `IByteStream` (e.g. for `WaitTxDone()` or `Rs485Transport`).
    Esp32UartByteStream& GetByteStream() { return m_stream; }

private:
    Esp32UartByteStream m_stream;
};

} // namespace dmq::transport

#endif // DMQ_ESP32_UART_TRANSPORT_H
