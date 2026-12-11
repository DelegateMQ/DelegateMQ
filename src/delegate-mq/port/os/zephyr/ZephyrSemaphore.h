#ifndef ZEPHYR_SEMAPHORE_H
#define ZEPHYR_SEMAPHORE_H

/// @file ZephyrSemaphore.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief dmq::Semaphore backing for Zephyr, using Zephyr's native k_sem
/// directly instead of the generic dmq::ConditionVariable + dmq::Mutex
/// implementation in delegate/Semaphore.h.
///
/// @details
/// Zephyr has no dmq::ConditionVariable port (no DMQ_HAS_CV), so the
/// generic Semaphore implementation isn't available here -- but Zephyr
/// already provides a native semaphore, which is a more direct fit
/// anyway (no need to build one out of a mutex + condition variable when
/// the RTOS already has a real one). DelegateOpt.h resolves dmq::Semaphore
/// to this type on Zephyr; see the "Semaphore" comment next to
/// DMQ_THREAD_ZEPHYR's `using Semaphore = ...;` there.
///
/// @note This header is included from DelegateOpt.h's early port-include
/// block, before "namespace dmq { ... }" opens and dmq::Duration is defined
/// inside it (including it any later would nest as dmq::dmq::os instead of
/// dmq::os) -- so, like ThreadXConditionVariable.h and
/// FreeRTOSConditionVariable.h, Wait() is templated on the chrono duration
/// type instead of depending on dmq::Duration directly. A dmq::Duration
/// argument still deduces through it seamlessly at the call site, since
/// dmq::Duration is itself a std::chrono::duration specialization.

#include <zephyr/kernel.h>
#include "ZephyrTicks.h"
#include <errno.h>
#include <chrono>
#include <cstdint>

namespace dmq::os {

    // =========================================================================
    // ZephyrSemaphore
    // A k_sem with a maximum count: 1 (the default) is binary, like the
    // generic dmq::Semaphore (Signal() when already signaled returns false);
    // more is dmq::CountingSemaphore. Wait() takes one.
    // =========================================================================
    class ZephyrSemaphore {
    public:
        /// @param initial count to start with
        /// @param max highest count; 1 (the default) is a binary semaphore,
        ///        more is a counting one (dmq::CountingSemaphore)
        explicit ZephyrSemaphore(uint32_t initial = 0, uint32_t max = 1) : m_max(max) {
            DMQ_ASSERT_TRUE(max >= 1 && initial <= max);
            const int err = k_sem_init(&m_sem, initial, max);
            DMQ_ASSERT_TRUE(err == 0);
            (void)err;
        }

        ~ZephyrSemaphore() = default;

        /// Called to wait on a semaphore to be signaled.
        /// @param[in] timeout - semaphore timeout
        /// @return Return true if semaphore signaled, false if timeout occurred.
        template<typename Rep, typename Period>
        bool Wait(const std::chrono::duration<Rep, Period>& timeout) {
            // Rounded up, in ticks: a sub-millisecond timeout used to become
            // K_NO_WAIT, and a long one overflowed K_MSEC() with 32-bit
            // timeouts. One longer than k_ticks_t holds (dmq::WAIT_INFINITE
            // at a fast tick without CONFIG_TIMEOUT_64BIT) waits in steps.
            if (timeout == (std::chrono::duration<Rep, Period>::max)())
                return k_sem_take(&m_sem, K_FOREVER) == 0;
            // Zero or negative: one non-blocking try
            uint64_t ticks = detail::DurationToTicks(timeout, CONFIG_SYS_CLOCK_TICKS_PER_SEC, UINT64_MAX);
            for (;;) {
                const uint64_t step = ticks > ZEPHYR_MAX_TIMEOUT_TICKS ? ZEPHYR_MAX_TIMEOUT_TICKS : ticks;
                const int err = k_sem_take(&m_sem, step == 0 ? K_NO_WAIT : K_TICKS(static_cast<k_ticks_t>(step)));
                // Only a timeout (-EAGAIN) goes on to the next step
                if (err != -EAGAIN)
                    return err == 0;
                ticks -= step;
                if (ticks == 0)
                    return false;
            }
        }

        /// Called to signal a semaphore.
        /// @return false if the count was already at max (unchanged)
        /// k_sem_give() caps the count at max by itself, silently; the check
        /// before it reports that (exact unless two threads give at once).
        bool Signal() {
            if (k_sem_count_get(&m_sem) >= m_max)
                return false;
            k_sem_give(&m_sem);
            return true;
        }

        ZephyrSemaphore(const ZephyrSemaphore&) = delete;
        ZephyrSemaphore& operator=(const ZephyrSemaphore&) = delete;

    private:
        struct k_sem m_sem;
        const unsigned int m_max;
    };

} // namespace dmq::os

#endif // ZEPHYR_SEMAPHORE_H
