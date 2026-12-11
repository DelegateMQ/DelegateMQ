#ifndef CMSIS_RTOS2_TICKS_H
#define CMSIS_RTOS2_TICKS_H

/// @file CmsisRtos2Ticks.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Converts between std::chrono durations and CMSIS-RTOS2 kernel ticks.
///
/// @details
/// Every CMSIS-RTOS2 timeout (osSemaphoreAcquire, osMessageQueuePut/Get,
/// osDelay, ...) and osKernelGetTickCount() are in kernel ticks, and the tick
/// rate is whatever the kernel is configured for (osKernelGetTickFreq()), not
/// necessarily 1 kHz. Every place in this port that passes a timeout to the
/// kernel or reads the tick count goes through these helpers.
///
/// Included from DelegateOpt.h's early port-include block (before namespace
/// dmq opens), so it doesn't use dmq::Duration; the helpers are templated on
/// the chrono duration type instead, like CmsisRtos2Semaphore::Wait().

#include "cmsis_os2.h"
#include "delegate-mq/port/os/common/TickConversion.h"
#include <chrono>
#include <cstdint>

namespace dmq::os {

    /// @return the kernel tick rate in Hz (1000 if the kernel reports 0).
    inline uint32_t CmsisRtos2TickFreq() noexcept {
        uint32_t freq = osKernelGetTickFreq();
        return freq != 0 ? freq : 1000u;
    }

    /// The longest finite timeout in ticks. Zephyr's CMSIS layer hands it to
    /// a 32-bit k_ticks_t without CONFIG_TIMEOUT_64BIT, where the kernel's
    /// own rounding could wrap a value near 2^32 into K_FOREVER.
#if defined(__ZEPHYR__) && !defined(CONFIG_TIMEOUT_64BIT)
    inline constexpr uint64_t CMSIS_RTOS2_MAX_TIMEOUT_TICKS = 0x7FFFFFFFu;
#else
    inline constexpr uint64_t CMSIS_RTOS2_MAX_TIMEOUT_TICKS = static_cast<uint64_t>(osWaitForever) - 1u;
#endif

    /// @brief Convert a duration to a CMSIS-RTOS2 timeout in kernel ticks.
    /// @details Rounds up, so a nonzero timeout never becomes 0 (a non-blocking
    /// call). duration::max() maps to osWaitForever; a zero or negative
    /// duration maps to 0. A finite timeout too long saturates at
    /// CMSIS_RTOS2_MAX_TIMEOUT_TICKS.
    template<typename Rep, typename Period>
    uint32_t CmsisRtos2ToTicks(const std::chrono::duration<Rep, Period>& d) noexcept {
        // (max)(): a function-like max macro (windows.h, Arduino.h) can't expand
        if (d == (std::chrono::duration<Rep, Period>::max)())
            return osWaitForever;
        return static_cast<uint32_t>(detail::DurationToTicks(
            d, CmsisRtos2TickFreq(), CMSIS_RTOS2_MAX_TIMEOUT_TICKS));
    }

    /// @brief Convert a kernel tick count to milliseconds.
    inline uint64_t CmsisRtos2TicksToMs(uint64_t ticks) noexcept {
        const uint64_t freq = CmsisRtos2TickFreq();
        if (freq == 1000u)
            return ticks;
        // Split to avoid overflowing ticks * 1000 on a long uptime.
        return (ticks / freq) * 1000u + ((ticks % freq) * 1000u) / freq;
    }

} // namespace dmq::os

#endif // CMSIS_RTOS2_TICKS_H
