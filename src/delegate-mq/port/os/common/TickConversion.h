#ifndef DMQ_TICK_CONVERSION_H
#define DMQ_TICK_CONVERSION_H

/// @file TickConversion.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Duration to kernel ticks, shared by the RTOS ports.
///
/// @details One conversion for every timeout and sleep a port hands its
/// kernel, so they all round the same way:
///
/// - Rounded up to whole ticks, from microseconds: never rounded down, and a
///   sub-millisecond or sub-tick wait doesn't become 0 (a non-blocking call).
///   Most kernels count a wait of n ticks from the next tick boundary, so the
///   first tick may be partial: n ticks can be a little over n-1 tick periods.
/// - Zero or negative: 0.
/// - Saturates at the caller's largest finite value, never wrapping into the
///   kernel's "wait forever" or past the tick type.
///
/// Each port wraps it with its own "forever" value for duration::max() (see
/// FreeRTOSToTicks(), ThreadXToTicks(), ZephyrToTimeout(),
/// CmsisRtos2ToTicks()).

#include <chrono>
#include <cstdint>

namespace dmq::os::detail {

    /// 2,000,000 hours, in 64 bits: std::chrono::hours may be a 32-bit int
    /// (MSVC, libc++), which overflows compared against a 32-bit seconds count
    using Hours64 = std::chrono::duration<int64_t, std::ratio<3600>>;

    /// @brief Ticks for a duration at a tick rate, rounded up.
    /// @param d the duration (a period of a nanosecond or coarser); zero or
    /// negative gives 0
    /// @param ticksPerSecond the kernel tick rate (Hz, at least 1)
    /// @param maxTicks the largest result (the kernel's longest finite wait)
    /// @return ceil(d * ticksPerSecond), at most maxTicks
    template <typename Rep, typename Period>
    constexpr uint64_t DurationToTicks(const std::chrono::duration<Rep, Period>& d,
                                       uint64_t ticksPerSecond, uint64_t maxTicks) noexcept
    {
        using DurationT = std::chrono::duration<Rep, Period>;
        if (d <= DurationT::zero())
            return 0;
        // Saturate before converting to microseconds, which would overflow
        // int64 for a huge finite seconds/hours value. 2,000,000 hours is more
        // than 2^32 ticks at any tick rate of 1 Hz or above.
        if (d > Hours64(2000000))
            return maxTicks;
        const uint64_t us = static_cast<uint64_t>(std::chrono::ceil<std::chrono::microseconds>(d).count());
        if (ticksPerSecond == 0u)
            ticksPerSecond = 1u;
        // Whole seconds and the rest apart, so us * rate can't overflow 64
        // bits before the result does (it did at 10 MHz after 21 days)
        if (ticksPerSecond > UINT64_MAX / 1000000u)
            return maxTicks;
        const uint64_t sec = us / 1000000u;
        const uint64_t remTicks = ((us % 1000000u) * ticksPerSecond + 999999u) / 1000000u;
        if (remTicks >= maxTicks || sec > (maxTicks - remTicks) / ticksPerSecond)
            return maxTicks;
        return sec * ticksPerSecond + remTicks;
    }

} // namespace dmq::os::detail

#endif // DMQ_TICK_CONVERSION_H
