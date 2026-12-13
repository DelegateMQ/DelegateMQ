#ifndef NUTTX_TIME_H
#define NUTTX_TIME_H

/// @file NuttXTime.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Duration to struct timespec for the NuttX port's timed waits
/// (sem_clockwait(), mq_timedsend(), nanosleep()). Plain C++ on <time.h>, so
/// the desktop unit tests include it too; the semaphore waits built on it
/// are in NuttXSemWait.h.
///
/// @details Rounded up to nanoseconds, so a sub-millisecond wait isn't lost;
/// zero or negative adds nothing; a long wait saturates instead of
/// overflowing a 32-bit time_t (NuttX without CONFIG_SYSTEM_TIME64), which
/// made the call fail at once with EINVAL.

#include "delegate-mq/port/os/common/TickConversion.h"
#include <time.h>
#include <chrono>
#include <cstdint>
#include <limits>
#include <type_traits>

namespace dmq::os::detail {

    /// The longest single timed wait the port hands NuttX, in nanoseconds
    /// (1000 s). NuttX converts a wait to 32-bit ticks without
    /// CONFIG_SYSTEM_TIME64: 2^31 ticks is about 35 minutes even at a 1 MHz
    /// tick. Longer waits go in steps of this, or are capped at it.
    inline constexpr int64_t NUTTX_MAX_WAIT_STEP_NS = 1000LL * 1000000000LL;

    /// @brief A duration in nanoseconds, rounded up: 0 for zero or negative,
    /// and at most detail::Hours64(2000000) (fits int64 nanoseconds).
    template<typename Rep, typename Period>
    int64_t NuttXCeilNs(const std::chrono::duration<Rep, Period>& d) noexcept {
        if (d <= std::chrono::duration<Rep, Period>::zero())
            return 0;
        if (d > Hours64(2000000))
            return std::chrono::duration_cast<std::chrono::nanoseconds>(Hours64(2000000)).count();
        return static_cast<int64_t>(std::chrono::ceil<std::chrono::nanoseconds>(d).count());
    }

    /// @brief Add a duration to an absolute deadline in place, carrying
    /// nanoseconds into seconds. Zero or negative leaves it unchanged (a
    /// deadline already reached: the timed call tries once). Saturates at
    /// the largest seconds value instead of wrapping.
    /// @details Works for any width and signedness of the seconds field
    /// (NuttX's time_t is 32 or 64 bits, signed or unsigned, by release and
    /// CONFIG_SYSTEM_TIME64), so it's templated on the timespec type, which
    /// also lets the unit tests try each.
    template<typename TimeSpec, typename Rep, typename Period>
    void NuttXAddToDeadline(TimeSpec& ts, const std::chrono::duration<Rep, Period>& d) noexcept {
        using Sec = decltype(ts.tv_sec);
        using Nsec = decltype(ts.tv_nsec);
        constexpr Sec MAX_SEC = (std::numeric_limits<Sec>::max)() - 1;
        const int64_t ns = NuttXCeilNs(d);
        if (ns == 0)
            return;
        int64_t sec = ns / 1000000000LL;
        int64_t nsec = static_cast<int64_t>(ts.tv_nsec) + ns % 1000000000LL;
        if (nsec >= 1000000000LL) {
            nsec -= 1000000000LL;
            sec += 1;
        }
        // In 64 bits, never overflowing: sec is at most about 7.2e9, so
        // MAX_SEC - sec can't overflow for a signed type (its MAX_SEC fits
        // int64), and an unsigned one checks sec against MAX_SEC first
        bool overflow;
        if constexpr (std::is_signed_v<Sec>) {
            overflow = static_cast<int64_t>(ts.tv_sec) > static_cast<int64_t>(MAX_SEC) - sec;
        } else {
            overflow = static_cast<uint64_t>(sec) > static_cast<uint64_t>(MAX_SEC) ||
                static_cast<uint64_t>(ts.tv_sec) > static_cast<uint64_t>(MAX_SEC) - static_cast<uint64_t>(sec);
        }
        if (overflow) {
            ts.tv_sec = MAX_SEC;
            ts.tv_nsec = static_cast<Nsec>(999999999L);
            return;
        }
        if constexpr (std::is_signed_v<Sec>)
            ts.tv_sec = static_cast<Sec>(static_cast<int64_t>(ts.tv_sec) + sec);
        else
            ts.tv_sec = static_cast<Sec>(static_cast<uint64_t>(ts.tv_sec) + static_cast<uint64_t>(sec));
        ts.tv_nsec = static_cast<Nsec>(nsec);
    }

} // namespace dmq::os::detail

#endif // NUTTX_TIME_H
