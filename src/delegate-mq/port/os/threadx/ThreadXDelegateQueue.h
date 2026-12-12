#ifndef THREADX_DELEGATE_QUEUE_H
#define THREADX_DELEGATE_QUEUE_H

/// @file ThreadXDelegateQueue.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Thin RAII wrapper around a pair of ThreadX TX_QUEUE primitives used
/// by dmq::os::Thread to carry pending ThreadMsg pointers, with priority
/// support. See the Priority enum in delegate/DelegateMsg.h for the
/// cross-port ordering contract this class must uphold.
///
/// @details
/// *** DO NOT "SIMPLIFY" THIS BACK TO ONE QUEUE + tx_queue_front_send() ***
/// An earlier version of this class used a single TX_QUEUE and called
/// tx_queue_front_send() for URGENT priority messages. That is WRONG: sending
/// to the front of a single queue makes URGENT messages a LIFO stack relative
/// to each other, not a FIFO lane. Concretely, starting from [Normal1]:
///   1. URGENT-A sent to front  -> [URGENT-A, Normal1]
///   2. URGENT-B sent to front  -> [URGENT-B, URGENT-A, Normal1]
/// The consumer then dequeues URGENT-B before URGENT-A, even though A arrived
/// first -- exactly backwards. See DelegateMsg.h's Priority comment for the
/// required contract (URGENT jumps ahead of NORMAL, but FIFO is preserved
/// within each priority).
///
/// The fix: two independent TX_QUEUE instances, one per priority lane, each
/// always pushed to the BACK (tx_queue_send, never tx_queue_front_send).
/// ThreadX gives no way to block on "either of two queues has data" the way
/// a std::condition_variable can wait on an arbitrary predicate, so a
/// TX_SEMAPHORE counting semaphore is used as a shared "doorbell": every
/// successful Send() (to either lane) puts the semaphore once; Receive()
/// gets the semaphore (the single blocking wait) and then does a
/// non-blocking pop, checking the URGENT lane first so it still drains ahead
/// of NORMAL. This mirrors StdlibThread's two-std::deque + one-
/// condition_variable design and ZephyrDelegateQueue's two-k_msgq + k_poll
/// design -- same shape, RTOS-native primitives.
///
/// 'capacity' is the total across both lanes, as on every other port: a
/// second counting semaphore holds the free slots (initial count 'capacity').
/// Send() gets a slot first, with the caller's wait, then pushes to its lane
/// with TX_NO_WAIT; Receive() and DrainAndDelete() put the slot back. Each
/// lane is still sized to the full 'capacity' (either lane may hold every
/// message), but the combined depth never exceeds it. ThreadX semaphores have
/// no max count, so a put() fails only on ULONG overflow.
///
/// Isolates the native tx_queue_create/tx_queue_send/tx_queue_receive/
/// tx_queue_delete/tx_semaphore_create/tx_semaphore_put/tx_semaphore_get
/// calls (and the ULONG-word buffer sizing they require) behind a small type
/// so Thread.cpp's DispatchDelegate()/Run() read as policy and dispatch
/// logic, not ThreadX API plumbing. This class owns no policy decisions of
/// its own (FullPolicy, timeout computation, and stats stay in Thread.cpp)
/// -- it only knows how to move ThreadMsg* pointers through two
/// fixed-capacity ThreadX queues in priority order.

#include <tx_api.h>
#include "delegate-mq/port/os/common/ThreadMsg.h"
#include <memory>
#include <new>
#include <cstring>
#include <cstdint>

namespace dmq::os {

class ThreadXDelegateQueue
{
public:
    ThreadXDelegateQueue()
    {
        memset(&m_highQueue, 0, sizeof(m_highQueue));
        memset(&m_normalQueue, 0, sizeof(m_normalQueue));
        memset(&m_countSem, 0, sizeof(m_countSem));
        memset(&m_spaceSem, 0, sizeof(m_spaceSem));
    }
    ~ThreadXDelegateQueue() { Destroy(); }

    ThreadXDelegateQueue(const ThreadXDelegateQueue&) = delete;
    ThreadXDelegateQueue& operator=(const ThreadXDelegateQueue&) = delete;

    /// ULONGs one message (a ThreadMsg*) takes in a ThreadX queue
    static constexpr UINT MSG_SIZE_WORDS = static_cast<UINT>((sizeof(ThreadMsg*) + sizeof(ULONG) - 1) / sizeof(ULONG));

    /// Bytes of lane storage SetStorage() needs for 'capacity' messages per lane
    static constexpr size_t MemSize(size_t capacity) { return 2 * capacity * MSG_SIZE_WORDS * sizeof(ULONG); }

    /// Use 'storage' (at least MemSize(capacity) bytes, ULONG aligned, outliving
    /// this object) for both lanes instead of the heap. Call before Create();
    /// nullptr goes back to the heap.
    void SetStorage(void* storage, size_t bytes)
    {
        DMQ_ASSERT_TRUE(!IsCreated());
        DMQ_ASSERT_TRUE(reinterpret_cast<uintptr_t>(storage) % alignof(ULONG) == 0);
        m_storage = static_cast<ULONG*>(storage);
        m_storageBytes = (storage != nullptr) ? bytes : 0;
    }

    /// Create the underlying URGENT and NORMAL queues, each with room for
    /// 'capacity' pointers, the counting semaphore doorbell (initial count 0)
    /// and the free-slot semaphore (initial count 'capacity', both lanes
    /// together).
    /// @param capacity The number of messages each queue holds.
    /// @param name Queue/semaphore name; ThreadX stores this pointer, not a
    ///   copy, so it must outlive the queue (callers pass THREAD_NAME.c_str(),
    ///   which lives as long as the owning Thread). The same name is shared
    ///   across both queues and the semaphore -- ThreadX names are purely
    ///   informational for kernel-aware debuggers and need not be unique.
    /// @return true on success, false if any buffer allocation or ThreadX
    ///   create call failed.
    bool Create(size_t capacity, const char* name)
    {
        if (IsCreated())
            return true;

        // ThreadX queues store "words" (ULONGs). We're passing a pointer
        // (ThreadMsg*), so round up to enough words to hold one.
        const UINT msgSizeWords = MSG_SIZE_WORDS;
        const ULONG queueMemSizeWords = static_cast<ULONG>(capacity) * msgSizeWords;

        // On any failure below, Destroy() deletes whatever was already created
        // and frees the buffers, so a later Create() never re-creates a live
        // queue or frees memory a live queue still uses.
        ULONG* highMem = nullptr;
        ULONG* normalMem = nullptr;
        if (m_storage != nullptr) {
            // SetStorage(): the application's buffer, split between the lanes
            DMQ_ASSERT_TRUE(m_storageBytes >= MemSize(capacity));
            highMem = m_storage;
            normalMem = m_storage + queueMemSizeWords;
        } else {
            // Queue buffers use new (std::nothrow) for the same reason as the
            // thread stack (see ThreadXThread::CreateThread()): ThreadX needs
            // caller-supplied memory, and multi-KB buffers don't belong in the
            // fixed-block allocator.
            m_highQueueMemory.reset(new (std::nothrow) ULONG[queueMemSizeWords]);
            m_normalQueueMemory.reset(new (std::nothrow) ULONG[queueMemSizeWords]);
            if (!m_highQueueMemory || !m_normalQueueMemory) {
                Destroy();
                return false;
            }
            highMem = m_highQueueMemory.get();
            normalMem = m_normalQueueMemory.get();
        }

        UINT ret = tx_queue_create(&m_highQueue,
                                    const_cast<CHAR*>(name),
                                    msgSizeWords,
                                    highMem,
                                    queueMemSizeWords * sizeof(ULONG));
        if (ret != TX_SUCCESS) {
            Destroy();
            return false;
        }

        ret = tx_queue_create(&m_normalQueue,
                               const_cast<CHAR*>(name),
                               msgSizeWords,
                               normalMem,
                               queueMemSizeWords * sizeof(ULONG));
        if (ret != TX_SUCCESS) {
            Destroy();
            return false;
        }

        ret = tx_semaphore_create(&m_countSem, const_cast<CHAR*>(name), 0);
        if (ret != TX_SUCCESS) {
            Destroy();
            return false;
        }

        ret = tx_semaphore_create(&m_spaceSem, const_cast<CHAR*>(name), static_cast<ULONG>(capacity));
        if (ret != TX_SUCCESS) {
            Destroy();
            return false;
        }
        return true;
    }

    bool IsCreated() const
    {
        return m_highQueue.tx_queue_id != 0 && m_normalQueue.tx_queue_id != 0 &&
               m_countSem.tx_semaphore_id != 0 && m_spaceSem.tx_semaphore_id != 0;
    }

    /// Send a message pointer. 'highPriority' routes to the URGENT lane, which
    /// Receive() always drains first; otherwise the NORMAL lane. Both lanes
    /// are always pushed to the BACK -- see the file-level comment for why
    /// "send to front" must never be reintroduced here. 'waitOption' is
    /// TX_NO_WAIT for non-blocking, TX_WAIT_FOREVER to block forever, or a
    /// finite tick count for a bounded wait, for a free slot (the capacity is
    /// the total of both lanes). With a slot taken, the lane push can't fail:
    /// each lane holds 'capacity'. Putting the doorbell never blocks.
    /// @return true if the message was enqueued, false if no slot freed in time.
    bool Send(ThreadMsg* msg, bool highPriority, ULONG waitOption)
    {
        if (tx_semaphore_get(&m_spaceSem, waitOption) != TX_SUCCESS)
            return false;
        TX_QUEUE* q = highPriority ? &m_highQueue : &m_normalQueue;
        const UINT sent = tx_queue_send(q, &msg, TX_NO_WAIT);
        DMQ_ASSERT_TRUE(sent == TX_SUCCESS);   // a slot was free, so the lane had room
        (void)sent;
        (void)tx_semaphore_put(&m_countSem);   // fails only on ULONG overflow
        return true;
    }

    /// Receive a message pointer, blocking up to 'waitOption'. The URGENT lane
    /// is always checked -- and drained -- first, so a pending URGENT message
    /// is returned even if NORMAL messages arrived earlier. Blocks on the
    /// doorbell semaphore (the single native wait), then does a
    /// non-blocking pop from whichever lane has data; the semaphore count
    /// guarantees at least one lane is non-empty once the get succeeds.
    /// @return the message, or nullptr on timeout.
    ThreadMsg* Receive(ULONG waitOption)
    {
        if (tx_semaphore_get(&m_countSem, waitOption) != TX_SUCCESS)
            return nullptr; // timed out waiting for either lane

        ThreadMsg* msg = nullptr;
        if (tx_queue_receive(&m_highQueue, &msg, TX_NO_WAIT) == TX_SUCCESS ||
            tx_queue_receive(&m_normalQueue, &msg, TX_NO_WAIT) == TX_SUCCESS) {
            (void)tx_semaphore_put(&m_spaceSem);   // its slot is free again
            return msg;
        }
        return nullptr;   // a stale doorbell count after a drain at exit
    }

    /// Combined number of messages waiting across both lanes.
    size_t Size()
    {
        if (m_highQueue.tx_queue_id == 0 || m_normalQueue.tx_queue_id == 0)
            return 0;

        ULONG enqueued = 0;
        ULONG available = 0;
        TX_THREAD* suspension_list = nullptr;
        ULONG suspension_count = 0;
        TX_QUEUE* next_queue = nullptr;
        size_t total = 0;

        if (tx_queue_info_get(&m_highQueue, nullptr, &enqueued, &available,
                               &suspension_list, &suspension_count, &next_queue) == TX_SUCCESS) {
            total += static_cast<size_t>(enqueued);
        }
        if (tx_queue_info_get(&m_normalQueue, nullptr, &enqueued, &available,
                               &suspension_list, &suspension_count, &next_queue) == TX_SUCCESS) {
            total += static_cast<size_t>(enqueued);
        }
        return total;
    }

    /// Remove and delete every pending message in both lanes without
    /// blocking. Used during shutdown once the owning thread has stopped
    /// consuming the queues.
    /// Each message is canceled first (CancelThreadMsg()), releasing a sender
    /// blocked waiting on it.
    /// @return how many delegate messages were discarded
    size_t DrainAndDelete()
    {
        size_t discarded = 0;
        ThreadMsg* msg = nullptr;
        // Each slot freed lets a sender blocked on a full queue finish (see
        // DispatchGate::DrainIdle())
        while (tx_queue_receive(&m_highQueue, &msg, TX_NO_WAIT) == TX_SUCCESS) {
            (void)tx_semaphore_put(&m_spaceSem);
            if (CancelThreadMsg(*msg))  // Release a sender blocked on it
                ++discarded;
            delete msg;
        }
        while (tx_queue_receive(&m_normalQueue, &msg, TX_NO_WAIT) == TX_SUCCESS) {
            (void)tx_semaphore_put(&m_spaceSem);
            if (CancelThreadMsg(*msg))  // Release a sender blocked on it
                ++discarded;
            delete msg;
        }
        return discarded;
    }

    void Destroy()
    {
        if (m_highQueue.tx_queue_id != 0) {
            tx_queue_delete(&m_highQueue);
            memset(&m_highQueue, 0, sizeof(m_highQueue));
        }
        if (m_normalQueue.tx_queue_id != 0) {
            tx_queue_delete(&m_normalQueue);
            memset(&m_normalQueue, 0, sizeof(m_normalQueue));
        }
        if (m_countSem.tx_semaphore_id != 0) {
            tx_semaphore_delete(&m_countSem);
            memset(&m_countSem, 0, sizeof(m_countSem));
        }
        if (m_spaceSem.tx_semaphore_id != 0) {
            tx_semaphore_delete(&m_spaceSem);
            memset(&m_spaceSem, 0, sizeof(m_spaceSem));
        }
        m_highQueueMemory.reset();
        m_normalQueueMemory.reset();
    }

private:
    TX_QUEUE m_highQueue;
    TX_QUEUE m_normalQueue;
    TX_SEMAPHORE m_countSem;   // doorbell: messages waiting
    TX_SEMAPHORE m_spaceSem;   // free slots, both lanes together
    std::unique_ptr<ULONG[]> m_highQueueMemory;
    std::unique_ptr<ULONG[]> m_normalQueueMemory;
    ULONG* m_storage = nullptr;       // SetStorage(): the application's buffer, or nullptr
    size_t m_storageBytes = 0;
};

} // namespace dmq::os

#endif // THREADX_DELEGATE_QUEUE_H
