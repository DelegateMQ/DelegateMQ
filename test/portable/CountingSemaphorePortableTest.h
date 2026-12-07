#ifndef COUNTING_SEMAPHORE_PORTABLE_TEST_H
#define COUNTING_SEMAPHORE_PORTABLE_TEST_H

/// @file
/// @brief dmq::CountingSemaphore, and dmq::Semaphore still binary, on any port
/// with a semaphore (each RTOS's native one: FreeRTOS, ThreadX, Zephyr,
/// CMSIS-RTOS2, NuttX; the generic one on desktop). Run by
/// DelegateThreadsPortableTests.cpp on every OS port sample and by the desktop
/// unit tests. A failed check faults through DMQ_ASSERT_TRUE. Call from a
/// thread the port knows (an RTOS task).
///
/// - The count starts at initial, Wait() takes one, and an empty semaphore
///   times out.
/// - Signal() adds one up to max, then returns false and leaves it at max.
/// - dmq::Semaphore defaults to binary: a second Signal() returns false.
/// - A pool of 3 tokens: a fourth Wait() times out until another thread gives
///   one back.

#include "delegate-mq/DelegateMQ.h"
#include <chrono>
#include <cstdio>

#if defined(DMQ_HAS_SEMAPHORE)

namespace CountingSemaphorePortableTest {

using std::chrono::milliseconds;

inline dmq::CountingSemaphore* s_pool = nullptr;

inline void ReturnToken()
{
    dmq::ThisThread::sleep_for(milliseconds(50));
    DMQ_ASSERT_TRUE(s_pool->Signal());
}

/// @param concurrentThreads false: skip the part with a second thread (see
/// PortableTests::Options)
inline void Run(bool concurrentThreads = true)
{
    // 1. Initial count, Wait() takes one, empty times out
    {
        dmq::CountingSemaphore s(2, 3);
        DMQ_ASSERT_TRUE(s.Wait(dmq::Duration::zero()));
        DMQ_ASSERT_TRUE(s.Wait(dmq::Duration::zero()));
        DMQ_ASSERT_TRUE(!s.Wait(milliseconds(20)));
    }

    // 2. Signal() up to max, then false with the count unchanged
    {
        dmq::CountingSemaphore s(0, 3);
        DMQ_ASSERT_TRUE(s.Signal());
        DMQ_ASSERT_TRUE(s.Signal());
        DMQ_ASSERT_TRUE(s.Signal());
        DMQ_ASSERT_TRUE(!s.Signal());
        for (int i = 0; i < 3; i++)
            DMQ_ASSERT_TRUE(s.Wait(dmq::Duration::zero()));
        DMQ_ASSERT_TRUE(!s.Wait(dmq::Duration::zero()));
    }

    // 3. dmq::Semaphore is still binary by default
    {
        dmq::Semaphore s;
        DMQ_ASSERT_TRUE(!s.Wait(dmq::Duration::zero()));
        DMQ_ASSERT_TRUE(s.Signal());
        DMQ_ASSERT_TRUE(!s.Signal());       // already signaled
        DMQ_ASSERT_TRUE(s.Wait(dmq::Duration::zero()));
        DMQ_ASSERT_TRUE(!s.Wait(dmq::Duration::zero()));
    }

    // 4. A pool of 3: the fourth waits until another thread gives one back
    if (concurrentThreads) {
        dmq::CountingSemaphore pool(3, 3);
        s_pool = &pool;
        for (int i = 0; i < 3; i++)
            DMQ_ASSERT_TRUE(pool.Wait(dmq::Duration::zero()));
        DMQ_ASSERT_TRUE(!pool.Wait(milliseconds(20)));

        dmq::os::Thread worker("SemPoolWorker");
        worker.SetPriority(dmq::os::ThreadPriority::LOWEST);
        DMQ_ASSERT_TRUE(worker.CreateThread());
        dmq::MakeDelegate(&ReturnToken, worker)();
        DMQ_ASSERT_TRUE(pool.Wait(milliseconds(2000)));
        worker.ExitThread();
        s_pool = nullptr;
    }

    printf("CountingSemaphorePortableTest PASSED\n");
}

} // namespace CountingSemaphorePortableTest

#endif // DMQ_HAS_SEMAPHORE

#endif // COUNTING_SEMAPHORE_PORTABLE_TEST_H
