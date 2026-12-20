#ifndef DMQ_ESP32_USB_SERIAL_JTAG_TRANSPORT_H
#define DMQ_ESP32_USB_SERIAL_JTAG_TRANSPORT_H

/// @file Esp32UsbSerialJtagTransport.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief ESP-IDF built-in USB-Serial/JTAG CDC `FramedStreamTransport` adapter
/// for ESP32-S3, ESP32-C3, ESP32-C6, and ESP32-H2.
///
/// @details
/// Interoperates directly with `SerialTransport` on the PC host over the chip's
/// native USB port with no external USB-UART bridge or TinyUSB stack required.
/// The application installs the driver once via `usb_serial_jtag_driver_install()`
/// (with `tx_buffer_size` and `rx_buffer_size` >= 256) and then calls `Create()`.
///
/// @note When using USB-Serial/JTAG as a binary DelegateMQ link, disable
/// `CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG` and `CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG`
/// in sdkconfig so ESP_LOG output does not share the same USB CDC stream.

#include "driver/usb_serial_jtag.h"
#include "freertos/FreeRTOS.h"

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/port/transport/framed-stream/FramedStreamTransport.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>

namespace dmq::transport {

/// @brief ESP-IDF USB-Serial/JTAG CDC transport built on `FramedStreamTransport`.
/// @tparam MaxPayload Maximum DelegateMQ payload bytes per frame.
template <size_t MaxPayload = dmq::UART_MAX_PAYLOAD>
class Esp32UsbSerialJtagTransport : public FramedStreamTransport<MaxPayload>, private IByteStream
{
public:
    Esp32UsbSerialJtagTransport() { this->SetReportName("Esp32UsbSerialJtagTransport"); }
    ~Esp32UsbSerialJtagTransport() { Close(); }

    Esp32UsbSerialJtagTransport(const Esp32UsbSerialJtagTransport&) = delete;
    Esp32UsbSerialJtagTransport& operator=(const Esp32UsbSerialJtagTransport&) = delete;

    /// @brief Attach to an already-installed ESP-IDF USB-Serial/JTAG driver.
    /// @param txTimeoutMs Max time (ms) `Write()` waits for TX ring buffer space.
    /// @return 0 on success.
    int Create(uint32_t txTimeoutMs = static_cast<uint32_t>(dmq::UART_TX_TIMEOUT.count()))
    {
        Close();
        m_txTimeoutMs = txTimeoutMs;
        m_open.store(true, std::memory_order_release);
        this->SetStream(this);
        return 0;
    }

    /// @brief Detach from USB-Serial/JTAG (does not uninstall the ESP-IDF driver).
    void Close()
    {
        m_open.store(false, std::memory_order_release);
        this->SetStream(nullptr);
    }

private:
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

    bool Write(const uint8_t* data, size_t len) override
    {
        if (!m_open.load(std::memory_order_acquire)) {
            return false;
        }
        size_t offset = 0u;
        // One deadline for the whole write, not txTimeoutMs per chunk
        const auto deadline = dmq::Clock::now() + std::chrono::milliseconds(m_txTimeoutMs);
        while (offset < len) {
            if (!m_open.load(std::memory_order_acquire)) {
                return false;
            }
            // The first chunk is tried even with no time left (txTimeoutMs 0)
            const auto now = dmq::Clock::now();
            if (offset > 0u && now >= deadline) {
                return false;
            }
            const int64_t remMs = (deadline > now)
                ? std::chrono::ceil<std::chrono::milliseconds>(deadline - now).count() : 0;
            const int wrote = usb_serial_jtag_write_bytes(data + offset, len - offset, MsToTicks(remMs));
            if (wrote <= 0) {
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
        const int n = usb_serial_jtag_read_bytes(buf, static_cast<uint32_t>(len), MsToTicks(ms));
        return (n < 0) ? -1 : n;
    }

    uint32_t          m_txTimeoutMs = static_cast<uint32_t>(dmq::UART_TX_TIMEOUT.count());
    std::atomic<bool> m_open{ false };
};

} // namespace dmq::transport

#endif // DMQ_ESP32_USB_SERIAL_JTAG_TRANSPORT_H
