#ifndef FREERTOS_SEMAPHORE_H
#define FREERTOS_SEMAPHORE_H

/// @file FreeRTOSSemaphore.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief dmq::Semaphore backing for FreeRTOS: one native semaphore,
/// instead of the generic dmq::ConditionVariable + dmq::Mutex implementation
/// in delegate/Semaphore.h.
///
/// @details
/// Every async-wait call (DelegateAsyncWait) creates and destroys a
/// dmq::Semaphore. The generic one is two kernel objects on FreeRTOS (a
/// mutex and the condition variable's binary semaphore), both from the heap,
/// and its Wait() and Signal() lock the mutex three or four times. A binary
/// semaphore already holds the "signaled once" state the generic class
/// tracks with a flag, so on FreeRTOS one is enough. Measured on an ESP32-S3
/// (ESP-IDF, 160 MHz): creating and destroying the generic one costs 28 us;
/// a binary semaphore in static storage, 2.3 us.
///
/// The semaphore lives inside this object (xSemaphoreCreateBinaryStatic())
/// when configSUPPORT_STATIC_ALLOCATION is 1, so it takes no heap. Otherwise
/// (e.g. STM32duino FreeRTOS) it comes from the heap (xSemaphoreCreateBinary()).
///
/// With max 1 (the default) it is a binary semaphore, like the generic class:
/// Signal() when already signaled returns false, and Wait() takes the one
/// pending signal. With more, it is a FreeRTOS counting semaphore
/// (dmq::CountingSemaphore; needs configUSE_COUNTING_SEMAPHORES 1).
/// Signal() is safe from an interrupt (xSemaphoreGiveFromISR()), detected
/// the same way as FreeRTOSCriticalSection.
///
/// @note Included from DelegateOpt.h's early port-include block, before
/// "namespace dmq { ... }" opens and dmq::Duration exists, so Wait() is
/// templated on the chrono duration type (a dmq::Duration deduces through it).

#include "FreeRTOSHeaders.h"
#include "FreeRTOSCriticalSection.h"
#include "FreeRTOSTicks.h"
#include <chrono>
#include <cstdint>

namespace dmq::os {

    class FreeRTOSSemaphore {
    public:
        /// @param initial count to start with
        /// @param max highest count; 1 (the default) is a binary semaphore,
        ///        more is a counting one (dmq::CountingSemaphore)
        explicit FreeRTOSSemaphore(uint32_t initial = 0, uint32_t max = 1) {
            DMQ_ASSERT_TRUE(max >= 1 && initial <= max);
            if (max == 1) {
                // Binary: no configUSE_COUNTING_SEMAPHORES needed
#if (configSUPPORT_STATIC_ALLOCATION == 1)
                m_sem = xSemaphoreCreateBinaryStatic(&m_buffer);
#else
                m_sem = xSemaphoreCreateBinary();
#endif
                if (m_sem != NULL && initial == 1)
                    xSemaphoreGive(m_sem);
            } else {
                // Counting: FreeRTOS compiles it only with
                // configUSE_COUNTING_SEMAPHORES == 1 (its default is 0)
#if defined(configUSE_COUNTING_SEMAPHORES) && (configUSE_COUNTING_SEMAPHORES == 1)
#if (configSUPPORT_STATIC_ALLOCATION == 1)
                m_sem = xSemaphoreCreateCountingStatic(max, initial, &m_buffer);
#else
                m_sem = xSemaphoreCreateCounting(max, initial);
#endif
#else
                // dmq::CountingSemaphore needs configUSE_COUNTING_SEMAPHORES 1
                // in FreeRTOSConfig.h
                DMQ_ASSERT();
#endif
            }
            DMQ_ASSERT_TRUE(m_sem != NULL);
        }

        ~FreeRTOSSemaphore() {
            if (m_sem)
                vSemaphoreDelete(m_sem);
        }

        /// Wait for Signal().
        /// @param[in] timeout How long to wait; duration::max() waits forever.
        /// A timeout shorter than one tick waits one tick, not zero; one
        /// longer than TickType_t holds (dmq::WAIT_INFINITE with 16-bit ticks)
        /// waits in steps, in full.
        /// @return true if signaled, false on timeout.
        template<typename Rep, typename Period>
        bool Wait(const std::chrono::duration<Rep, Period>& timeout) {
            if (!m_sem)
                return false;
            if (timeout == (std::chrono::duration<Rep, Period>::max)())
                return FreeRTOSWaitForever(
                    [this](TickType_t t) { return xSemaphoreTake(m_sem, t); }) == pdTRUE;
            // Zero or negative: one non-blocking try
            uint64_t ticks = detail::DurationToTicks(timeout, configTICK_RATE_HZ, UINT64_MAX);
            constexpr uint64_t MAX_STEP = static_cast<uint64_t>(portMAX_DELAY) - 1u;
            for (;;) {
                const uint64_t step = ticks > MAX_STEP ? MAX_STEP : ticks;
                if (xSemaphoreTake(m_sem, static_cast<TickType_t>(step)) == pdTRUE)
                    return true;
                ticks -= step;
                if (ticks == 0)
                    return false;
            }
        }

        /// Signal the semaphore (task or interrupt context): add one to the count.
        /// @return false if the count was already at max (unchanged)
        bool Signal() {
            if (!m_sem)
                return false;
#if defined(DMQ_FREERTOS_SIMULATOR)
            // Simulator ports (Windows/Linux): no hardware interrupt to detect
            return xSemaphoreGive(m_sem) == pdTRUE;
#else
            if (detail::IsInsideFreeRTOSInterrupt() != pdFALSE) {
                BaseType_t higherPriorityTaskWoken = pdFALSE;
                const BaseType_t given = xSemaphoreGiveFromISR(m_sem, &higherPriorityTaskWoken);
                portYIELD_FROM_ISR(higherPriorityTaskWoken);
                return given == pdTRUE;
            }
            return xSemaphoreGive(m_sem) == pdTRUE;
#endif
        }

        FreeRTOSSemaphore(const FreeRTOSSemaphore&) = delete;
        FreeRTOSSemaphore& operator=(const FreeRTOSSemaphore&) = delete;

    private:

        SemaphoreHandle_t m_sem = NULL;
#if (configSUPPORT_STATIC_ALLOCATION == 1)
        StaticSemaphore_t m_buffer;
#endif
    };

} // namespace dmq::os

#endif // FREERTOS_SEMAPHORE_H
