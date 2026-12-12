#ifndef ZEPHYR_MUTEX_H
#define ZEPHYR_MUTEX_H

/// @file ZephyrMutex.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief dmq::Mutex and dmq::RecursiveMutex for Zephyr, over k_mutex.
/// k_mutex is always recursive, so dmq::Mutex is too on this port, unlike on
/// FreeRTOS, CMSIS-RTOS2 (except on Zephyr), NuttX and desktop: don't rely on it.

#include <zephyr/kernel.h>

namespace dmq::os {

    // =========================================================================
    // ZephyrMutex
    // Wraps k_mutex. 
    // =========================================================================
    class ZephyrMutex {
    public:
        ZephyrMutex() {
            const int err = k_mutex_init(&m_mutex);
            DMQ_ASSERT_TRUE(err == 0);
            (void)err;
        }

        ~ZephyrMutex() { }

        void lock() {
            // A K_FOREVER lock fails only on misuse (from an ISR): carrying on
            // would run the section unlocked
            const int err = k_mutex_lock(&m_mutex, K_FOREVER);
            DMQ_ASSERT_TRUE(err == 0);
            (void)err;
        }

        // REQUIRED for std::unique_lock compatibility
        bool try_lock() {
            return k_mutex_lock(&m_mutex, K_NO_WAIT) == 0;
        }

        void unlock() {
            k_mutex_unlock(&m_mutex);
        }

        ZephyrMutex(const ZephyrMutex&) = delete;
        ZephyrMutex& operator=(const ZephyrMutex&) = delete;

    private:
        struct k_mutex m_mutex;
    };

    using ZephyrRecursiveMutex = ZephyrMutex;
} // namespace dmq::os

#endif // ZEPHYR_MUTEX_H