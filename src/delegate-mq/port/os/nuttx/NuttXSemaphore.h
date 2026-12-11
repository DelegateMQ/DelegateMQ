#ifndef NUTTX_SEMAPHORE_H
#define NUTTX_SEMAPHORE_H

/// @file NuttXSemaphore.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief dmq::Semaphore backing for NuttX, using its native POSIX sem_t
/// directly instead of the generic dmq::ConditionVariable + dmq::Mutex
/// implementation in delegate/Semaphore.h.
///
/// @details
/// NuttX has no dmq::ConditionVariable port (no DMQ_HAS_CV) -- not because
/// it lacks pthread_cond_t (it has a real one), but because a native
/// sem_t is a more direct fit for what dmq::Semaphore actually needs, the
/// same reasoning ZephyrSemaphore.h and CmsisRtos2Semaphore.h give for
/// their own RTOSes: no need to build a semaphore out of a mutex +
/// condition variable when the platform already has a real one. DelegateOpt.h
/// resolves dmq::Semaphore to this type on NuttX; see the "Semaphore"
/// comment next to DMQ_THREAD_NUTTX's `using Semaphore = ...;` there.
///
/// @note This header is included from DelegateOpt.h's early port-include
/// block, before "namespace dmq { ... }" opens and dmq::Duration is defined
/// inside it (including it any later would nest as dmq::dmq::os instead of
/// dmq::os) -- so, like ZephyrSemaphore.h and CmsisRtos2Semaphore.h, Wait()
/// is templated on the chrono duration type instead of depending on
/// dmq::Duration directly. A dmq::Duration argument still deduces through
/// it seamlessly at the call site, since dmq::Duration is itself a
/// std::chrono::duration specialization.
///
/// @note sem_timedwait() takes an ABSOLUTE CLOCK_REALTIME deadline, not a
/// relative duration -- this computes that deadline from clock_gettime()
/// plus the caller's relative timeout, the standard POSIX idiom.

#include <nuttx/arch.h>
#include <nuttx/irq.h>
#include <limits.h>
#include <sched.h>
#include <semaphore.h>
#include <time.h>
#include <errno.h>
#include "NuttXTime.h"
#include <chrono>
#include <cstdint>

namespace dmq::os {

    // =========================================================================
    // NuttXSemaphore
    // A sem_t with a maximum count: 1 (the default) is binary, like the
    // generic dmq::Semaphore (Signal() when already signaled returns false);
    // more is dmq::CountingSemaphore. Wait() takes one.
    // =========================================================================
    class NuttXSemaphore {
    public:
        /// @param initial count to start with
        /// @param max highest count, at most SEM_VALUE_MAX; 1 (the default) is
        ///        a binary semaphore, more is a counting one (dmq::CountingSemaphore)
        explicit NuttXSemaphore(uint32_t initial = 0, uint32_t max = 1) : m_max(static_cast<int>(max)) {
            DMQ_ASSERT_TRUE(max >= 1 && initial <= max && max <= static_cast<uint32_t>(SEM_VALUE_MAX));
            const int err = sem_init(&m_sem, 0, initial);
            DMQ_ASSERT_TRUE(err == 0);
            (void)err;
        }

        ~NuttXSemaphore() {
            sem_destroy(&m_sem);
        }

        /// Called to wait on a semaphore to be signaled.
        /// @param[in] timeout - semaphore timeout
        /// @return Return true if semaphore signaled, false if timeout occurred.
        template<typename Rep, typename Period>
        bool Wait(const std::chrono::duration<Rep, Period>& timeout) {
            using DurationT = std::chrono::duration<Rep, Period>;
            if (timeout == (DurationT::max)()) {
                return sem_wait(&m_sem) == 0;
            }

            // Zero or negative: one non-blocking try (a negative timeout
            // used to build an invalid deadline, EINVAL even when signaled)
            if (timeout <= std::chrono::duration<Rep, Period>::zero())
                return sem_trywait(&m_sem) == 0;
            // Rounded up, in steps of at most NUTTX_MAX_WAIT_STEP_NS: NuttX turns
            // the absolute deadline back into ticks, 32 bits without
            // CONFIG_SYSTEM_TIME64, so one long wait (dmq::WAIT_INFINITE)
            // would overflow there. Each step waits in full.
            int64_t left = detail::NuttXCeilNs(timeout);
            while (left > 0) {
                const int64_t step = left > detail::NUTTX_MAX_WAIT_STEP_NS ? detail::NUTTX_MAX_WAIT_STEP_NS : left;
                struct timespec ts;
                clock_gettime(CLOCK_REALTIME, &ts);
                detail::NuttXAddToDeadline(ts, std::chrono::nanoseconds(step));
                if (sem_timedwait(&m_sem, &ts) == 0)
                    return true;
                // Only a timeout goes on to the next step (EINTR: see the
                // NuttX signal handling in the port's audit notes)
                if (errno != ETIMEDOUT)
                    return false;
                left -= step;
            }
            return false;
        }

        /// Called to signal a semaphore.
        /// @return false if the count was already at max (unchanged). sem_t
        /// has no ceiling, so the check and the sem_post() run with
        /// interrupts masked (up_irq_save(), as NuttXCriticalSection): no
        /// thread or ISR can signal in between, so the count never passes max.
        /// From a thread, the scheduler is locked too, so a waiter sem_post()
        /// wakes runs after interrupts are back on, not inside the masked span.
        bool Signal() {
            const bool inIsr = up_interrupt_context();
            if (!inIsr)
                sched_lock();
            const irqstate_t flags = up_irq_save();
            int val = 0;
            bool ok = false;
            if (!(sem_getvalue(&m_sem, &val) == 0 && val >= m_max))
                ok = sem_post(&m_sem) == 0;
            up_irq_restore(flags);
            if (!inIsr)
                sched_unlock();
            return ok;
        }

        NuttXSemaphore(const NuttXSemaphore&) = delete;
        NuttXSemaphore& operator=(const NuttXSemaphore&) = delete;

    private:
        sem_t m_sem;
        const int m_max;
    };

} // namespace dmq::os

#endif // NUTTX_SEMAPHORE_H
