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
/// @note A timed Wait() uses sem_clockwait() with an absolute
/// CLOCK_MONOTONIC deadline (detail::NuttXSemWaitFor() in NuttXSemWait.h), not
/// sem_timedwait()'s CLOCK_REALTIME one, so setting the wall clock doesn't
/// stretch or cut a wait.

#include <nuttx/arch.h>
#include <nuttx/irq.h>
#include <limits.h>
#include <sched.h>
#include <semaphore.h>
#include <time.h>
#include <errno.h>
#include "NuttXSemWait.h"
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
            // Resumes after a signal (EINTR), which used to return false
            if (timeout == (DurationT::max)())
                return detail::NuttXSemWait(&m_sem);

            // On CLOCK_MONOTONIC (setting the wall clock doesn't stretch it),
            // rounded up, in steps of NUTTX_MAX_WAIT_STEP_NS (NuttX turns the
            // deadline back into 32-bit ticks without CONFIG_SYSTEM_TIME64),
            // resuming after a signal. Zero or negative: one non-blocking try.
            return detail::NuttXSemWaitFor(&m_sem, timeout) == 0;
        }

        /// Called to signal a semaphore.
        /// @return false if the count was already at max (unchanged). sem_t
        /// has no ceiling, so the check and the sem_post() run with
        /// interrupts masked (enter_critical_section(), as NuttXCriticalSection): no
        /// thread or ISR can signal in between, so the count never passes max.
        /// From a thread, the scheduler is locked too, so a waiter sem_post()
        /// wakes runs after interrupts are back on, not inside the masked span.
        bool Signal() {
            const bool inIsr = up_interrupt_context();
            if (!inIsr)
                sched_lock();
            // enter_critical_section(), not up_irq_save(): under CONFIG_SMP it
            // also holds the global lock, so another CPU can't signal in between
            const irqstate_t flags = enter_critical_section();
            int val = 0;
            bool ok = false;
            if (!(sem_getvalue(&m_sem, &val) == 0 && val >= m_max))
                ok = sem_post(&m_sem) == 0;
            leave_critical_section(flags);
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
