#ifndef DMQ_STM32_BXCAN_BUS_H
#define DMQ_STM32_BXCAN_BUS_H

/// @file Stm32BxcanBus.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief STM32 HAL bxCAN `ICanBus` adapter for `IsoTpTransport` (Classic CAN
/// 8-byte frames), targeting STM32F4, STM32F1, STM32F7, and STM32L4 families.
///
/// @details
/// The application owns `CAN_HandleTypeDef` clock/pin/filter initialization
/// and calls `HAL_CAN_Start(&hcan)` (normal mode or `CAN_MODE_LOOPBACK` for
/// zero-wiring on-board testing).
///
/// Two RX modes are supported:
/// - **ISR-driven (`isrDriven = true`, default):** Enable `CAN_IT_RX_FIFO0_MSG_PENDING`
///   and call `bus.OnRxFifoCallbackFromIsr(hcan)` from `HAL_CAN_RxFifo0MsgPendingCallback`
///   (from `HAL_CAN_RxFifo1MsgPendingCallback`: `OnRxFifoCallbackFromIsr(hcan, CAN_RX_FIFO1)`),
///   passing the callback's handle. Frames are buffered in a lock-free `SpscRing<CanFrame, RxSlots>`.
/// - **Polled (`isrDriven = false`):** `RecvFrame()` drains the hardware RX FIFO
///   directly without requiring NVIC interrupts.
///
/// Frames lost (software ring full, hardware FIFO overrun) are counted and
/// handed to the caller by `TakeFault()`; `IsoTpTransport` reports them.
///
/// @note Call `Attach()` and `Detach()` while no `RecvFrame()` runs (before
/// `IsoTpTransport::Create()`, after `Close()`): `Attach()` drains the RX ring,
/// which has one consumer. The RX interrupt may run at any time: bxCAN's FIFO
/// pending interrupt stays asserted until the FIFO is read, so while no
/// handle is attached `OnRxFifoCallbackFromIsr(hcan)` reads and discards the
/// frames (called with no handle, it can't, and the interrupt re-enters
/// forever: keep `CAN_IT_RX_FIFOx_MSG_PENDING` off until `Attach()`).
/// @note Requires `HAL_CAN_MODULE_ENABLED` in `stm32*xx_hal_conf.h`.

#if defined(DMQ_STM32_HAL_HEADER)
    #include DMQ_STM32_HAL_HEADER
#elif __has_include("stm32f4xx_hal.h")
    #include "stm32f4xx_hal.h"
#elif __has_include("stm32f7xx_hal.h")
    #include "stm32f7xx_hal.h"
#elif __has_include("stm32l4xx_hal.h")
    #include "stm32l4xx_hal.h"
#elif __has_include("stm32f1xx_hal.h")
    #include "stm32f1xx_hal.h"
#else
    #error "Stm32BxcanBus: no STM32 bxCAN HAL found; define DMQ_STM32_HAL_HEADER"
#endif

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/extras/util/SpscRing.h"
#include "delegate-mq/port/transport/common/ITransport.h"
#include "delegate-mq/port/transport/common/TransportError.h"
#include "CanFrame.h"

#if defined(DMQ_HAS_SEMAPHORE)
#include "delegate-mq/delegate/Semaphore.h"
#include <optional>
#endif

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace dmq::transport {

/// @brief STM32 HAL bxCAN adapter implementing `ICanBus` (Classic CAN, 8 B max).
/// @tparam RxSlots Power-of-2 software RX ring depth (default 32 frames).
template <size_t RxSlots = dmq::CAN_RX_SLOTS>
class Stm32BxcanBus : public ICanBus
{
    static_assert(RxSlots >= 2u && (RxSlots & (RxSlots - 1u)) == 0u,
        "Stm32BxcanBus RxSlots must be a power of 2, at least 2");

public:
    Stm32BxcanBus() = default;
    ~Stm32BxcanBus() override { Detach(); }

    Stm32BxcanBus(const Stm32BxcanBus&) = delete;
    Stm32BxcanBus& operator=(const Stm32BxcanBus&) = delete;

    /// @brief Attach an initialized and started `CAN_HandleTypeDef`.
    /// @param hcan        Initialized STM32 bxCAN handle (caller owns lifetime).
    /// @param rxFifo      `CAN_RX_FIFO0` (default) or `CAN_RX_FIFO1`.
    /// @param isrDriven   true = RX fed via `OnRxFifoCallbackFromIsr(hcan, rxFifo)`; false = polled in `RecvFrame()`.
    /// @param txTimeoutMs Max ms `SendFrame()` waits for a free TX mailbox (bxCAN has 3 mailboxes).
    /// @return 0 on success, -1 if `hcan == nullptr`.
    int Attach(CAN_HandleTypeDef* hcan,
               uint32_t rxFifo = CAN_RX_FIFO0,
               bool isrDriven = true,
               uint32_t txTimeoutMs = dmq::CAN_TX_TIMEOUT_MS)
    {
        if (hcan == nullptr) {
            return -1;
        }

        const dmq::LockGuard<dmq::Mutex> lock(m_txMutex);
        // Unpublish the handle first: the ISR ignores the bus until everything
        // below is set up, then sees it all (release/acquire on m_hcan)
        m_hcan.store(nullptr, std::memory_order_release);
        m_rxFifo = rxFifo;
        m_isrDriven = isrDriven;
        m_txTimeoutMs = txTimeoutMs;

        while (m_rxRing.TryPeekPop() != nullptr) {
            m_rxRing.CommitPop();
        }
        m_rxDropsTaken = m_rxRing.GetDroppedCount();   // only new drops count
#if defined(DMQ_HAS_SEMAPHORE)
        if (!m_rxSem.has_value()) {
            m_rxSem.emplace();
        }
        while (m_rxSem->Wait(std::chrono::milliseconds(0))) {}
#endif
        m_hcan.store(hcan, std::memory_order_release);
        return 0;
    }

    /// @brief Detach from the HAL handle (does not stop or de-init the peripheral).
    void Detach()
    {
        const dmq::LockGuard<dmq::Mutex> lock(m_txMutex);
        m_hcan.store(nullptr, std::memory_order_release);
#if defined(DMQ_HAS_SEMAPHORE)
        if (m_rxSem.has_value()) {
            (void)m_rxSem->Signal();
        }
#endif
    }

    /// @brief Call from `HAL_CAN_RxFifo0MsgPendingCallback` (or FIFO1) ISR to
    /// drain hardware RX FIFO into the lock-free software ring and wake `RecvFrame()`.
    /// @param hcan   The callback's handle. While no handle is attached
    /// (before `Attach()`, during it, after `Detach()`) the FIFO is read from
    /// it and the frames discarded: the interrupt is level-triggered and would
    /// otherwise re-enter at once, forever.
    /// @param rxFifo The FIFO whose callback this is (`CAN_RX_FIFO1` from
    /// `HAL_CAN_RxFifo1MsgPendingCallback`): the one drained while no handle is
    /// attached, before `Attach()` has said which. Once attached, the FIFO
    /// given to `Attach()` is read.
    void OnRxFifoCallbackFromIsr(CAN_HandleTypeDef* hcan = nullptr, uint32_t rxFifo = CAN_RX_FIFO0)
    {
        CAN_HandleTypeDef* h = m_hcan.load(std::memory_order_acquire);
        if (h == nullptr) {
            if (hcan != nullptr) {
                // Not attached: no session to lose them from
                CAN_RxHeaderTypeDef rxHdr{};
                uint8_t discard[CanFrame::CLASSIC_MAX_LEN];
                while (HAL_CAN_GetRxFifoFillLevel(hcan, rxFifo) > 0u &&
                       HAL_CAN_GetRxMessage(hcan, rxFifo, &rxHdr, discard) == HAL_OK) {
                }
            }
            return;
        }

        bool pushedAny = false;
        while (HAL_CAN_GetRxFifoFillLevel(h, m_rxFifo) > 0u) {
            CAN_RxHeaderTypeDef rxHdr{};
            CanFrame f{};
            if (HAL_CAN_GetRxMessage(h, m_rxFifo, &rxHdr, f.data) != HAL_OK) {
                break;
            }
            if (rxHdr.RTR != CAN_RTR_DATA) {
                continue;
            }
            f.isExtended = (rxHdr.IDE == CAN_ID_EXT);
            f.id = f.isExtended ? rxHdr.ExtId : rxHdr.StdId;
            f.isFd = false;
            f.len = (rxHdr.DLC <= CanFrame::CLASSIC_MAX_LEN)
                ? static_cast<uint8_t>(rxHdr.DLC)
                : CanFrame::CLASSIC_MAX_LEN;

            if (m_rxRing.Push(f)) {
                pushedAny = true;
            }
        }

        if (pushedAny) {
#if defined(DMQ_HAS_SEMAPHORE)
            if (m_rxSem.has_value()) {
                (void)m_rxSem->Signal();
            }
#endif
        }
    }

    /// Frames the ISR dropped (software ring full). Each new drop is also handed
    /// out by TakeFault() (`TRANSPORT_ERR_RX_DROPPED`, count = drops since the last one).
    uint32_t GetRxDroppedCount() const { return m_rxRing.GetDroppedCount(); }

    uint8_t MaxFrameLen() const override
    {
        return CanFrame::CLASSIC_MAX_LEN;
    }

    int SendFrame(const CanFrame& frame) override
    {
        const dmq::LockGuard<dmq::Mutex> lock(m_txMutex);
        CAN_HandleTypeDef* h = m_hcan.load(std::memory_order_acquire);
        if (h == nullptr || frame.len > CanFrame::CLASSIC_MAX_LEN) {
            return -1;
        }

        // Wait briefly if all 3 bxCAN TX mailboxes are busy during a multi-frame burst
        if (HAL_CAN_GetTxMailboxesFreeLevel(h) == 0u && m_txTimeoutMs > 0u) {
            const auto deadline = dmq::Clock::now() + std::chrono::milliseconds(m_txTimeoutMs);
            while (HAL_CAN_GetTxMailboxesFreeLevel(h) == 0u) {
                if (dmq::Clock::now() >= deadline) {
                    return -1;
                }
                dmq::ThisThread::sleep_for(std::chrono::milliseconds(1));
            }
        }

        CAN_TxHeaderTypeDef txHdr{};
        txHdr.IDE = frame.isExtended ? CAN_ID_EXT : CAN_ID_STD;
        txHdr.StdId = frame.isExtended ? 0u : (frame.id & 0x7FFu);
        txHdr.ExtId = frame.isExtended ? (frame.id & 0x1FFFFFFFu) : 0u;
        txHdr.RTR = CAN_RTR_DATA;
        txHdr.DLC = frame.len;
        txHdr.TransmitGlobalTime = DISABLE;

        uint8_t txBuf[CanFrame::CLASSIC_MAX_LEN]{};
        if (frame.len > 0u) {
            std::memcpy(txBuf, frame.data, frame.len);
        }

        uint32_t txMailbox = 0u;
        return (HAL_CAN_AddTxMessage(h, &txHdr, txBuf, &txMailbox) == HAL_OK) ? 0 : -1;
    }

    int RecvFrame(CanFrame& frame, uint32_t timeoutMs) override
    {
        if (m_hcan.load(std::memory_order_acquire) == nullptr) {
            return -1;
        }

        if (!m_isrDriven) {
            return RecvPolled(frame, timeoutMs);
        }

        if (PopRing(frame)) {
            return 0;
        }
        if (timeoutMs == 0u) {
            return ITransport::RECEIVE_NO_DATA;
        }

        const auto deadline = dmq::Clock::now() + std::chrono::milliseconds(timeoutMs);
        for (;;) {
            if (m_hcan.load(std::memory_order_acquire) == nullptr) {
                return -1;
            }
            if (PopRing(frame)) {
                return 0;
            }
            const auto now = dmq::Clock::now();
            if (now >= deadline) {
                return ITransport::RECEIVE_NO_DATA;
            }
#if defined(DMQ_HAS_SEMAPHORE)
            if (m_rxSem.has_value()) {
                auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
                if (rem.count() <= 0) {
                    rem = std::chrono::milliseconds(1);
                }
                (void)m_rxSem->Wait(rem);
            } else {
                dmq::ThisThread::sleep_for(std::chrono::milliseconds(1));
            }
#else
            dmq::ThisThread::sleep_for(std::chrono::milliseconds(1));
#endif
        }
    }

    /// Frames the ISR dropped (software ring full), then frames the controller
    /// lost (hardware FIFO overrun), since the last call. RecvFrame()'s task.
    bool TakeFault(CanBusFault& fault) override
    {
        const uint32_t drops = m_rxRing.GetDroppedCount();
        if (drops != m_rxDropsTaken) {   // wrap-safe
            fault.code = TRANSPORT_ERR_RX_DROPPED;
            fault.count = drops - m_rxDropsTaken;
            fault.name = "Stm32BxcanBus";
            m_rxDropsTaken = drops;
            return true;
        }
        CAN_HandleTypeDef* h = m_hcan.load(std::memory_order_acquire);
        if (h != nullptr) {
            const uint32_t overrun = (m_rxFifo == CAN_RX_FIFO0) ? CAN_FLAG_FOV0 : CAN_FLAG_FOV1;
            if (__HAL_CAN_GET_FLAG(h, overrun) != 0u) {
                __HAL_CAN_CLEAR_FLAG(h, overrun);
                // At least one frame lost; the controller doesn't count them
                fault.code = TRANSPORT_ERR_RX_HW_ERROR;
                fault.count = 1u;
                fault.name = "Stm32BxcanBus";
                return true;
            }
        }
        return false;
    }

private:

    bool PopRing(CanFrame& out)
    {
        const CanFrame* slot = m_rxRing.TryPeekPop();
        if (slot == nullptr) {
            return false;
        }
        out = *slot;
        m_rxRing.CommitPop();
        return true;
    }

    int RecvPolled(CanFrame& frame, uint32_t timeoutMs)
    {
        const auto deadline = (timeoutMs > 0u)
            ? (dmq::Clock::now() + std::chrono::milliseconds(timeoutMs))
            : dmq::TimePoint{};

        for (;;) {
            CAN_HandleTypeDef* h = m_hcan.load(std::memory_order_acquire);
            if (h == nullptr) {
                return -1;
            }
            while (HAL_CAN_GetRxFifoFillLevel(h, m_rxFifo) > 0u) {
                CAN_RxHeaderTypeDef rxHdr{};
                frame = CanFrame{};
                if (HAL_CAN_GetRxMessage(h, m_rxFifo, &rxHdr, frame.data) != HAL_OK) {
                    return -1;
                }
                if (rxHdr.RTR != CAN_RTR_DATA) {
                    continue;
                }
                frame.isExtended = (rxHdr.IDE == CAN_ID_EXT);
                frame.id = f_id(rxHdr);
                frame.isFd = false;
                frame.len = (rxHdr.DLC <= CanFrame::CLASSIC_MAX_LEN)
                    ? static_cast<uint8_t>(rxHdr.DLC)
                    : CanFrame::CLASSIC_MAX_LEN;
                return 0;
            }
            if (timeoutMs == 0u || dmq::Clock::now() >= deadline) {
                return ITransport::RECEIVE_NO_DATA;
            }
            dmq::ThisThread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    static uint32_t f_id(const CAN_RxHeaderTypeDef& rxHdr) noexcept
    {
        return (rxHdr.IDE == CAN_ID_EXT) ? rxHdr.ExtId : rxHdr.StdId;
    }

    std::atomic<CAN_HandleTypeDef*> m_hcan{ nullptr };   ///< Read by the ISR: published last by Attach()
    uint32_t m_rxFifo = CAN_RX_FIFO0;
    bool     m_isrDriven = true;
    uint32_t m_txTimeoutMs = dmq::CAN_TX_TIMEOUT_MS;

    dmq::Mutex m_txMutex;
    dmq::util::SpscRing<CanFrame, RxSlots> m_rxRing;
    uint32_t m_rxDropsTaken = 0;        // TakeFault() (RecvFrame()'s task) and Attach()
#if defined(DMQ_HAS_SEMAPHORE)
    std::optional<dmq::Semaphore> m_rxSem;
#endif
};

} // namespace dmq::transport

#endif // DMQ_STM32_BXCAN_BUS_H
