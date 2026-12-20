#ifndef DMQ_ESP32_TWAI_BUS_H
#define DMQ_ESP32_TWAI_BUS_H

/// @file Esp32TwaiBus.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief ESP-IDF TWAI (Classic CAN 2.0B, 8-byte frames) `ICanBus` adapter for
/// `IsoTpTransport` on ESP32 / ESP32-S3 / ESP32-C3 / ESP32-C6.
///
/// @details
/// The application installs and starts the ESP-IDF TWAI driver
/// (`twai_driver_install` + `twai_start`, or the v2 multi-controller
/// `twai_driver_install_v2` + `twai_start_v2`), then attaches `Esp32TwaiBus`.
///
/// - **External CAN bus:** Configure `TWAI_MODE_NORMAL` with a 3.3 V CAN
///   transceiver (e.g. SN65HVD230 / TJA1051T/3) and leave `selfReception = false`.
/// - **Zero-wiring self-test loopback:** Configure `TWAI_MODE_NO_ACK` and call
///   `Attach(/*selfReception=*/true)`. Every transmitted frame sets `msg.self = 1`,
///   causing the TWAI controller to echo it straight back into its own RX queue.
///
/// ESP-IDF's TWAI driver already maintains ISR-driven FreeRTOS TX/RX queues,
/// so no extra software ring buffer is required here. Frames the driver lost
/// (RX queue full, controller overrun) are handed to the caller by
/// `TakeFault()`; `IsoTpTransport` reports them.
///
/// @note Call `Attach()`/`AttachV2()` while no `SendFrame()` or `RecvFrame()`
/// runs (before `IsoTpTransport::Create()`). `Detach()` only marks the bus
/// detached, so calls already running finish with the handle they started with.

#include "driver/twai.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/port/transport/common/ITransport.h"
#include "delegate-mq/port/transport/common/TransportError.h"
#include "CanFrame.h"

#include <atomic>
#include <cstdint>
#include <cstring>

namespace dmq::transport {

class Esp32TwaiBus : public ICanBus
{
public:
    Esp32TwaiBus() = default;
    ~Esp32TwaiBus() override { Detach(); }

    Esp32TwaiBus(const Esp32TwaiBus&) = delete;
    Esp32TwaiBus& operator=(const Esp32TwaiBus&) = delete;

    /// @brief Attach to the default ESP-IDF TWAI controller (installed via `twai_driver_install`).
    /// @param selfReception true = set `msg.self = 1` on TX (for `TWAI_MODE_NO_ACK` loopback self-test).
    /// @param txTimeoutMs   Max ms `twai_transmit()` waits when TX queue is full.
    int Attach(bool selfReception = false, uint32_t txTimeoutMs = dmq::CAN_TX_TIMEOUT_MS)
    {
        m_handle = nullptr;
        m_useV2 = false;
        m_selfReception = selfReception;
        m_txTimeoutMs = txTimeoutMs;
        m_rxLossReported = ReadRxLoss();
        m_attached.store(true, std::memory_order_release);
        return 0;
    }

    /// @brief Attach to a specific ESP-IDF v2 TWAI controller handle (`twai_driver_install_v2`).
    int AttachV2(twai_handle_t handle, bool selfReception = false, uint32_t txTimeoutMs = dmq::CAN_TX_TIMEOUT_MS)
    {
        if (handle == nullptr) {
            return -1;
        }
        m_handle = handle;
        m_useV2 = true;
        m_selfReception = selfReception;
        m_txTimeoutMs = txTimeoutMs;
        m_rxLossReported = ReadRxLoss();
        m_attached.store(true, std::memory_order_release);
        return 0;
    }

    /// @brief Detach from the TWAI driver (does not stop or uninstall the driver).
    /// @details Leaves the handle in place: a SendFrame() or RecvFrame() that
    /// already passed its attached check still uses a valid one.
    void Detach()
    {
        m_attached.store(false, std::memory_order_release);
    }

    bool IsAttached() const
    {
        return m_attached.load(std::memory_order_acquire);
    }

    uint8_t MaxFrameLen() const override
    {
        return CanFrame::CLASSIC_MAX_LEN;
    }

    int SendFrame(const CanFrame& frame) override
    {
        if (!m_attached.load(std::memory_order_acquire) || frame.len > CanFrame::CLASSIC_MAX_LEN) {
            return -1;
        }

        twai_message_t msg{};
        msg.extd = frame.isExtended ? 1u : 0u;
        msg.rtr = 0u;
        msg.ss = 0u;
        msg.self = m_selfReception ? 1u : 0u;
        msg.identifier = frame.isExtended ? (frame.id & TWAI_EXTD_ID_MASK) : (frame.id & TWAI_STD_ID_MASK);
        msg.data_length_code = frame.len;
        if (frame.len > 0u) {
            std::memcpy(msg.data, frame.data, frame.len);
        }

        const TickType_t ticks = MsToTicks(m_txTimeoutMs);
        const esp_err_t err = m_useV2
            ? twai_transmit_v2(m_handle, &msg, ticks)
            : twai_transmit(&msg, ticks);
        return (err == ESP_OK) ? 0 : -1;
    }

    int RecvFrame(CanFrame& frame, uint32_t timeoutMs) override
    {
        if (!m_attached.load(std::memory_order_acquire)) {
            return -1;
        }

        // One deadline for the call: skipped RTR frames must not restart the
        // wait, or a steady stream of them keeps RecvFrame() from returning
        const TickType_t total = MsToTicks(timeoutMs);
        const TickType_t start = xTaskGetTickCount();
        for (;;) {
            if (!m_attached.load(std::memory_order_acquire)) {
                return -1;
            }

            const TickType_t elapsed = xTaskGetTickCount() - start;   // wrap-safe
            const TickType_t ticks = (elapsed >= total) ? 0 : (total - elapsed);

            twai_message_t msg{};
            const esp_err_t err = m_useV2
                ? twai_receive_v2(m_handle, &msg, ticks)
                : twai_receive(&msg, ticks);

            if (err == ESP_ERR_TIMEOUT) {
                return ITransport::RECEIVE_NO_DATA;
            }
            if (err != ESP_OK) {
                return -1;
            }

            // Ignore remote transmission request frames
            if (msg.rtr != 0u) {
                if (timeoutMs == 0u) {
                    return ITransport::RECEIVE_NO_DATA;
                }
                continue;
            }

            frame = CanFrame{};
            frame.isExtended = (msg.extd != 0u);
            frame.id = msg.identifier;
            frame.isFd = false;
            frame.len = (msg.data_length_code <= CanFrame::CLASSIC_MAX_LEN)
                ? msg.data_length_code
                : CanFrame::CLASSIC_MAX_LEN;
            if (frame.len > 0u) {
                std::memcpy(frame.data, msg.data, frame.len);
            }
            return 0;
        }
    }

    /// Frames the driver lost since the last call: RX queue full or controller
    /// FIFO overrun. Checked at most every RX_LOSS_CHECK_MS so a busy bus doesn't
    /// query per frame. RecvFrame()'s task.
    bool TakeFault(CanBusFault& fault) override
    {
        static constexpr uint32_t RX_LOSS_CHECK_MS = 100;
        if (!m_attached.load(std::memory_order_acquire)) {
            return false;
        }
        const TickType_t now = xTaskGetTickCount();
        if (static_cast<TickType_t>(now - m_rxLossCheckTick) < pdMS_TO_TICKS(RX_LOSS_CHECK_MS))
            return false;
        m_rxLossCheckTick = now;
        const uint32_t lost = ReadRxLoss();
        if (lost == m_rxLossReported) {
            return false;
        }
        fault.code = TRANSPORT_ERR_RX_HW_ERROR;
        fault.count = lost - m_rxLossReported;   // wrap-safe
        fault.name = "Esp32TwaiBus";
        m_rxLossReported = lost;
        return true;
    }

private:
    // Frames the driver lost: RX queue full (rx_missed_count) or the
    // controller's FIFO overran (rx_overrun_count). Cumulative since install.
    uint32_t ReadRxLoss() const
    {
        twai_status_info_t status{};
        const esp_err_t err = m_useV2
            ? twai_get_status_info_v2(m_handle, &status)
            : twai_get_status_info(&status);
        return (err == ESP_OK) ? (status.rx_missed_count + status.rx_overrun_count) : m_rxLossReported;
    }

    static TickType_t MsToTicks(uint32_t ms) noexcept
    {
        if (ms == 0u) {
            return 0;
        }
        TickType_t ticks = pdMS_TO_TICKS(ms);
        return (ticks == 0) ? 1 : ticks;
    }

    twai_handle_t     m_handle = nullptr;
    bool              m_useV2 = false;
    bool              m_selfReception = false;
    uint32_t          m_txTimeoutMs = dmq::CAN_TX_TIMEOUT_MS;
    std::atomic<bool> m_attached{ false };
    uint32_t          m_rxLossReported = 0;    // TakeFault() (RecvFrame()'s task) and Attach()
    TickType_t        m_rxLossCheckTick = 0;
};

} // namespace dmq::transport

#endif // DMQ_ESP32_TWAI_BUS_H
