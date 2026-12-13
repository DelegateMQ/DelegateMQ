#ifndef NUTTX_DELEGATE_QUEUE_H
#define NUTTX_DELEGATE_QUEUE_H

/// @file NuttXDelegateQueue.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Thin RAII wrapper around a POSIX mqueue used by dmq::os::Thread
/// to carry pending ThreadMsg pointers, with priority support.
///
/// @details
/// Unlike Zephyr's k_msgq (strict FIFO, no native priority -- see
/// ZephyrDelegateQueue.h's two-k_msgq workaround), POSIX mq_send() takes a
/// msg_prio argument directly: a higher-priority message is dequeued ahead
/// of lower-priority ones already queued, FIFO within the same priority.
/// A single mqd_t therefore handles both dmq::Priority lanes, the same way
/// CmsisRtos2DelegateQueue.h uses osMessageQueuePut's native msg_prio --
/// no second queue needed here. This class owns no policy decisions of its
/// own (FullPolicy, timeout computation, and stats stay in Thread.cpp) --
/// it only knows how to move ThreadMsg* pointers through a named POSIX
/// message queue.
///
/// Each instance opens its own uniquely-named queue (process id + a
/// monotonic counter) since POSIX message queues live in a global,
/// filesystem-like namespace -- two dmq::os::Thread instances must never
/// collide on the same name. Destroy() closes and unlinks it.
///
/// A receive waits on a doorbell semaphore, not on the mqueue: Send() posts
/// it after each message, Receive() takes it before each one. POSIX
/// mq_timedreceive() takes a CLOCK_REALTIME deadline, so setting the wall
/// clock (an RTC sync, NTP) stretched the worker's timed wait and its
/// watchdog heartbeat stopped; sem_clockwait() on CLOCK_MONOTONIC doesn't.
/// One consumer (the thread, or DrainAndDelete() once it has stopped), so a
/// taken doorbell always has a message behind it. A timed Send() (a
/// FullPolicy::TIMEOUT dispatch on a full queue) still uses
/// mq_timedsend()'s CLOCK_REALTIME deadline: POSIX has no monotonic form.

#include "delegate-mq/port/os/common/ThreadMsg.h"
#include "delegate-mq/delegate/DelegateOpt.h"
#include <mqueue.h>
#include <fcntl.h>
#include <time.h>
#include <semaphore.h>
#include <errno.h>
#include <limits.h>
#include "NuttXSemWait.h"
#include <unistd.h>
#include <cstdio>
#include <cstring>
#include <atomic>

namespace dmq::os {

class NuttXDelegateQueue
{
public:
    /// Sentinel meaning "block forever" for Send()/Receive()'s timeout
    /// parameter -- dmq::Duration has no dedicated "infinite" value of its
    /// own, so this mirrors the K_FOREVER/osWaitForever sentinel every
    /// other dmq::os::Thread port already needs.
    static constexpr dmq::Duration WAIT_FOREVER = dmq::Duration::max();

    NuttXDelegateQueue() = default;
    ~NuttXDelegateQueue() { Destroy(); }

    NuttXDelegateQueue(const NuttXDelegateQueue&) = delete;
    NuttXDelegateQueue& operator=(const NuttXDelegateQueue&) = delete;

    /// Create the underlying queue with room for 'capacity' pointers.
    /// @return true on success, false if mq_open() failed.
    bool Create(size_t capacity)
    {
        if (m_mqd != INVALID_MQD)
            return true;

        static std::atomic<uint32_t> s_counter{0};
        std::snprintf(m_name, sizeof(m_name), "/dmq_q_%u_%u",
                      static_cast<unsigned>(getpid()),
                      static_cast<unsigned>(dmq::detail::LockedAdd<NuttXDelegateQueue>(s_counter, 1u)));

        // The doorbell counts the queued messages
        DMQ_ASSERT_TRUE(capacity <= static_cast<size_t>(SEM_VALUE_MAX));

        struct mq_attr attr;
        std::memset(&attr, 0, sizeof(attr));
        attr.mq_maxmsg = static_cast<long>(capacity);
        attr.mq_msgsize = static_cast<long>(sizeof(ThreadMsg*));

        m_mqd = mq_open(m_name, O_CREAT | O_RDWR, 0600, &attr);
        if (m_mqd == INVALID_MQD)
            return false;
        mq_unlink(m_name);
        if (sem_init(&m_doorbell, 0, 0) != 0) {
            mq_close(m_mqd);
            m_mqd = INVALID_MQD;
            return false;
        }
#if defined(CONFIG_PRIORITY_INHERITANCE)
        // A signaling semaphore (posted by senders, taken by the worker):
        // no priority inheritance, which would record the worker as a holder
        // on every message. NuttX 12's default already; older releases
        // defaulted to inheritance.
        sem_setprotocol(&m_doorbell, SEM_PRIO_NONE);
#endif
        return true;
    }

    bool IsCreated() const { return m_mqd != INVALID_MQD; }

    /// Send a message pointer. 'highPriority' is passed as mq_send()'s
    /// native msg_prio argument -- a higher-priority message is delivered
    /// ahead of lower-priority ones already queued, no second queue needed.
    /// 'timeout' is Duration::zero() for non-blocking, WAIT_FOREVER to block
    /// forever, or a finite duration for a bounded wait.
    /// @return true if the message was enqueued.
    bool Send(ThreadMsg* msg, bool highPriority, dmq::Duration timeout)
    {
        unsigned prio = highPriority ? 1u : 0u;
        const char* data = reinterpret_cast<const char*>(&msg);

        int r;
        if (timeout == WAIT_FOREVER) {
            // A signal (EINTR) ends the wait without sending: send again
            while ((r = mq_send(m_mqd, data, sizeof(msg), prio)) != 0 && errno == EINTR) {
            }
        } else {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            AddDuration(ts, timeout);
            while ((r = mq_timedsend(m_mqd, data, sizeof(msg), prio, &ts)) != 0 && errno == EINTR) {
            }
        }
        if (r != 0)
            return false;
        // Ring after the message is in: a taken doorbell has one behind it.
        // Can't fail on a valid semaphore short of an overflow, which
        // Create()'s capacity check rules out.
        { const int rung = sem_post(&m_doorbell); DMQ_ASSERT_TRUE(rung == 0); (void)rung; }
        return true;
    }

    /// Receive a message pointer, blocking up to 'timeout'. The
    /// high-priority lane is always delivered first since it is the
    /// kernel's own mqueue ordering, not something this wrapper implements.
    /// @return the message, or nullptr on timeout.
    ThreadMsg* Receive(dmq::Duration timeout)
    {
        // Wait for the doorbell on CLOCK_MONOTONIC, resuming after a signal
        // (see the file comment)
        const bool rung = (timeout == WAIT_FOREVER)
            ? detail::NuttXSemWait(&m_doorbell)
            : detail::NuttXSemWaitFor(&m_doorbell, timeout) == 0;
        if (!rung)
            return nullptr;

        // A message is waiting, so this doesn't block
        char buf[sizeof(ThreadMsg*)];
        unsigned prio = 0;
        ssize_t n;
        while ((n = mq_receive(m_mqd, buf, sizeof(buf), &prio)) < 0 && errno == EINTR) {
        }
        // Failing here would lose a message a sender may be waiting on
        const bool received = (n == static_cast<ssize_t>(sizeof(ThreadMsg*)));
        DMQ_ASSERT_TRUE(received);
        ThreadMsg* msg = nullptr;
        if (received)
            std::memcpy(&msg, buf, sizeof(msg));
        return msg;
    }

    /// Current number of messages waiting in the queue.
    size_t Size() const
    {
        if (m_mqd == INVALID_MQD)
            return 0;
        struct mq_attr attr;
        if (mq_getattr(m_mqd, &attr) == 0)
            return static_cast<size_t>(attr.mq_curmsgs);
        return 0;
    }

    /// Remove and delete every pending message without blocking. Used during
    /// shutdown once the owning thread has stopped consuming the queue.
    /// Each message is canceled first (CancelThreadMsg()), releasing a sender
    /// blocked waiting on it.
    /// @return how many delegate messages were discarded
    size_t DrainAndDelete()
    {
        size_t discarded = 0;
        while (true) {
            ThreadMsg* msg = Receive(dmq::Duration::zero());
            if (!msg)
                break;
            if (CancelThreadMsg(*msg))  // Release a sender blocked on it
                ++discarded;
            delete msg;
        }
        return discarded;
    }

    void Destroy()
    {
        if (m_mqd != INVALID_MQD) {
            mq_close(m_mqd);
            mq_unlink(m_name);
            sem_destroy(&m_doorbell);
            m_mqd = INVALID_MQD;
        }
    }

private:
    static constexpr mqd_t INVALID_MQD = static_cast<mqd_t>(-1);

    /// Add 'timeout' to 'ts' in place: rounded up, nothing for a
    /// non-positive (immediate) wait. Capped at NUTTX_MAX_WAIT_STEP_NS
    /// (1000 s), the longest single wait NuttX's 32-bit tick conversion takes
    /// safely: a longer FullPolicy::TIMEOUT dispatch timeout waits that long.
    static void AddDuration(struct timespec& ts, dmq::Duration timeout)
    {
        if (timeout > std::chrono::nanoseconds(detail::NUTTX_MAX_WAIT_STEP_NS))
            timeout = std::chrono::duration_cast<dmq::Duration>(std::chrono::nanoseconds(detail::NUTTX_MAX_WAIT_STEP_NS));
        detail::NuttXAddToDeadline(ts, timeout);
    }

    mqd_t m_mqd = INVALID_MQD;
    sem_t m_doorbell;               // One count per message queued (valid while m_mqd is)
    char m_name[32] = {0};
};

} // namespace dmq::os

#endif // NUTTX_DELEGATE_QUEUE_H
