#ifndef DMQ_STM32_HSEM_SIGNAL_H
#define DMQ_STM32_HSEM_SIGNAL_H

/// @file Stm32HsemSignal.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief STM32H7 dual-core hardware-semaphore (HSEM) doorbell for
/// ShmRingTransport (IShmSignal), OS-agnostic (RTOS ports via dmq::Semaphore,
/// or bare metal via a monotonic wake counter).
///
/// @details
/// Designed for dual-core STM32H7 MCUs (e.g. STM32H745 / STM32H755 Cortex-M7 +
/// Cortex-M4), hardware-verified on NUCLEO-H755ZI-Q.
///
/// - **NotifyPeer():** fast-takes and releases `peerId`. Releasing a taken HSEM
///   triggers the peer's HSEM interrupt (`HSEM1_IRQn` on CM7, `HSEM2_IRQn` on
///   CM4). Only this core takes `peerId`, and `ShmRingTransport::Send()` holds
///   its send lock across `NotifyPeer()`, so the take never contends.
/// - **WaitForData(timeout):** on thread/RTOS ports (`DMQ_HAS_SEMAPHORE`),
///   waits on a `dmq::Semaphore` signaled from `OnFreeFromIsr()` (ISR-safe on
///   FreeRTOS, ThreadX, Zephyr, CMSIS-RTOS2, and NuttX). On bare metal
///   (`DMQ_THREAD_NONE`), compares a monotonic ISR-written wake counter against
///   the waiter's last-seen count (plain `load()`/`store()` only — no RMW
///   atomics, no lost wakes) while polling against `dmq::Clock`.
/// - **Owns neither the IRQ vector nor `HAL_HSEM_FreeCallback`:** the
///   application forwards both so multiple HSEM users can share the peripheral
///   without link-time symbol collisions.
///
/// Wiring in the application (CM7 uses `HSEM1_IRQHandler`, CM4 uses
/// `HSEM2_IRQHandler`):
/// @code
/// #include "delegate-mq/port/transport/shm-ring/Stm32HsemSignal.h"
///
/// static dmq::transport::Stm32HsemSignal s_signal(HSEM_LISTEN_ID, HSEM_PEER_ID);
///
/// extern "C" void HAL_HSEM_FreeCallback(uint32_t SemMask) {
///     s_signal.OnFreeFromIsr(SemMask);
/// }
/// extern "C" void HSEM1_IRQHandler(void) {    // HSEM2_IRQHandler on CM4
///     HAL_HSEM_IRQHandler();
/// }
/// @endcode
///
/// @note Header-only and opt-in (not included by DelegateMQ.h). No heap
/// allocation; `dmq::Semaphore` is constructed in-place on `Start()` so global
/// static instances are safe before RTOS kernel initialization.

#if defined(DMQ_STM32_HAL_HEADER)
    #include DMQ_STM32_HAL_HEADER
#elif __has_include("stm32h7xx_hal.h")
    #include "stm32h7xx_hal.h"
#else
    #error "Stm32HsemSignal: STM32H7 HAL header not found; define DMQ_STM32_HAL_HEADER"
#endif

#include "delegate-mq/port/transport/shm-ring/ShmRingTransport.h"
#include <atomic>
#include <chrono>
#include <cstdint>
#if defined(DMQ_HAS_SEMAPHORE)
    #include <optional>
#endif

namespace dmq::transport {

/// @brief Hardware-semaphore doorbell (`IShmSignal`) for STM32H7 dual-core MCUs.
class Stm32HsemSignal : public IShmSignal
{
public:
    static constexpr uint32_t MAX_HSEM_ID = 31u;

    /// @brief Default HSEM IRQ for the compiled core (`HSEM1_IRQn` on CM7,
    /// `HSEM2_IRQn` on CM4). Requires `CORE_CM7` or `CORE_CM4` (set by
    /// STM32CubeH7 dual-core builds) because `HSEM1_IRQn`/`HSEM2_IRQn` are enum
    /// values, not preprocessor macros.
    static constexpr IRQn_Type DefaultIrq() noexcept
    {
#if defined(CORE_CM4)
        return HSEM2_IRQn;
#elif defined(CORE_CM7)
        return HSEM1_IRQn;
#else
        #error "Stm32HsemSignal: define CORE_CM7 or CORE_CM4"
#endif
    }

    /// @param listenId HSEM ID (0..31) whose release wakes this core.
    /// @param peerId   HSEM ID (0..31) whose release wakes the peer core.
    Stm32HsemSignal(uint32_t listenId, uint32_t peerId)
        : m_listenId(listenId), m_peerId(peerId)
    {
        DMQ_ASSERT_TRUE(listenId <= MAX_HSEM_ID && peerId <= MAX_HSEM_ID && listenId != peerId);
    }

    Stm32HsemSignal(const Stm32HsemSignal&) = delete;
    Stm32HsemSignal& operator=(const Stm32HsemSignal&) = delete;

    /// @brief Enable the HSEM clock, NVIC interrupt, and notification for
    /// `listenId`. Call once from task/main context before creating the
    /// transport.
    /// @param irqPriority NVIC priority (must be numerically >=
    /// `configMAX_SYSCALL_INTERRUPT_PRIORITY` on FreeRTOS; default 6).
    /// @param irq         HSEM interrupt line (`DefaultIrq()` picks CM7/CM4).
    void Start(uint32_t irqPriority = 6u, IRQn_Type irq = DefaultIrq())
    {
#if defined(DMQ_HAS_SEMAPHORE)
        if (!m_sem.has_value())
            m_sem.emplace();
#else
        m_seenWakes = m_wakes.load(std::memory_order_acquire);
#endif
        m_irq = irq;
        m_started = true;

        __HAL_RCC_HSEM_CLK_ENABLE();
        // Discard any stale release that happened before this core listened
        __HAL_HSEM_CLEAR_FLAG(__HAL_HSEM_SEMID_TO_MASK(m_listenId));
        NVIC_SetPriority(m_irq, irqPriority);
        NVIC_EnableIRQ(m_irq);
        HAL_HSEM_ActivateNotification(__HAL_HSEM_SEMID_TO_MASK(m_listenId));
    }

    /// @brief Disable the notification for `listenId` (and optionally the NVIC
    /// line). Call after closing the transport.
    /// @param disableIrq Pass `false` if another HSEM user still needs `m_irq`.
    void Stop(bool disableIrq = true)
    {
        if (!m_started)
            return;
        const uint32_t mask = __HAL_HSEM_SEMID_TO_MASK(m_listenId);
        HAL_HSEM_DeactivateNotification(mask);
        if (disableIrq)
            NVIC_DisableIRQ(m_irq);
        __HAL_HSEM_CLEAR_FLAG(mask);
        if (disableIrq)
            NVIC_ClearPendingIRQ(m_irq);
        m_started = false;
    }

    /// @brief Ring the peer's doorbell. Called by `ShmRingTransport::Send()`.
    /// A doorbell that can't ring (the semaphore is held by someone else, or
    /// the HSEM clock is off) is counted: GetNotifyFailCount().
    void NotifyPeer() override
    {
        // HSEM only interrupts on release of a semaphore that was taken
        if (HAL_HSEM_FastTake(m_peerId) == HAL_OK) {
            HAL_HSEM_Release(m_peerId, 0u);
        } else {
            // Called under the transport's send lock: one writer at a time,
            // so a plain load/store (no read-modify-write)
            m_notifyFails.store(m_notifyFails.load(std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
        }
    }

    /// @brief Doorbells NotifyPeer() couldn't ring (`HAL_HSEM_FastTake()`
    /// failed). The message is in the ring; the peer finds it at its next
    /// wake-up or receive timeout. Non-zero means another user holds
    /// `peerId`, or the HSEM clock is off.
    uint32_t GetNotifyFailCount() const noexcept
    {
        return m_notifyFails.load(std::memory_order_relaxed);
    }

    /// @brief Wait until the peer notifies this core or `timeout` elapses.
    /// Faults if Start() hasn't run: the wait would return at once, every
    /// time, and the receive thread would spin.
    bool WaitForData(std::chrono::milliseconds timeout) override
    {
        DMQ_ASSERT_TRUE(m_started);
#if defined(DMQ_HAS_SEMAPHORE)
        if (!m_sem.has_value())
            return false;
        return m_sem->Wait(timeout);
#else
        uint32_t cur = m_wakes.load(std::memory_order_acquire);
        if (cur != m_seenWakes) {
            m_seenWakes = cur;
            return true;
        }
        if (timeout.count() <= 0)
            return false;
        const auto deadline = dmq::Clock::now() + timeout;
        while (dmq::Clock::now() < deadline) {
            cur = m_wakes.load(std::memory_order_acquire);
            if (cur != m_seenWakes) {
                m_seenWakes = cur;
                return true;
            }
        }
        return false;
#endif
    }

    /// @brief Total doorbells received on `listenId`.
    uint32_t GetWakeCount() const noexcept
    {
        return m_wakes.load(std::memory_order_relaxed);
    }

    /// @brief Forward `HAL_HSEM_FreeCallback(SemMask)` here from the
    /// application's HSEM interrupt handler.
    void OnFreeFromIsr(uint32_t semMask)
    {
        const uint32_t mask = __HAL_HSEM_SEMID_TO_MASK(m_listenId);
        if ((semMask & mask) == 0u)
            return;

        // HAL_HSEM_IRQHandler() disables the notification before invoking the
        // callback; re-arm immediately for the next wake.
        HAL_HSEM_ActivateNotification(mask);
        __DSB();

        // Single writer (ISR): plain load/store (no RMW atomic)
        m_wakes.store(m_wakes.load(std::memory_order_relaxed) + 1u, std::memory_order_release);

#if defined(DMQ_HAS_SEMAPHORE)
        if (m_sem.has_value())
            (void)m_sem->Signal();
#endif
    }

private:
    const uint32_t m_listenId;
    const uint32_t m_peerId;
    IRQn_Type m_irq = DefaultIrq();
    bool m_started = false;
    std::atomic<uint32_t> m_wakes{ 0u };
    std::atomic<uint32_t> m_notifyFails{ 0u };
#if defined(DMQ_HAS_SEMAPHORE)
    std::optional<dmq::Semaphore> m_sem;
#else
    uint32_t m_seenWakes = 0u;
#endif
};

} // namespace dmq::transport

#endif // DMQ_STM32_HSEM_SIGNAL_H
