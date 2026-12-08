#ifndef NUTTX_MUTEX_H
#define NUTTX_MUTEX_H

/// @file NuttXMutex.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief dmq::Mutex / dmq::RecursiveMutex backing for NuttX, using its
/// native POSIX pthread_mutex_t directly (NuttX implements the real POSIX
/// threading API, unlike FreeRTOS/ThreadX/Zephyr/CMSIS-RTOS2, which each
/// need a bespoke kernel-object wrapper here).

#include <pthread.h>

namespace dmq::os {

    // =========================================================================
    // NuttXMutex (Non-Recursive)
    // =========================================================================
    class NuttXMutex {
    public:
        NuttXMutex() {
            const int err = pthread_mutex_init(&m_mutex, nullptr);
            DMQ_ASSERT_TRUE(err == 0);
            (void)err;
        }

        ~NuttXMutex() {
            pthread_mutex_destroy(&m_mutex);
        }

        void lock() {
            // Fails only on misuse (EDEADLK relocking a non-recursive mutex,
            // EINVAL): carrying on would run the section unlocked
            const int err = pthread_mutex_lock(&m_mutex);
            DMQ_ASSERT_TRUE(err == 0);
            (void)err;
        }

        // REQUIRED for std::unique_lock compatibility
        bool try_lock() {
            return pthread_mutex_trylock(&m_mutex) == 0;
        }

        void unlock() {
            pthread_mutex_unlock(&m_mutex);
        }

        NuttXMutex(const NuttXMutex&) = delete;
        NuttXMutex& operator=(const NuttXMutex&) = delete;

    private:
        pthread_mutex_t m_mutex;
    };

    // =========================================================================
    // NuttXRecursiveMutex (Recursive)
    // =========================================================================
    class NuttXRecursiveMutex {
    public:
        NuttXRecursiveMutex() {
            pthread_mutexattr_t attr;
            const int attrErr = pthread_mutexattr_init(&attr);
            DMQ_ASSERT_TRUE(attrErr == 0);
            // Unchecked, a refused type would leave a non-recursive mutex that
            // deadlocks on the first nested lock
            const int typeErr = pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
            DMQ_ASSERT_TRUE(typeErr == 0);
            const int err = pthread_mutex_init(&m_mutex, &attr);
            (void)pthread_mutexattr_destroy(&attr);   // attr is no longer needed; nothing to report
            DMQ_ASSERT_TRUE(err == 0);
            (void)attrErr;
            (void)typeErr;
            (void)err;
        }

        ~NuttXRecursiveMutex() {
            pthread_mutex_destroy(&m_mutex);
        }

        void lock() {
            // Fails only on misuse (EDEADLK relocking a non-recursive mutex,
            // EINVAL): carrying on would run the section unlocked
            const int err = pthread_mutex_lock(&m_mutex);
            DMQ_ASSERT_TRUE(err == 0);
            (void)err;
        }

        bool try_lock() {
            return pthread_mutex_trylock(&m_mutex) == 0;
        }

        void unlock() {
            pthread_mutex_unlock(&m_mutex);
        }

        NuttXRecursiveMutex(const NuttXRecursiveMutex&) = delete;
        NuttXRecursiveMutex& operator=(const NuttXRecursiveMutex&) = delete;

    private:
        pthread_mutex_t m_mutex;
    };

} // namespace dmq::os

#endif // NUTTX_MUTEX_H
