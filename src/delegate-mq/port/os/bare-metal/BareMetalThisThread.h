#ifndef BARE_METAL_THIS_THREAD_H
#define BARE_METAL_THIS_THREAD_H

/// @file BareMetalThisThread.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Portable sleep_for()/yield() for the calling thread, bare-metal backend.
///
/// @details
/// This is dmq::ThisThread for this port (see DelegateOpt.h). GetCurrent()
/// has no per-thread storage here yet and returns nullptr. There is
/// no scheduler on DMQ_THREAD_NONE, so sleep_for() busy-waits against
/// BareMetalClock -- the same tick source Timer already keys off of -- rather
/// than pretending a real blocking delay exists. yield() is a no-op: with a
/// single thread of control (a superloop), there is nothing else to hand the
/// CPU to; hardware ISRs preempt regardless of this call.

#include "BareMetalClock.h"
#include "delegate-mq/port/os/common/TickConversion.h"
#include "delegate-mq/port/os/common/CurrentThreadStorage.h"
#include <chrono>

namespace dmq::os {

    struct BareMetalThisThread : NoCurrentThread {
        template<typename Rep, typename Period>
        static void sleep_for(std::chrono::duration<Rep, Period> d) {
            if (d <= std::chrono::duration<Rep, Period>::zero())
                return;
            // Rounded up to the clock's tick (a sub-millisecond wait used to
            // truncate to none). Waits until MORE than that has passed: the
            // start reading may be late in its tick, so an elapsed count equal
            // to the wait could be up to one tick short.
            // Saturated first: ceil() of a huge coarse duration (seconds::max())
            // would overflow and wrap negative
            const auto wait = (d > dmq::os::detail::Hours64(2000000))
                ? std::chrono::duration_cast<BareMetalClock::duration>(dmq::os::detail::Hours64(2000000))
                : std::chrono::ceil<BareMetalClock::duration>(d);
            const auto start = BareMetalClock::now();
            while (BareMetalClock::now() - start <= wait) {
                // Busy-wait: no scheduler to yield to on bare metal.
            }
        }

        /// @brief Busy-wait until dmq::Clock (g_ticks) reaches t; returns at
        /// once if it already has. For drift-free periodic loops: next +=
        /// period; sleep_until(next).
        template<typename Duration>
        static void sleep_until(const std::chrono::time_point<BareMetalClock, Duration>& t) {
            while (BareMetalClock::now() < t) {
            }
        }

        static void yield() noexcept {
            // No-op: single thread of control on bare metal.
        }
    };

} // namespace dmq::os

#endif // BARE_METAL_THIS_THREAD_H
