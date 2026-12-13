#ifndef FREERTOS_TICKS_H
#define FREERTOS_TICKS_H

/// @file FreeRTOSTicks.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Duration to FreeRTOS ticks, for every timeout and sleep the port
/// hands the kernel.

#include "FreeRTOSHeaders.h"
#include "delegate-mq/port/os/common/TickConversion.h"
#include <chrono>
#include <cstdint>

namespace dmq::os {

    /// @brief Convert a duration to a FreeRTOS timeout in ticks.
    /// @details Rounded up (pdMS_TO_TICKS() rounds down, and takes only
    /// milliseconds), so a nonzero timeout never becomes 0 (see
    /// detail::DurationToTicks() on the partial first tick). duration::max() maps to portMAX_DELAY (forever); zero
    /// or negative to 0; a finite timeout too long for TickType_t saturates
    /// just below portMAX_DELAY. See detail::DurationToTicks().
    template<typename Rep, typename Period>
    TickType_t FreeRTOSToTicks(const std::chrono::duration<Rep, Period>& d) noexcept {
        // (max)(): a function-like max macro (windows.h, Arduino.h) can't expand
        if (d == (std::chrono::duration<Rep, Period>::max)())
            return portMAX_DELAY;
        return static_cast<TickType_t>(detail::DurationToTicks(
            d, configTICK_RATE_HZ, static_cast<uint64_t>(portMAX_DELAY) - 1u));
    }

    /// @brief Run a kernel wait with no timeout: wait(portMAX_DELAY), until it
    /// returns pdTRUE.
    /// @details portMAX_DELAY waits forever only with INCLUDE_vTaskSuspend == 1;
    /// without it, it is the longest finite wait (65535 ticks with 16-bit
    /// ticks: about a minute at 1 kHz), so the wait is repeated. With it, a
    /// failure is misuse (an ISR, a bad handle) and returned to the caller,
    /// which asserts on it.
    /// @param wait called with the tick count, returns the kernel's result
    ///   (e.g. a lambda around xSemaphoreTake(), called here, never stored)
    /// @return pdTRUE once taken (or the failure, with INCLUDE_vTaskSuspend)
    template <class Wait>
    BaseType_t FreeRTOSWaitForever(Wait&& wait)
    {
#if (INCLUDE_vTaskSuspend == 1)
        return wait(portMAX_DELAY);
#else
        BaseType_t ret;
        do {
            ret = wait(portMAX_DELAY);
        } while (ret != pdTRUE);
        return ret;
#endif
    }

} // namespace dmq::os

#endif // FREERTOS_TICKS_H
