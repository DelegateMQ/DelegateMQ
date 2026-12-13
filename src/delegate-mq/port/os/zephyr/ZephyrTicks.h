#ifndef ZEPHYR_TICKS_H
#define ZEPHYR_TICKS_H

/// @file ZephyrTicks.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Duration to a Zephyr k_timeout_t, for every timeout and sleep the
/// port hands the kernel.
///
/// @details K_MSEC() takes whole milliseconds, so a sub-millisecond duration
/// became K_NO_WAIT, and with CONFIG_TIMEOUT_64BIT=n it takes 32 bits, so
/// dmq::WAIT_INFINITE (1000 hours) overflowed it. This converts in ticks,
/// rounded up, and saturates at the longest finite timeout instead.

#include <zephyr/kernel.h>
#include "delegate-mq/port/os/common/TickConversion.h"
#include <chrono>
#include <cstdint>

namespace dmq::os {

    /// The longest finite timeout, in ticks: k_ticks_t is 32 bits without
    /// CONFIG_TIMEOUT_64BIT (and -1 is K_FOREVER).
#if defined(CONFIG_TIMEOUT_64BIT)
    inline constexpr uint64_t ZEPHYR_MAX_TIMEOUT_TICKS = static_cast<uint64_t>(INT64_MAX / 2);
#else
    inline constexpr uint64_t ZEPHYR_MAX_TIMEOUT_TICKS = static_cast<uint64_t>(INT32_MAX);
#endif

    /// @brief Convert a duration to a Zephyr timeout.
    /// @details Rounded up, so a nonzero timeout never becomes K_NO_WAIT.
    /// duration::max() maps to K_FOREVER; zero
    /// or negative to K_NO_WAIT; a finite timeout too long for k_ticks_t
    /// saturates at ZEPHYR_MAX_TIMEOUT_TICKS. See detail::DurationToTicks().
    template<typename Rep, typename Period>
    k_timeout_t ZephyrToTimeout(const std::chrono::duration<Rep, Period>& d) noexcept {
        // (max)(): a function-like max macro (windows.h, Arduino.h) can't expand
        if (d == (std::chrono::duration<Rep, Period>::max)())
            return K_FOREVER;
        const uint64_t ticks = detail::DurationToTicks(
            d, CONFIG_SYS_CLOCK_TICKS_PER_SEC, ZEPHYR_MAX_TIMEOUT_TICKS);
        if (ticks == 0)
            return K_NO_WAIT;
        return K_TICKS(static_cast<k_ticks_t>(ticks));
    }

} // namespace dmq::os

#endif // ZEPHYR_TICKS_H
