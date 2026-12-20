#ifndef DMQ_STM32_FDCAN_BUS_H
#define DMQ_STM32_FDCAN_BUS_H

/// @file Stm32FdcanBus.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief STM32 HAL FDCAN `ICanBus` adapter for `IsoTpTransport` (Classic CAN
/// 8 B and CAN-FD up to 64 B), targeting STM32H7 (e.g. NUCLEO-H755ZI-Q),
/// STM32G4, STM32H5, and other FDCAN families.
///
/// @details
/// The application owns `FDCAN_HandleTypeDef` clock/pin/filter initialization
/// and calls `HAL_FDCAN_Start(&hfdcan)` (normal mode or
/// `FDCAN_MODE_INTERNAL_LOOPBACK` for zero-wiring on-board testing).
///
/// Two RX modes are supported:
/// - **ISR-driven (`isrDriven = true`, default):** Wire `HAL_FDCAN_RxFifo0Callback`
///   (or Fifo1) to `bus.OnRxFifoCallbackFromIsr()`. Frames are buffered in a
///   lock-free `SpscRing<CanFrame, RxSlots>` and `RecvFrame()` sleeps on a
///   `dmq::Semaphore` (RTOS) or polls the ring (bare metal).
/// - **Polled (`isrDriven = false`):** `RecvFrame()` drains the hardware RX FIFO
///   directly without requiring NVIC interrupts (handy for simple bring-up tests).
///
/// Frames lost (software ring full, hardware FIFO overrun) are counted and
/// handed to the caller by `TakeFault()`; `IsoTpTransport` reports them.
///
/// @note Call `Attach()` and `Detach()` while no `RecvFrame()` runs (before
/// `IsoTpTransport::Create()`, after `Close()`): `Attach()` drains the RX ring,
/// which has one consumer. The RX interrupt may run at any time.
/// @note Requires `HAL_FDCAN_MODULE_ENABLED` in `stm32*xx_hal_conf.h`.

#if defined(DMQ_STM32_HAL_HEADER)
    #include DMQ_STM32_HAL_HEADER
#elif __has_include("stm32h7xx_hal.h")
    #include "stm32h7xx_hal.h"
#elif __has_include("stm32g4xx_hal.h")
    #include "stm32g4xx_hal.h"
#elif __has_include("stm32h5xx_hal.h")
    #include "stm32h5xx_hal.h"
#elif __has_include("stm32u5xx_hal.h")
    #include "stm32u5xx_hal.h"
#else
    #error "Stm32FdcanBus: no STM32 FDCAN HAL found; define DMQ_STM32_HAL_HEADER"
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

/// @brief STM32 HAL FDCAN adapter implementing `ICanBus`.
/// @tparam RxSlots Power-of-2 software RX ring depth (default 32 frames).
template <size_t RxSlots = dmq::CAN_RX_SLOTS>
class Stm32FdcanBus : public ICanBus
{
    static_assert(RxSlots >= 2u && (RxSlots & (RxSlots - 1u)) == 0u,
        "Stm32FdcanBus RxSlots must be a power of 2, at least 2");

public:
    Stm32FdcanBus() = default;
    ~Stm32FdcanBus() override { Detach(); }

    Stm32FdcanBus(const Stm32FdcanBus&) = delete;
    Stm32FdcanBus& operator=(const Stm32FdcanBus&) = delete;

    /// @brief Attach an initialized and started `FDCAN_HandleTypeDef`.
    /// @param hfdcan      Initialized STM32 FDCAN handle (caller owns lifetime).
    /// @param rxFifo      `FDCAN_RX_FIFO0` (default) or `FDCAN_RX_FIFO1`.
    /// @param enableFd    true = advertise 64 B CAN-FD; false = 8 B Classic CAN.
    /// @param enableBrs   true = set `FDCAN_BRS_ON` on CAN-FD TX frames.
    /// @param isrDriven   true = RX fed via `OnRxFifoCallbackFromIsr()`; false = polled in `RecvFrame()`.
    /// @param txTimeoutMs Max ms `SendFrame()` waits for a free hardware TX FIFO slot.
    /// @return 0 on success, -1 if `hfdcan == nullptr`.
    int Attach(FDCAN_HandleTypeDef* hfdcan,
               uint32_t rxFifo = FDCAN_RX_FIFO0,
               bool enableFd = true,
               bool enableBrs = false,
               bool isrDriven = true,
               uint32_t txTimeoutMs = dmq::CAN_TX_TIMEOUT_MS)
    {
        if (hfdcan == nullptr) {
            return -1;
        }

        const dmq::LockGuard<dmq::Mutex> lock(m_txMutex);
        // Unpublish the handle first: the ISR ignores the bus until everything
        // below is set up, then sees it all (release/acquire on m_hfdcan)
        m_hfdcan.store(nullptr, std::memory_order_release);
        m_rxFifo = rxFifo;
        m_enableFd = enableFd;
        m_enableBrs = enableBrs;
        m_isrDriven = isrDriven;
        m_txTimeoutMs = txTimeoutMs;

        // Drain any stale software RX frames from a previous session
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
        m_hfdcan.store(hfdcan, std::memory_order_release);
        return 0;
    }

    /// @brief Detach from the HAL handle (does not stop or de-init the peripheral).
    void Detach()
    {
        const dmq::LockGuard<dmq::Mutex> lock(m_txMutex);
        m_hfdcan.store(nullptr, std::memory_order_release);
#if defined(DMQ_HAS_SEMAPHORE)
        if (m_rxSem.has_value()) {
            (void)m_rxSem->Signal();
        }
#endif
    }

    /// @brief Call from `HAL_FDCAN_RxFifo0Callback` (or Fifo1) ISR to drain
    /// hardware RX FIFO into the lock-free software ring and wake `RecvFrame()`.
    void OnRxFifoCallbackFromIsr()
    {
        FDCAN_HandleTypeDef* h = m_hfdcan.load(std::memory_order_acquire);
        if (h == nullptr) {
            return;
        }

        bool pushedAny = false;
        while (HAL_FDCAN_GetRxFifoFillLevel(h, m_rxFifo) > 0u) {
            FDCAN_RxHeaderTypeDef rxHdr{};
            CanFrame f{};
            if (HAL_FDCAN_GetRxMessage(h, m_rxFifo, &rxHdr, f.data) != HAL_OK) {
                break;
            }
            if (rxHdr.RxFrameType != FDCAN_DATA_FRAME) {
                continue;
            }
            FillFrame(f, rxHdr);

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
        return m_enableFd ? CanFrame::FD_MAX_LEN : CanFrame::CLASSIC_MAX_LEN;
    }

    int SendFrame(const CanFrame& frame) override
    {
        const dmq::LockGuard<dmq::Mutex> lock(m_txMutex);
        FDCAN_HandleTypeDef* h = m_hfdcan.load(std::memory_order_acquire);
        if (h == nullptr) {
            return -1;
        }

        const bool sendFd = frame.isFd && m_enableFd;
        const uint8_t maxLen = sendFd ? CanFrame::FD_MAX_LEN : CanFrame::CLASSIC_MAX_LEN;
        if (frame.len > maxLen) {
            return -1;
        }

        // Wait briefly if all hardware TX FIFO slots are occupied during a multi-frame burst
        if (HAL_FDCAN_GetTxFifoFreeLevel(h) == 0u && m_txTimeoutMs > 0u) {
            const auto deadline = dmq::Clock::now() + std::chrono::milliseconds(m_txTimeoutMs);
            while (HAL_FDCAN_GetTxFifoFreeLevel(h) == 0u) {
                if (dmq::Clock::now() >= deadline) {
                    return -1;
                }
                dmq::ThisThread::sleep_for(std::chrono::milliseconds(1));
            }
        }

        FDCAN_TxHeaderTypeDef txHdr{};
        // Masked like the other adapters: a wider ID would spill into the
        // XTD/RTR/ESI bits of the message RAM header
        txHdr.Identifier = frame.isExtended ? (frame.id & 0x1FFFFFFFu) : (frame.id & 0x7FFu);
        txHdr.IdType = frame.isExtended ? FDCAN_EXTENDED_ID : FDCAN_STANDARD_ID;
        txHdr.TxFrameType = FDCAN_DATA_FRAME;
        txHdr.DataLength = LenToHalDlc(frame.len);
        txHdr.ErrorStateIndicator = FDCAN_ESI_ACTIVE;
        txHdr.BitRateSwitch = (sendFd && m_enableBrs) ? FDCAN_BRS_ON : FDCAN_BRS_OFF;
        txHdr.FDFormat = sendFd ? FDCAN_FD_CAN : FDCAN_CLASSIC_CAN;
        txHdr.TxEventFifoControl = FDCAN_NO_TX_EVENTS;
        txHdr.MessageMarker = 0u;

        // Local copy satisfies both const and non-const STM32 HAL signatures
        uint8_t txBuf[CanFrame::FD_MAX_LEN]{};
        if (frame.len > 0u) {
            std::memcpy(txBuf, frame.data, frame.len);
        }

        return (HAL_FDCAN_AddMessageToTxFifoQ(h, &txHdr, txBuf) == HAL_OK) ? 0 : -1;
    }

    int RecvFrame(CanFrame& frame, uint32_t timeoutMs) override
    {
        if (m_hfdcan.load(std::memory_order_acquire) == nullptr) {
            return -1;
        }

        if (!m_isrDriven) {
            return RecvPolled(frame, timeoutMs);
        }

        // Fast path: frame already waiting in software ring
        if (PopRing(frame)) {
            return 0;
        }
        if (timeoutMs == 0u) {
            return ITransport::RECEIVE_NO_DATA;
        }

        const auto deadline = dmq::Clock::now() + std::chrono::milliseconds(timeoutMs);
        for (;;) {
            if (m_hfdcan.load(std::memory_order_acquire) == nullptr) {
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
            fault.name = "Stm32FdcanBus";
            m_rxDropsTaken = drops;
            return true;
        }
        FDCAN_HandleTypeDef* h = m_hfdcan.load(std::memory_order_acquire);
        if (h != nullptr) {
            const uint32_t overrun = (m_rxFifo == FDCAN_RX_FIFO0) ? FDCAN_FLAG_RX_FIFO0_MESSAGE_LOST : FDCAN_FLAG_RX_FIFO1_MESSAGE_LOST;
            if (__HAL_FDCAN_GET_FLAG(h, overrun) != 0u) {
                __HAL_FDCAN_CLEAR_FLAG(h, overrun);
                // At least one frame lost; the controller doesn't count them
                fault.code = TRANSPORT_ERR_RX_HW_ERROR;
                fault.count = 1u;
                fault.name = "Stm32FdcanBus";
                return true;
            }
        }
        return false;
    }

private:
    /// A Classic frame carries at most 8 bytes: DLC 9..15 means 8 there
    /// (ISO 11898-1), and only CAN-FD maps them to 12..64
    static void FillFrame(CanFrame& f, const FDCAN_RxHeaderTypeDef& rxHdr) noexcept
    {
        f.isExtended = (rxHdr.IdType == FDCAN_EXTENDED_ID);
        f.id = rxHdr.Identifier;
        f.isFd = (rxHdr.FDFormat == FDCAN_FD_CAN);
        const uint8_t len = HalDlcToLen(rxHdr.DataLength);
        f.len = (!f.isFd && len > CanFrame::CLASSIC_MAX_LEN) ? CanFrame::CLASSIC_MAX_LEN : len;
    }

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
            FDCAN_HandleTypeDef* h = m_hfdcan.load(std::memory_order_acquire);
            if (h == nullptr) {
                return -1;
            }
            while (HAL_FDCAN_GetRxFifoFillLevel(h, m_rxFifo) > 0u) {
                FDCAN_RxHeaderTypeDef rxHdr{};
                frame = CanFrame{};
                if (HAL_FDCAN_GetRxMessage(h, m_rxFifo, &rxHdr, frame.data) != HAL_OK) {
                    return -1;
                }
                if (rxHdr.RxFrameType != FDCAN_DATA_FRAME) {
                    continue;
                }
                FillFrame(frame, rxHdr);
                return 0;
            }
            if (timeoutMs == 0u || dmq::Clock::now() >= deadline) {
                return ITransport::RECEIVE_NO_DATA;
            }
            dmq::ThisThread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    /// Portable mapping using HAL macros (handles H7 unshifted DLC and G4/H5 shifted DLC)
    static uint32_t LenToHalDlc(uint8_t len) noexcept
    {
        static constexpr uint32_t kTable[16] = {
            FDCAN_DLC_BYTES_0,  FDCAN_DLC_BYTES_1,  FDCAN_DLC_BYTES_2,  FDCAN_DLC_BYTES_3,
            FDCAN_DLC_BYTES_4,  FDCAN_DLC_BYTES_5,  FDCAN_DLC_BYTES_6,  FDCAN_DLC_BYTES_7,
            FDCAN_DLC_BYTES_8,  FDCAN_DLC_BYTES_12, FDCAN_DLC_BYTES_16, FDCAN_DLC_BYTES_20,
            FDCAN_DLC_BYTES_24, FDCAN_DLC_BYTES_32, FDCAN_DLC_BYTES_48, FDCAN_DLC_BYTES_64
        };
        return kTable[CanLenToDlc(len)];
    }

    static uint8_t HalDlcToLen(uint32_t halDlc) noexcept
    {
        switch (halDlc) {
        case FDCAN_DLC_BYTES_0:  return 0u;
        case FDCAN_DLC_BYTES_1:  return 1u;
        case FDCAN_DLC_BYTES_2:  return 2u;
        case FDCAN_DLC_BYTES_3:  return 3u;
        case FDCAN_DLC_BYTES_4:  return 4u;
        case FDCAN_DLC_BYTES_5:  return 5u;
        case FDCAN_DLC_BYTES_6:  return 6u;
        case FDCAN_DLC_BYTES_7:  return 7u;
        case FDCAN_DLC_BYTES_8:  return 8u;
        case FDCAN_DLC_BYTES_12: return 12u;
        case FDCAN_DLC_BYTES_16: return 16u;
        case FDCAN_DLC_BYTES_20: return 20u;
        case FDCAN_DLC_BYTES_24: return 24u;
        case FDCAN_DLC_BYTES_32: return 32u;
        case FDCAN_DLC_BYTES_48: return 48u;
        case FDCAN_DLC_BYTES_64: return 64u;
        default:                 return 0u;
        }
    }

    std::atomic<FDCAN_HandleTypeDef*> m_hfdcan{ nullptr };   ///< Read by the ISR: published last by Attach()
    uint32_t m_rxFifo = FDCAN_RX_FIFO0;
    bool     m_enableFd = true;
    bool     m_enableBrs = false;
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

#endif // DMQ_STM32_FDCAN_BUS_H
