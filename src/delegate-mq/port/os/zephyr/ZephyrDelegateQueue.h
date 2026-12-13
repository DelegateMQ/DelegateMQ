#ifndef ZEPHYR_DELEGATE_QUEUE_H
#define ZEPHYR_DELEGATE_QUEUE_H

/// @file ZephyrDelegateQueue.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Thin RAII wrapper around a pair of Zephyr k_msgq primitives used by
/// dmq::os::Thread to carry pending ThreadMsg pointers, with priority support.
///
/// @details
/// Zephyr's k_msgq has no native "send to front" / priority-put primitive
/// (unlike FreeRTOS's xQueueSendToFront, ThreadX's tx_queue_front_send, or
/// CMSIS-RTOS2's osMessageQueuePut msg_prio argument) -- a single k_msgq is
/// strict FIFO, which previously meant dmq::Priority::URGENT was silently
/// treated as NORMAL on this port. To give URGENT the same "jumps the FIFO"
/// semantics here as on every other RTOS port, this wrapper keeps two
/// independent k_msgq instances (mirroring the desktop stdlib/win32/qt ports'
/// two-deque model) and Receive() always drains the high-priority queue
/// first.
///
/// 'capacity' is the total across both lanes, as on every other port: a
/// k_sem holds the free slots (initial count 'capacity'). Send() takes a slot
/// first, with the caller's wait, then puts to its lane with K_NO_WAIT;
/// Receive() and DrainAndDelete() give the slot back. Each lane still gets a
/// 'capacity'-sized buffer (either lane may hold every message), doubling
/// lane memory relative to a single-k_msgq design, and Receive() uses k_poll() to
/// block efficiently on whichever queue gets data first, rather than a
/// single native blocking receive. This class owns no policy decisions of
/// its own (FullPolicy, timeout computation, and stats stay in Thread.cpp)
/// -- it only knows how to move ThreadMsg* pointers through the two queues.

#include <zephyr/kernel.h>
#include "delegate-mq/port/os/common/ThreadMsg.h"
#include <memory>
#include <cstring>
#include <cstdint>

namespace dmq::os {

class ZephyrDelegateQueue
{
public:
    ZephyrDelegateQueue()
    {
        memset(&m_highMsgq, 0, sizeof(m_highMsgq));
        memset(&m_normalMsgq, 0, sizeof(m_normalMsgq));
        memset(&m_space, 0, sizeof(m_space));
    }
    ~ZephyrDelegateQueue() { Destroy(); }

    ZephyrDelegateQueue(const ZephyrDelegateQueue&) = delete;
    ZephyrDelegateQueue& operator=(const ZephyrDelegateQueue&) = delete;

    /// Bytes of lane storage SetStorage() needs for 'capacity' messages per lane
    static constexpr size_t MemSize(size_t capacity) { return 2 * capacity * sizeof(ThreadMsg*); }

    /// Use 'storage' (at least MemSize(capacity) bytes, pointer aligned,
    /// outliving this object) for both lanes instead of the heap. Call before
    /// Create(); nullptr goes back to the heap.
    void SetStorage(void* storage, size_t bytes)
    {
        DMQ_ASSERT_TRUE(!m_created);
        DMQ_ASSERT_TRUE(reinterpret_cast<uintptr_t>(storage) % alignof(void*) == 0);
        m_storage = static_cast<char*>(storage);
        m_storageBytes = (storage != nullptr) ? bytes : 0;
    }

    /// Create both queues, each sized to hold up to 'capacity' pointers.
    /// @return true on success, false if either buffer allocation failed.
    bool Create(size_t capacity)
    {
        if (m_created)
            return true;

        size_t bufBytes = MSG_SIZE * capacity;

        char* highBuf = nullptr;
        char* normalBuf = nullptr;
        if (m_storage != nullptr) {
            // SetStorage(): the application's buffer, split between the lanes
            DMQ_ASSERT_TRUE(m_storageBytes >= MemSize(capacity));
            highBuf = m_storage;
            normalBuf = m_storage + bufBytes;
        } else {
            highBuf = static_cast<char*>(k_aligned_alloc(sizeof(void*), bufBytes));
            if (!highBuf)
                return false;
            m_highBuffer.reset(highBuf);
            normalBuf = static_cast<char*>(k_aligned_alloc(sizeof(void*), bufBytes));
            if (!normalBuf) {
                m_highBuffer.reset();
                return false;
            }
            m_normalBuffer.reset(normalBuf);
        }
        k_msgq_init(&m_highMsgq, highBuf, MSG_SIZE, capacity);
        k_msgq_init(&m_normalMsgq, normalBuf, MSG_SIZE, capacity);

        // Free slots, both lanes together. Fails only on bad arguments.
        const int err = k_sem_init(&m_space, static_cast<unsigned int>(capacity), static_cast<unsigned int>(capacity));
        DMQ_ASSERT_TRUE(err == 0);
        (void)err;

        m_created = true;
        return true;
    }

    bool IsCreated() const { return m_created; }

    /// Send a message. 'highPriority' routes to the high-priority queue,
    /// which Receive() always drains first; otherwise the normal queue.
    /// 'waitOption' is K_NO_WAIT for non-blocking, K_FOREVER to block
    /// forever, or a finite k_timeout_t for a bounded wait, for a free slot
    /// (the capacity is the total of both lanes). With a slot taken, the lane
    /// put can't fail: each lane holds 'capacity'.
    /// @return true if the message was enqueued, false if no slot freed in time.
    bool Send(ThreadMsg* msg, bool highPriority, k_timeout_t waitOption)
    {
        if (k_sem_take(&m_space, waitOption) != 0)
            return false;
        struct k_msgq* q = highPriority ? &m_highMsgq : &m_normalMsgq;
        const int err = k_msgq_put(q, &msg, K_NO_WAIT);
        DMQ_ASSERT_TRUE(err == 0);   // a slot was free, so the lane had room
        (void)err;
        return true;
    }

    /// Receive a message pointer, blocking up to 'waitOption'. The
    /// high-priority queue is always checked -- and drained -- first, so a
    /// pending URGENT message is returned even if NORMAL messages arrived
    /// earlier. Uses k_poll() to block efficiently on both queues at once
    /// rather than polling in a loop.
    /// @return the message, or nullptr on timeout.
    ThreadMsg* Receive(k_timeout_t waitOption)
    {
        ThreadMsg* msg = nullptr;

        // Fast path: don't pay for k_poll() if something is already pending.
        if (TryGet(msg))
            return msg;

        if (K_TIMEOUT_EQ(waitOption, K_NO_WAIT))
            return nullptr;

        struct k_poll_event events[2];
        k_poll_event_init(&events[0], K_POLL_TYPE_MSGQ_DATA_AVAILABLE, K_POLL_MODE_NOTIFY_ONLY, &m_highMsgq);
        k_poll_event_init(&events[1], K_POLL_TYPE_MSGQ_DATA_AVAILABLE, K_POLL_MODE_NOTIFY_ONLY, &m_normalMsgq);

        if (k_poll(events, 2, waitOption) != 0)
            return nullptr; // timed out waiting for either queue

        // k_poll only signals readiness; re-check high first so an URGENT
        // message still jumps the FIFO even if NORMAL became ready too.
        if (TryGet(msg))
            return msg;
        return nullptr;
    }

    /// Combined number of messages waiting across both queues.
    size_t Size()
    {
        if (!m_created)
            return 0;
        return static_cast<size_t>(k_msgq_num_used_get(&m_highMsgq))
             + static_cast<size_t>(k_msgq_num_used_get(&m_normalMsgq));
    }

    /// Remove and delete every pending message in both queues without
    /// blocking. Used during shutdown once the owning thread has stopped
    /// consuming the queues.
    /// Each message is canceled first (CancelThreadMsg()), releasing a sender
    /// blocked waiting on it.
    /// @return how many delegate messages were discarded
    size_t DrainAndDelete()
    {
        size_t discarded = 0;
        ThreadMsg* msg = nullptr;
        // Each slot freed (TryGet()) lets a sender blocked on a full queue
        // finish (see DispatchGate::DrainIdle())
        while (TryGet(msg)) {
            if (CancelThreadMsg(*msg))  // Release a sender blocked on it
                ++discarded;
            delete msg;
        }
        return discarded;
    }

    void Destroy()
    {
        m_highBuffer.reset();
        m_normalBuffer.reset();
        m_created = false;
    }

private:
    /// Take a message without waiting, URGENT lane first, and free its slot
    bool TryGet(ThreadMsg*& msg)
    {
        if (k_msgq_get(&m_highMsgq, &msg, K_NO_WAIT) != 0 &&
            k_msgq_get(&m_normalMsgq, &msg, K_NO_WAIT) != 0)
            return false;
        k_sem_give(&m_space);
        return true;
    }

    using ZephyrDeleter = void(*)(void*);

    static const size_t MSG_SIZE = sizeof(ThreadMsg*);

    struct k_msgq m_highMsgq;
    struct k_msgq m_normalMsgq;
    struct k_sem m_space;   // free slots, both lanes together

    // Dynamically allocated queue buffers, freed via k_free.
    std::unique_ptr<char, ZephyrDeleter> m_highBuffer{nullptr, k_free};
    std::unique_ptr<char, ZephyrDeleter> m_normalBuffer{nullptr, k_free};

    bool m_created = false;
    char* m_storage = nullptr;        // SetStorage(): the application's buffer, or nullptr
    size_t m_storageBytes = 0;
};

} // namespace dmq::os

#endif // ZEPHYR_DELEGATE_QUEUE_H
