#ifndef CMSIS_RTOS2_MUTEX_H
#define CMSIS_RTOS2_MUTEX_H

/// @file CmsisRtos2Mutex.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief dmq::Mutex and dmq::RecursiveMutex for CMSIS-RTOS2, over osMutex.

#include "cmsis_os2.h"

namespace dmq::os {

    // =========================================================================
    // CmsisRtos2Mutex (Non-Recursive)
    // =========================================================================
    class CmsisRtos2Mutex {
    public:
        CmsisRtos2Mutex() {
            // Non-recursive, with priority inheritance like the mutexes on
            // the other RTOS ports (a low-priority holder can't block a
            // high-priority waiter behind a medium-priority thread)
            osMutexAttr_t attr = {};
            attr.attr_bits = osMutexPrioInherit;
            m_id = osMutexNew(&attr);
            DMQ_ASSERT_TRUE(m_id != NULL);
        }

        ~CmsisRtos2Mutex() {
            if (m_id) osMutexDelete(m_id);
        }

        void lock() {
            if (m_id) {
                // A wait-forever acquire fails only on misuse (osErrorISR from an
                // interrupt): carrying on would run the section unlocked
                const osStatus_t status = osMutexAcquire(m_id, osWaitForever);
                DMQ_ASSERT_TRUE(status == osOK);
                (void)status;
            }
        }

        // REQUIRED for std::unique_lock compatibility
        bool try_lock() {
            if (m_id) {
                return osMutexAcquire(m_id, 0) == osOK;
            }
            return false;
        }

        void unlock() {
            if (m_id) osMutexRelease(m_id);
        }

        CmsisRtos2Mutex(const CmsisRtos2Mutex&) = delete;
        CmsisRtos2Mutex& operator=(const CmsisRtos2Mutex&) = delete;

    private:
        osMutexId_t m_id = NULL;
    };

    // =========================================================================
    // CmsisRtos2RecursiveMutex (Recursive)
    // =========================================================================
    class CmsisRtos2RecursiveMutex {
    public:
        CmsisRtos2RecursiveMutex() {
            osMutexAttr_t attr = {};
            attr.attr_bits = osMutexRecursive | osMutexPrioInherit;
            m_id = osMutexNew(&attr);
            DMQ_ASSERT_TRUE(m_id != NULL);
        }

        ~CmsisRtos2RecursiveMutex() {
            if (m_id) osMutexDelete(m_id);
        }

        void lock() {
            if (m_id) {
                // A wait-forever acquire fails only on misuse (osErrorISR from an
                // interrupt): carrying on would run the section unlocked
                const osStatus_t status = osMutexAcquire(m_id, osWaitForever);
                DMQ_ASSERT_TRUE(status == osOK);
                (void)status;
            }
        }

        bool try_lock() {
            if (m_id) {
                return osMutexAcquire(m_id, 0) == osOK;
            }
            return false;
        }

        void unlock() {
            if (m_id) osMutexRelease(m_id);
        }

        CmsisRtos2RecursiveMutex(const CmsisRtos2RecursiveMutex&) = delete;
        CmsisRtos2RecursiveMutex& operator=(const CmsisRtos2RecursiveMutex&) = delete;

    private:
        osMutexId_t m_id = NULL;
    };
} // namespace dmq::os

#endif // CMSIS_RTOS2_MUTEX_H