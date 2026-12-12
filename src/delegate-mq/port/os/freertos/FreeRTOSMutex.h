#ifndef FREERTOS_MUTEX_H
#define FREERTOS_MUTEX_H

/// @file FreeRTOSMutex.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief dmq::Mutex and dmq::RecursiveMutex for FreeRTOS, over FreeRTOS mutexes (no heap with
/// configSUPPORT_STATIC_ALLOCATION).

#include "FreeRTOSHeaders.h"
#include "FreeRTOSTicks.h"

// With configSUPPORT_STATIC_ALLOCATION == 1 each mutex lives inside its
// object (xSemaphoreCreate[Recursive]MutexStatic()), so it takes no heap and
// works with configSUPPORT_DYNAMIC_ALLOCATION == 0. Otherwise it comes from
// the FreeRTOS heap.

namespace dmq::os {

    // =========================================================================
    // FreeRTOSMutex (Non-Recursive)
    // Matches std::mutex behavior
    // =========================================================================
    class FreeRTOSMutex {
    public:
        FreeRTOSMutex() {
#if (configSUPPORT_STATIC_ALLOCATION == 1)
            m_handle = xSemaphoreCreateMutexStatic(&m_buffer);
#else
            m_handle = xSemaphoreCreateMutex();
#endif
            DMQ_ASSERT_TRUE(m_handle);
        }

        ~FreeRTOSMutex() {
            if (m_handle) {
                vSemaphoreDelete(m_handle);
            }
        }

        void lock() {
            if (m_handle) {
                const BaseType_t ret = FreeRTOSWaitForever(
                    [this](TickType_t t) { return xSemaphoreTake(m_handle, t); });
                DMQ_ASSERT_TRUE(ret == pdTRUE);
                (void)ret;
            }
        }

        bool try_lock() {
            if (m_handle) {
                // Wait time of 0 ticks = non-blocking attempt
                return xSemaphoreTake(m_handle, 0) == pdTRUE;
            }
            return false;
        }

        void unlock() {
            if (m_handle) {
                xSemaphoreGive(m_handle);
            }
        }

        FreeRTOSMutex(const FreeRTOSMutex&) = delete;
        FreeRTOSMutex& operator=(const FreeRTOSMutex&) = delete;

    private:
        SemaphoreHandle_t m_handle = nullptr;
#if (configSUPPORT_STATIC_ALLOCATION == 1)
        StaticSemaphore_t m_buffer;     // the mutex itself: no heap
#endif
    };

    // =========================================================================
    // FreeRTOSRecursiveMutex (Recursive)
    // Matches std::recursive_mutex behavior
    // =========================================================================
    class FreeRTOSRecursiveMutex {
    public:
        FreeRTOSRecursiveMutex() {
            // Requires configUSE_RECURSIVE_MUTEXES == 1 in FreeRTOSConfig.h
#if (configSUPPORT_STATIC_ALLOCATION == 1)
            m_handle = xSemaphoreCreateRecursiveMutexStatic(&m_buffer);
#else
            m_handle = xSemaphoreCreateRecursiveMutex();
#endif
            DMQ_ASSERT_TRUE(m_handle);
        }

        ~FreeRTOSRecursiveMutex() {
            if (m_handle) {
                vSemaphoreDelete(m_handle);
            }
        }

        void lock() {
            if (m_handle) {
                const BaseType_t ret = FreeRTOSWaitForever(
                    [this](TickType_t t) { return xSemaphoreTakeRecursive(m_handle, t); });
                DMQ_ASSERT_TRUE(ret == pdTRUE);
                (void)ret;
            }
        }

        // Added try_lock (Required by std::unique_lock)
        bool try_lock() {
            if (m_handle) {
                // Wait time of 0 ticks = non-blocking attempt
                return xSemaphoreTakeRecursive(m_handle, 0) == pdTRUE;
            }
            return false;
        }

        void unlock() {
            if (m_handle) {
                xSemaphoreGiveRecursive(m_handle);
            }
        }

        FreeRTOSRecursiveMutex(const FreeRTOSRecursiveMutex&) = delete;
        FreeRTOSRecursiveMutex& operator=(const FreeRTOSRecursiveMutex&) = delete;

    private:
        SemaphoreHandle_t m_handle = nullptr;
#if (configSUPPORT_STATIC_ALLOCATION == 1)
        StaticSemaphore_t m_buffer;     // the mutex itself: no heap
#endif
    };

} // namespace dmq::os

#endif // FREERTOS_MUTEX_H