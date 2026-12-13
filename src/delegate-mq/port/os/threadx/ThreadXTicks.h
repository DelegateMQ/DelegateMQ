#ifndef THREADX_TICKS_H
#define THREADX_TICKS_H

/// @file ThreadXTicks.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Duration to ThreadX ticks, for every timeout and sleep the port
/// hands the kernel.

#include "tx_api.h"
#include "delegate-mq/port/os/common/TickConversion.h"
#include <chrono>
#include <cstdint>

namespace dmq::os {

    /// @brief Convert a duration to a ThreadX wait option in ticks.
    /// @details Rounded up, so a nonzero timeout never becomes TX_NO_WAIT
    /// (see detail::DurationToTicks() on the partial first tick).
    /// duration::max() maps to TX_WAIT_FOREVER;
    /// zero or negative to TX_NO_WAIT; a finite timeout too long for a ULONG
    /// saturates just below TX_WAIT_FOREVER. See detail::DurationToTicks().
    template<typename Rep, typename Period>
    ULONG ThreadXToTicks(const std::chrono::duration<Rep, Period>& d) noexcept {
        // (max)(): a function-like max macro (windows.h, Arduino.h) can't expand
        if (d == (std::chrono::duration<Rep, Period>::max)())
            return TX_WAIT_FOREVER;
        return static_cast<ULONG>(detail::DurationToTicks(
            d, TX_TIMER_TICKS_PER_SECOND, static_cast<uint64_t>(TX_WAIT_FOREVER) - 1u));
    }

} // namespace dmq::os

#endif // THREADX_TICKS_H
