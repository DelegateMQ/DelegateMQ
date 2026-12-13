#ifndef THREADX_SEMAPHORE_H
#define THREADX_SEMAPHORE_H

/// @file ThreadXSemaphore.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief dmq::Semaphore backing for ThreadX: one native TX_SEMAPHORE,
/// instead of the generic dmq::ConditionVariable + dmq::Mutex implementation
/// in delegate/Semaphore.h.
///
/// @details
/// Every async-wait call (DelegateAsyncWait) creates and destroys a
/// dmq::Semaphore. The generic one is two kernel objects on ThreadX (a
/// TX_MUTEX and the condition variable's TX_SEMAPHORE), and its Wait() and
/// Signal() lock the mutex three or four times. One TX_SEMAPHORE already
/// holds the "signaled" state the generic class tracks with a flag. Like all
/// ThreadX objects its control block lives in this object: no heap.
///
/// With max 1 (the default) it is binary, like the generic class; more is
/// dmq::CountingSemaphore. Signal() uses tx_semaphore_ceiling_put() with a
/// ceiling of max, so a Signal() at max returns false; Wait() takes one. Both
/// tx_semaphore_ceiling_put() and tx_semaphore_get(TX_NO_WAIT) are callable
/// from an interrupt.
///
/// @note Included from DelegateOpt.h's early port-include block, before
/// "namespace dmq { ... }" opens and dmq::Duration exists, so Wait() is
/// templated on the chrono duration type (a dmq::Duration deduces through it).

#include "tx_api.h"
#include "ThreadXTicks.h"
#include <chrono>
#include <cstdint>

namespace dmq::os {

    class ThreadXSemaphore {
    public:
        /// @param initial count to start with
        /// @param max highest count; 1 (the default) is a binary semaphore,
        ///        more is a counting one (dmq::CountingSemaphore)
        explicit ThreadXSemaphore(uint32_t initial = 0, uint32_t max = 1) : m_max(max) {
            DMQ_ASSERT_TRUE(max >= 1 && initial <= max);
            // const_cast<CHAR*>: the C API takes a non-const name
            const UINT status = tx_semaphore_create(&m_sem, const_cast<CHAR*>("DMQ_Semaphore"), initial);
            DMQ_ASSERT_TRUE(status == TX_SUCCESS);
        }

        ~ThreadXSemaphore() {
            tx_semaphore_delete(&m_sem);
        }

        /// Wait for Signal().
        /// @param[in] timeout How long to wait; duration::max() waits forever.
        /// A timeout shorter than one tick waits one tick, not zero; one
        /// longer than a ULONG of ticks holds waits in steps, in full.
        /// @return true if signaled, false on timeout (or a call that can't
        /// wait, such as from an ISR with a timeout).
        template<typename Rep, typename Period>
        bool Wait(const std::chrono::duration<Rep, Period>& timeout) {
            if (timeout == (std::chrono::duration<Rep, Period>::max)())
                return tx_semaphore_get(&m_sem, TX_WAIT_FOREVER) == TX_SUCCESS;
            // Zero or negative: one non-blocking try
            uint64_t ticks = detail::DurationToTicks(timeout, TX_TIMER_TICKS_PER_SECOND, UINT64_MAX);
            constexpr uint64_t MAX_STEP = static_cast<uint64_t>(TX_WAIT_FOREVER) - 1u;
            for (;;) {
                const uint64_t step = ticks > MAX_STEP ? MAX_STEP : ticks;
                const UINT status = tx_semaphore_get(&m_sem, static_cast<ULONG>(step));
                // Only a timeout (TX_NO_INSTANCE) goes on to the next step
                if (status != TX_NO_INSTANCE)
                    return status == TX_SUCCESS;
                ticks -= step;
                if (ticks == 0)
                    return false;
            }
        }

        /// Signal the semaphore (thread or interrupt context). Already
        /// signaled: no change (TX_CEILING_EXCEEDED, ignored).
        /// @return false if the count was already at max (unchanged)
        bool Signal() {
            // TX_CEILING_EXCEEDED at max; ISR-callable
            return tx_semaphore_ceiling_put(&m_sem, m_max) == TX_SUCCESS;
        }

        ThreadXSemaphore(const ThreadXSemaphore&) = delete;
        ThreadXSemaphore& operator=(const ThreadXSemaphore&) = delete;

    private:
        TX_SEMAPHORE m_sem;
        const ULONG m_max;
    };

} // namespace dmq::os

#endif // THREADX_SEMAPHORE_H
