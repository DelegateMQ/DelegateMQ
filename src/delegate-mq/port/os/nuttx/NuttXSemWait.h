#ifndef NUTTX_SEM_WAIT_H
#define NUTTX_SEM_WAIT_H

/// @file NuttXSemWait.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Semaphore waits for the NuttX port that survive signals (EINTR)
/// and run on CLOCK_MONOTONIC, used by NuttXSemaphore, NuttXDelegateQueue
/// and NuttXThread.

#include "NuttXTime.h"
#include <semaphore.h>
#include <errno.h>
#include <time.h>
#include <chrono>
#include <cstdint>

namespace dmq::os::detail {

    /// @brief sem_wait() that resumes after a signal (EINTR), which would
    /// otherwise return early without the semaphore.
    /// @return true once taken; false on any other failure (misuse, e.g. an
    /// invalid semaphore), which the caller reports.
    inline bool NuttXSemWait(sem_t* sem) noexcept {
        int r;
        while ((r = sem_wait(sem)) != 0 && errno == EINTR) {
        }
        return r == 0;
    }

    /// @brief Wait on a semaphore for a duration, on CLOCK_MONOTONIC: setting
    /// the wall clock (CLOCK_REALTIME, what sem_timedwait() uses) doesn't
    /// stretch or cut the wait. Rounded up; zero or negative is one
    /// non-blocking try; a signal (EINTR) resumes against the same deadline;
    /// a long wait goes in steps of NUTTX_MAX_WAIT_STEP_NS, in full.
    /// @return 0 when taken, ETIMEDOUT (EAGAIN for the non-blocking try) when
    /// not, or another errno on misuse.
    template<typename Rep, typename Period>
    int NuttXSemWaitFor(sem_t* sem, const std::chrono::duration<Rep, Period>& d) noexcept {
        int64_t left = NuttXCeilNs(d);
        if (left == 0)
            return sem_trywait(sem) == 0 ? 0 : errno;
        while (left > 0) {
            const int64_t step = left > NUTTX_MAX_WAIT_STEP_NS ? NUTTX_MAX_WAIT_STEP_NS : left;
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            NuttXAddToDeadline(ts, std::chrono::nanoseconds(step));
            int r;
            while ((r = sem_clockwait(sem, CLOCK_MONOTONIC, &ts)) != 0 && errno == EINTR) {
            }
            if (r == 0)
                return 0;
            if (errno != ETIMEDOUT)
                return errno;
            left -= step;
        }
        return ETIMEDOUT;
    }

} // namespace dmq::os::detail

#endif // NUTTX_SEM_WAIT_H
