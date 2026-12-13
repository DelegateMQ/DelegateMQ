#ifndef THREADX_THIS_THREAD_H
#define THREADX_THIS_THREAD_H

/// @file ThreadXThisThread.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Portable sleep_for()/yield() for the calling thread, ThreadX backend.
///
/// @details
/// This is dmq::ThisThread for this port (see DelegateOpt.h). GetCurrent()
/// uses RegistryCurrentThread, keyed by the calling thread's control block. Exists so
/// library internals that need to delay or yield (e.g. RetryMonitor backoff)
/// aren't forced to pull in the full dmq::os::Thread class -- which also
/// drags in the message queue, watchdog, and stats machinery -- just to
/// sleep. dmq::os::Thread::Sleep() forwards here too, so the ThreadX delay
/// call is implemented exactly once.

#include <tx_api.h>
#include "ThreadXCriticalSection.h"
#include "ThreadXClock.h"
#include "ThreadXTicks.h"
#include "delegate-mq/port/os/common/CurrentThreadStorage.h"
#include <chrono>

namespace dmq::os {

    /// @brief Key for RegistryCurrentThread: the calling thread's control
    /// block, or 0 in an ISR (and during tx_application_define()).
    /// tx_thread_identify() returns the interrupted thread inside an ISR, so
    /// dmq::ThisThread::GetCurrent() from an ISR returned that thread's
    /// IThread instead of nullptr; the kernel's system state tells them apart
    /// (detail::ThreadXSystemState(), on every ThreadX port). See
    /// docs/PORTING.md, "Current Thread".
    inline uintptr_t ThreadXCurrentThreadKey() {
        if (detail::ThreadXSystemState() != 0)
            return 0;
        return reinterpret_cast<uintptr_t>(tx_thread_identify());
    }

    struct ThreadXThisThread : RegistryCurrentThread<ThreadXCurrentThreadKey, ThreadXCriticalSection> {
        template<typename Rep, typename Period>
        static void sleep_for(std::chrono::duration<Rep, Period> d) {
            // Zero or negative: yield, as std::this_thread::sleep_for() may
            if (d <= std::chrono::duration<Rep, Period>::zero()) {
                tx_thread_relinquish();
                return;
            }
            // Rounded up to whole ticks, from microseconds: a sub-tick or
            // sub-millisecond sleep still waits a tick (this rounded down
            // before: 15 ms at 100 Hz slept 10). A wait too long for a
            // ULONG goes in steps.
            uint64_t ticks = detail::DurationToTicks(d, TX_TIMER_TICKS_PER_SECOND, UINT64_MAX);
            constexpr uint64_t MAX_STEP = 0x7FFFFFFFu;
            while (ticks > 0) {
                const uint64_t step = ticks > MAX_STEP ? MAX_STEP : ticks;
                tx_thread_sleep(static_cast<ULONG>(step));
                ticks -= step;
            }
        }

        /// @brief Sleep until dmq::Clock reaches t; returns at once if it
        /// already has. For drift-free periodic loops: next += period;
        /// sleep_until(next).
        /// @note ThreadX has no absolute sleep: this computes the ticks left
        /// and calls tx_thread_sleep(), so a preemption between the two delays
        /// the wake by as long as it lasts. The next period still starts from
        /// the absolute target, so the delay doesn't accumulate.
        template<typename Duration>
        static void sleep_until(const std::chrono::time_point<ThreadXClock, Duration>& t) {
            // Target in ticks, rounded up so the wake is never early
            const int64_t raw = static_cast<int64_t>(
                std::chrono::ceil<std::chrono::milliseconds>(t.time_since_epoch()).count());
            if (raw <= 0)
                return;     // before the clock's start: already past
            const uint64_t ms = static_cast<uint64_t>(raw);
            // Split so a far-future time point can't overflow
            const uint64_t tps = TX_TIMER_TICKS_PER_SECOND;
            const uint64_t target = (ms / 1000u) * tps + ((ms % 1000u) * tps + 999u) / 1000u;
            constexpr uint64_t MAX_STEP = 0x7FFFFFFFu;
            for (;;) {
                const uint64_t now = ThreadXClock::NowTicks();
                if (now >= target)
                    return;
                const uint64_t remaining = target - now;
                tx_thread_sleep(static_cast<ULONG>(remaining > MAX_STEP ? MAX_STEP : remaining));
            }
        }

        static void yield() noexcept {
            // ThreadX has no separate "yield" API -- relinquish is the
            // documented way to hand the CPU to other ready threads of the
            // same priority.
            tx_thread_relinquish();
        }
    };

} // namespace dmq::os

#endif // THREADX_THIS_THREAD_H
