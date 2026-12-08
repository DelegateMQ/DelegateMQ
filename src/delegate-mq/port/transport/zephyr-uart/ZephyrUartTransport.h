#ifndef DMQ_ZEPHYR_UART_TRANSPORT_H
#define DMQ_ZEPHYR_UART_TRANSPORT_H

/// @file ZephyrUartTransport.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Zephyr RTOS UART (`<zephyr/drivers/uart.h>`) `IByteStream` and
/// `FramedStreamTransport` adapter.
///
/// @details
/// Supports both interrupt-driven RX (`CONFIG_UART_INTERRUPT_DRIVEN=y`,
/// feeding `IsrByteStream<>` from `uart_irq_callback_user_data_set`) and
/// polled RX fallback (`uart_poll_in` when `CONFIG_UART_INTERRUPT_DRIVEN` is
/// disabled). Outbound bytes are sent with `uart_poll_out()`.
///
/// Works on any Zephyr board (STM32, nRF52/53/54, ESP32, NXP, QEMU, `native_sim`)
/// and interoperates directly with PC `SerialTransport` or `Stm32UartTransport` /
/// `Esp32UartTransport`. Also exposes `ZephyrUartByteStream` for wrapping with
/// `Rs485Transport`.

#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/port/transport/framed-stream/FramedStreamTransport.h"
#include "delegate-mq/port/transport/framed-stream/IsrByteStream.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>

namespace dmq::transport {

/// @brief Zephyr UART `IByteStream` (usable directly or wrapped in `Rs485Transport`).
template <uint32_t RxRingSize = static_cast<uint32_t>(dmq::UART_RX_RING_SIZE)>
class ZephyrUartByteStream : public IByteStream
{
public:
    ZephyrUartByteStream() = default;
    ~ZephyrUartByteStream() { Detach(); }

    ZephyrUartByteStream(const ZephyrUartByteStream&) = delete;
    ZephyrUartByteStream& operator=(const ZephyrUartByteStream&) = delete;

    /// @brief Attach a ready Zephyr UART device (`device_is_ready(dev)`).
    /// @return 0 on success, -1 if `dev` is null or not ready (or IRQ setup failed).
    int Attach(const struct device* dev)
    {
        Detach();
        if (dev == nullptr || !device_is_ready(dev)) {
            return -1;
        }
        m_dev = dev;
        m_rx.Clear();

#if defined(CONFIG_UART_INTERRUPT_DRIVEN)
        uart_irq_rx_disable(m_dev);
        uart_irq_tx_disable(m_dev);
        const int rc = uart_irq_callback_user_data_set(m_dev, &ZephyrUartByteStream::UartIsrCallback, this);
        if (rc != 0) {
            m_dev = nullptr;
            return -1;
        }
        m_irqEnabled = true;
        m_open.store(true, std::memory_order_release);
        uart_irq_rx_enable(m_dev);
#else
        m_open.store(true, std::memory_order_release);
#endif
        return 0;
    }

    /// @brief Disable RX IRQ and detach from the Zephyr UART device.
    void Detach()
    {
        m_open.store(false, std::memory_order_release);
#if defined(CONFIG_UART_INTERRUPT_DRIVEN)
        if (m_irqEnabled && m_dev != nullptr) {
            uart_irq_rx_disable(m_dev);
            (void)uart_irq_callback_user_data_set(m_dev, nullptr, nullptr);
        }
        m_irqEnabled = false;
#endif
        m_dev = nullptr;
    }

    uint32_t GetRxOverflowCount() const { return m_rx.GetOverflowCount(); }

    bool Write(const uint8_t* data, size_t len) override
    {
        if (!m_open.load(std::memory_order_acquire) || m_dev == nullptr) {
            return false;
        }
        for (size_t i = 0u; i < len; ++i) {
            uart_poll_out(m_dev, static_cast<unsigned char>(data[i]));
        }
        return true;
    }

    int Read(uint8_t* buf, size_t len, dmq::Duration timeout) override
    {
        if (!m_open.load(std::memory_order_acquire) || m_dev == nullptr) {
            return -1;
        }
        if (len == 0u) {
            return 0;
        }

#if defined(CONFIG_UART_INTERRUPT_DRIVEN)
        return m_rx.Read(buf, len, timeout);
#else
        // Polled fallback when CONFIG_UART_INTERRUPT_DRIVEN is not enabled
        const auto deadline = dmq::Clock::now() + timeout;
        size_t got = 0u;
        for (;;) {
            if (!m_open.load(std::memory_order_acquire) || m_dev == nullptr) {
                return -1;
            }
            unsigned char ch = 0u;
            while (got < len && uart_poll_in(m_dev, &ch) == 0) {
                buf[got++] = static_cast<uint8_t>(ch);
            }
            if (got > 0u) {
                return static_cast<int>(got);
            }
            if (dmq::Clock::now() >= deadline) {
                return 0;
            }
            dmq::ThisThread::sleep_for(std::chrono::milliseconds(1));
        }
#endif
    }

private:
#if defined(CONFIG_UART_INTERRUPT_DRIVEN)
    static void UartIsrCallback(const struct device* dev, void* userData)
    {
        auto* self = static_cast<ZephyrUartByteStream*>(userData);
        if (self == nullptr || dev == nullptr) {
            return;
        }
        while (uart_irq_update(dev) && uart_irq_rx_ready(dev)) {
            uint8_t chunk[32];
            const int n = uart_fifo_read(dev, chunk, sizeof(chunk));
            if (n > 0) {
                self->m_rx.PutFromIsr(chunk, static_cast<size_t>(n));
            } else {
                break;
            }
        }
    }

    bool m_irqEnabled = false;
#endif

    const struct device*      m_dev = nullptr;
    std::atomic<bool>         m_open{ false };
    IsrByteStream<RxRingSize> m_rx{ "ZephyrUartTransport" };
};

/// @brief Zephyr RTOS UART transport built on `FramedStreamTransport`.
/// @tparam MaxPayload Maximum DelegateMQ payload bytes per frame.
/// @tparam RxRingSize Power-of-2 software RX ring size in bytes.
template <size_t MaxPayload = dmq::UART_MAX_PAYLOAD,
          uint32_t RxRingSize = static_cast<uint32_t>(dmq::UART_RX_RING_SIZE)>
class ZephyrUartTransport : public FramedStreamTransport<MaxPayload>
{
public:
    ZephyrUartTransport() = default;
    ~ZephyrUartTransport() { Close(); }

    ZephyrUartTransport(const ZephyrUartTransport&) = delete;
    ZephyrUartTransport& operator=(const ZephyrUartTransport&) = delete;

    /// @brief Attach a ready Zephyr UART device (e.g. `DEVICE_DT_GET(DT_NODELABEL(usart2))`).
    /// @return 0 on success, -1 on failure.
    int Create(const struct device* dev)
    {
        Close();
        if (m_stream.Attach(dev) != 0) {
            return -1;
        }
        this->SetStream(&m_stream);
        return 0;
    }

    /// @brief Detach from the UART and disable RX interrupts.
    void Close()
    {
        this->SetStream(nullptr);
        m_stream.Detach();
    }

    uint32_t GetRxOverflowCount() const { return m_stream.GetRxOverflowCount(); }

    ZephyrUartByteStream<RxRingSize>& GetByteStream() { return m_stream; }

private:
    ZephyrUartByteStream<RxRingSize> m_stream;
};

} // namespace dmq::transport

#endif // DMQ_ZEPHYR_UART_TRANSPORT_H
