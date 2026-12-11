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

} // namespace dmq::os

#endif // FREERTOS_TICKS_H
