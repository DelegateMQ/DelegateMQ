#ifndef DMQ_DELEGATE_SEMAPHORE_H
#define DMQ_DELEGATE_SEMAPHORE_H

/// @file
/// @brief Delegate library semaphore wrapper class.
///
/// dmq::Semaphore is available (DMQ_HAS_SEMAPHORE) on every port except
/// bare metal. On stdlib/Win32/Qt/POSIX (DMQ_HAS_CV -- a real
/// dmq::ConditionVariable) it's the generic class defined below, built from
/// dmq::ConditionVariable + dmq::Mutex. On every RTOS port (FreeRTOS,
/// ThreadX, Zephyr, CMSIS-RTOS2, NuttX) DelegateOpt.h resolves dmq::Semaphore
/// to a port-native implementation instead (FreeRTOSSemaphore,
/// ThreadXSemaphore, ZephyrSemaphore, CmsisRtos2Semaphore, NuttXSemaphore) --
/// nothing more to define here for those. FreeRTOS and ThreadX also have a
/// ConditionVariable, so they mark their native semaphore with
/// DMQ_HAS_NATIVE_SEMAPHORE.

#include "DelegateOpt.h"
#include <cstdint>

#ifdef DMQ_HAS_SEMAPHORE

// Fix compiler error on Windows
#undef max

#if defined(DMQ_HAS_CV) && !defined(DMQ_HAS_NATIVE_SEMAPHORE)

namespace dmq {

/// @brief A semaphore: binary by default, counting with a larger max.
class Semaphore
{
public:
	/// @param initial count to start with
	/// @param max highest count; 1 (the default) is a binary semaphore
	explicit Semaphore(uint32_t initial = 0, uint32_t max = 1) : m_count(initial), m_max(max)
	{
		DMQ_ASSERT_TRUE(max >= 1 && initial <= max);
	}
	~Semaphore() = default;

	/// Wait for the count to be above 0, then take one.
	/// @param[in] timeout - how long to wait; Duration::max() waits forever
	/// @return true if one was taken, false on timeout.
	bool Wait(Duration timeout)
	{
        dmq::UniqueLock<dmq::Mutex> lk(m_lock);
        if (timeout == Duration::max())
            m_sema.wait(lk, [this] { return m_count > 0; });
        else if (!m_sema.wait_for(lk, timeout, [this] { return m_count > 0; }))
            return false; // Timeout occurred
        m_count--;
        return true;
	}

	/// Add one to the count, waking a waiter.
	/// @return false if the count was already at max (unchanged): on a
	/// binary semaphore, already signaled.
    bool Signal()
    {
        // Notify while holding the lock: once it is released, a waiter can take
        // the count, return and destroy this semaphore (a one-shot semaphore on
        // the waiter's stack), and a notify after that would touch freed memory
        dmq::UniqueLock<dmq::Mutex> lk(m_lock);
        if (m_count >= m_max)
            return false;
        m_count++;
        m_sema.notify_one();
        return true;
    }

private:
	// Prevent copying objects
	Semaphore(const Semaphore&) = delete;
	Semaphore& operator=(const Semaphore&) = delete;

	dmq::ConditionVariable m_sema;
	dmq::Mutex m_lock;
	uint32_t m_count;
	const uint32_t m_max;
};

}

#endif // DMQ_HAS_CV && !DMQ_HAS_NATIVE_SEMAPHORE

namespace dmq {

/// @brief A counting semaphore: dmq::Semaphore constructed with a count and a
/// max, on every port that has a semaphore (the port's native one on an RTOS).
/// Wait() takes one, Signal() gives one back and returns false at max.
/// @code
/// dmq::CountingSemaphore buffers(4, 4);     // 4 DMA buffers, all free
/// buffers.Wait(dmq::Duration::max());        // take one
/// buffers.Signal();                          // give it back (ISR-safe on the RTOS ports)
/// @endcode
/// Both arguments are required, so `CountingSemaphore s(4)` (a max of 1 by
/// default, then a fault for initial > max) doesn't compile.
class CountingSemaphore : private Semaphore
{
public:
    /// @param initial count to start with (at most max)
    /// @param max highest count
    CountingSemaphore(uint32_t initial, uint32_t max) : Semaphore(initial, max) {}

    using Semaphore::Wait;
    using Semaphore::Signal;
};

}

#endif // DMQ_HAS_SEMAPHORE

#endif
