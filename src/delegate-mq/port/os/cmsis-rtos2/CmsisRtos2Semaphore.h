#ifndef CMSIS_RTOS2_SEMAPHORE_H
#define CMSIS_RTOS2_SEMAPHORE_H

/// @file CmsisRtos2Semaphore.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief dmq::Semaphore backing for CMSIS-RTOS2, using osSemaphore
/// directly instead of the generic dmq::ConditionVariable + dmq::Mutex
/// implementation in delegate/Semaphore.h.
///
/// @details
/// CMSIS-RTOS2 has no dmq::ConditionVariable port (no DMQ_HAS_CV) -- and no
/// native condition-variable primitive to build one from, unlike Zephyr's
/// k_condvar. It does have a native semaphore (osSemaphore), which
/// is a direct fit for what dmq::Semaphore actually needs: no need to build
/// one out of a mutex + condition variable when the RTOS already has a real
/// one. DelegateOpt.h resolves dmq::Semaphore to this type on CMSIS-RTOS2;
/// see the "Semaphore" comment next to DMQ_THREAD_CMSIS_RTOS2's
/// `using Semaphore = ...;` there.
///
/// @note This header is included from DelegateOpt.h's early port-include
/// block, before "namespace dmq { ... }" opens and dmq::Duration is defined
/// inside it (including it any later would nest as dmq::dmq::os instead of
/// dmq::os) -- so, like the other CMSIS-RTOS2 port files, Wait() is
/// templated on the chrono duration type instead of depending on
/// dmq::Duration directly. A dmq::Duration argument still deduces through
/// it seamlessly at the call site, since dmq::Duration is itself a
/// std::chrono::duration specialization.
///
/// @note osSemaphoreAcquire()'s timeout is in kernel ticks; Wait() converts
/// with detail::DurationToTicks() and waits in steps of
/// CMSIS_RTOS2_MAX_TIMEOUT_TICKS (CmsisRtos2Ticks.h), so any tick rate works.

#include "cmsis_os2.h"
#include "CmsisRtos2Ticks.h"
#include <chrono>
#include <cstdint>

namespace dmq::os {

    // =========================================================================
    // CmsisRtos2Semaphore
    // An osSemaphore with a maximum count: 1 (the default) is binary, like
    // the generic dmq::Semaphore (Signal() when already signaled returns
    // false); more is dmq::CountingSemaphore. Wait() takes one.
    // =========================================================================
    class CmsisRtos2Semaphore {
    public:
        /// @param initial count to start with
        /// @param max highest count; 1 (the default) is a binary semaphore,
        ///        more is a counting one (dmq::CountingSemaphore)
        explicit CmsisRtos2Semaphore(uint32_t initial = 0, uint32_t max = 1) {
            DMQ_ASSERT_TRUE(max >= 1 && initial <= max);
            m_id = osSemaphoreNew(max, initial, nullptr);
            DMQ_ASSERT_TRUE(m_id != nullptr);
        }

        ~CmsisRtos2Semaphore() {
            if (m_id) osSemaphoreDelete(m_id);
        }

        /// Called to wait on a semaphore to be signaled.
        /// @param[in] timeout - semaphore timeout; duration::max() waits
        /// forever. One longer than the kernel's longest finite wait
        /// (dmq::WAIT_INFINITE at a fast tick) waits in steps, in full.
        /// @return Return true if semaphore signaled, false if timeout occurred.
        template<typename Rep, typename Period>
        bool Wait(const std::chrono::duration<Rep, Period>& timeout) {
            if (!m_id) return false;
            if (timeout == (std::chrono::duration<Rep, Period>::max)())
                return osSemaphoreAcquire(m_id, osWaitForever) == osOK;
            // Zero or negative: one non-blocking try
            uint64_t ticks = detail::DurationToTicks(timeout, CmsisRtos2TickFreq(), UINT64_MAX);
            for (;;) {
                const uint64_t step = ticks > CMSIS_RTOS2_MAX_TIMEOUT_TICKS ? CMSIS_RTOS2_MAX_TIMEOUT_TICKS : ticks;
                const osStatus_t status = osSemaphoreAcquire(m_id, static_cast<uint32_t>(step));
                // Only a timeout goes on to the next step (a zero-tick try
                // that finds no token returns osErrorResource)
                if (status != osErrorTimeout)
                    return status == osOK;
                ticks -= step;
                if (ticks == 0)
                    return false;
            }
        }

        /// Called to signal a semaphore.
        /// @return false if the count was already at max (unchanged)
        bool Signal() {
            // osErrorResource at max; ISR-callable
            return m_id != nullptr && osSemaphoreRelease(m_id) == osOK;
        }

        CmsisRtos2Semaphore(const CmsisRtos2Semaphore&) = delete;
        CmsisRtos2Semaphore& operator=(const CmsisRtos2Semaphore&) = delete;

    private:
        osSemaphoreId_t m_id = nullptr;
    };

} // namespace dmq::os

#endif // CMSIS_RTOS2_SEMAPHORE_H
