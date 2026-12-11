#ifndef NUTTX_THIS_THREAD_H
#define NUTTX_THIS_THREAD_H

/// @file NuttXThisThread.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Portable sleep_for()/yield() for the calling thread, NuttX backend.
///
/// @details
/// This is dmq::ThisThread for this port (see DelegateOpt.h). GetCurrent()
/// uses RegistryCurrentThread, keyed by the calling thread's id. Exists so
/// library internals that need to delay or yield (e.g. RetryMonitor backoff)
/// aren't forced to pull in the full dmq::os::Thread class -- which also
/// drags in the message queue, watchdog, and stats machinery -- just to
/// sleep. dmq::os::Thread::Sleep() forwards here too, so the NuttX delay
/// call is implemented exactly once.

#include <time.h>
#include <sched.h>
#include "NuttXCriticalSection.h"
#include "NuttXClock.h"
#include "NuttXTime.h"
#include <errno.h>
#include <nuttx/arch.h>
#include <pthread.h>
#include "delegate-mq/port/os/common/CurrentThreadStorage.h"
#include <chrono>

namespace dmq::os {

    /// @brief Key for RegistryCurrentThread: the calling thread's id plus one (pid 0
    /// is the idle task, and 0 means "none"), or 0 inside an interrupt handler.
    inline uintptr_t NuttXCurrentThreadKey() {
        if (up_interrupt_context())
            return 0;
        return static_cast<uintptr_t>(pthread_self()) + 1;
    }

    struct NuttXThisThread : RegistryCurrentThread<NuttXCurrentThreadKey, NuttXCriticalSection> {
        template<typename Rep, typename Period>
        static void sleep_for(std::chrono::duration<Rep, Period> d) {
            // Zero or negative: yield, as std::this_thread::sleep_for() may
            if (d <= std::chrono::duration<Rep, Period>::zero()) {
                sched_yield();
                return;
            }
            // Rounded up to nanoseconds (a sub-millisecond sleep used to
            // truncate to none). Slept in steps of NUTTX_MAX_WAIT_STEP_NS
            // (NuttXTime.h): NuttX turns a nanosleep() into 32-bit ticks
            // without CONFIG_SYSTEM_TIME64.
            int64_t left = detail::NuttXCeilNs(d);
            while (left > 0) {
                const int64_t step = left > detail::NUTTX_MAX_WAIT_STEP_NS ? detail::NUTTX_MAX_WAIT_STEP_NS : left;
                struct timespec ts;
                ts.tv_sec = static_cast<time_t>(step / 1000000000LL);
                ts.tv_nsec = static_cast<long>(step % 1000000000LL);
                // A signal (EINTR) ends the sleep early: sleep the rest
                struct timespec rem;
                int err;
                while ((err = nanosleep(&ts, &rem)) != 0 && errno == EINTR)
                    ts = rem;
                // Any other failure (EINVAL) means the timespec is wrong,
                // which this code guarantees it isn't
                const bool slept = (err == 0);
                DMQ_ASSERT_TRUE(slept);
                (void)slept;
                left -= step;
            }
        }

        /// @brief Sleep until dmq::Clock (CLOCK_MONOTONIC) reaches t; returns
        /// at once if it already has. For drift-free periodic loops: next +=
        /// period; sleep_until(next). clock_nanosleep(TIMER_ABSTIME), so a
        /// preemption before the call doesn't delay the wake.
        template<typename Duration>
        static void sleep_until(const std::chrono::time_point<NuttXClock, Duration>& t) {
            const int64_t ns = static_cast<int64_t>(
                std::chrono::ceil<std::chrono::nanoseconds>(t.time_since_epoch()).count());
            if (ns <= 0)
                return;
            struct timespec ts;
            ts.tv_sec = static_cast<time_t>(ns / 1000000000LL);
            ts.tv_nsec = static_cast<long>(ns % 1000000000LL);
            // Restart after a signal (EINTR): the target is absolute. POSIX
            // returns the error; older NuttX returned -1 and set errno
            for (;;) {
                const int r = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr);
                if (!(r == EINTR || (r < 0 && errno == EINTR)))
                    break;
            }
        }

        static void yield() noexcept {
            sched_yield();
        }
    };

} // namespace dmq::os

#endif // NUTTX_THIS_THREAD_H
