#ifndef CLOCK_HELPER_H
#define CLOCK_HELPER_H

/// @file ClockHelper.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Timestamps in milliseconds or microseconds since this process's time base (dmq::Init(),
/// or the first timestamp), independent of the underlying clock's epoch.

#include "delegate-mq/delegate/DelegateOpt.h"
#include <chrono>
#include <cstdint>

namespace dmq::util {

namespace detail {
    struct ProcessStartTag {};

    /// @brief The time base, set once: by dmq::Init(), or else by the first call.
    /// @details No guarded static (no `__cxa_guard_*`, which can hang in an ISR or race between
    /// RTOS tasks on single-threaded toolchains): constant-initialized storage under a
    /// constant-initialized dmq::CriticalSection, so it is safe from any task or ISR.
    inline dmq::Clock::time_point ProcessStart() {
        static bool s_set = false;
        static dmq::Clock::rep s_count = 0;
        const dmq::LockGuard<dmq::CriticalSection> lock(
            dmq::detail::ImmortalLock<dmq::CriticalSection, ProcessStartTag>::Get());
        if (!s_set) {
            s_count = dmq::Clock::now().time_since_epoch().count();
            s_set = true;
        }
        return dmq::Clock::time_point(dmq::Clock::duration(s_count));
    }
}

/// @brief Set the timestamp time base now, if not set yet (called by dmq::Init()).
inline void InitTimestamps() { (void)detail::ProcessStart(); }

/// @brief Get elapsed time since the time base in milliseconds.
/// @details Normalizes to the time base so timestamps don't depend on the underlying clock's epoch
/// (e.g. FreeRTOS ticks vs. std::chrono::steady_clock, which counts from system boot). Timestamps
/// from two nodes are comparable only if their time bases were set at the same moment.
/// @return Milliseconds elapsed since dmq::Init(), or the first call to a dmq::util::Timestamp
/// function if dmq::Init() wasn't called.
inline uint64_t TimestampMs() {
    // The time base first: the operands of `-` have no set order, and a base
    // set after reading now() would make the difference negative
    const auto start = detail::ProcessStart();
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        dmq::Clock::now() - start).count());
}

/// @brief Get elapsed time since the time base in microseconds.
/// @return Microseconds elapsed since dmq::Init(), or the first call to a dmq::util::Timestamp
/// function if dmq::Init() wasn't called.
inline uint64_t TimestampUs() {
    const auto start = detail::ProcessStart();   // first, as in TimestampMs()
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        dmq::Clock::now() - start).count());
}

} // namespace dmq::util

#endif
