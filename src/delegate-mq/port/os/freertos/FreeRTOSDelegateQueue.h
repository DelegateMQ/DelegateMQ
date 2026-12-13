#ifndef FREERTOS_DELEGATE_QUEUE_H
#define FREERTOS_DELEGATE_QUEUE_H

/// @file FreeRTOSDelegateQueue.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Thin RAII wrapper around a pair of FreeRTOS xQueue primitives used
/// by dmq::os::Thread to carry pending ThreadMsg pointers, with priority
/// support. See the Priority enum in delegate/DelegateMsg.h for the
/// cross-port ordering contract this class must uphold.
///
/// @details
/// *** DO NOT "SIMPLIFY" THIS BACK TO ONE QUEUE + xQueueSendToFront() ***
/// An earlier version of this class used a single xQueue and called
/// xQueueSendToFront() for URGENT priority messages. That is WRONG: sending to
/// the front of a single queue makes URGENT messages a LIFO stack relative to
/// each other, not a FIFO lane. Concretely, starting from [Normal1]:
///   1. URGENT-A sent to front  -> [URGENT-A, Normal1]
///   2. URGENT-B sent to front  -> [URGENT-B, URGENT-A, Normal1]
/// The consumer then dequeues URGENT-B before URGENT-A, even though A arrived
/// first -- exactly backwards. See DelegateMsg.h's Priority comment for the
/// required contract (URGENT jumps ahead of NORMAL, but FIFO is preserved
/// within each priority).
///
/// The fix: two independent xQueue instances, one per priority lane, each
/// always pushed to the BACK (xQueueSendToBack, never xQueueSendToFront).
/// FreeRTOS gives no way to block on "either of two queues has data" the way
/// a std::condition_variable can wait on an arbitrary predicate, so a
/// counting semaphore is used as a shared "doorbell": every successful Send()
/// (to either lane) gives the semaphore once; Receive() takes the semaphore
/// (the single blocking wait) and then does a non-blocking pop, checking the
/// URGENT lane first so it still drains ahead of NORMAL. This mirrors
/// StdlibThread's two-std::deque + one-condition_variable design and
/// ZephyrDelegateQueue's two-k_msgq + k_poll design -- same shape, RTOS-native
/// primitives.
///
/// 'capacity' is the total across both lanes, as on every other port: a
/// second counting semaphore holds the free slots (initial count 'capacity').
/// Send() takes a slot first, with the caller's wait, then pushes to its lane
/// without waiting; Receive() and DrainAndDelete() give the slot back. Each
/// lane is still sized to the full 'capacity' (either lane may hold every
/// message), so lane memory is 2x capacity pointers, but the combined depth
/// never exceeds 'capacity'. The doorbell's max count is 2x capacity: a drain
/// at exit may race senders between their push and their give, leaving a
/// stale count. A give that still fails then (more than 'capacity' senders
/// racing the drain) is harmless: the queue is deleted, or never read again.
///
/// Isolates the native xQueueCreate/xQueueSendToBack/xQueueReceive/
/// vQueueDelete/xSemaphoreCreateCounting calls behind a small type so
/// Thread.cpp's DispatchDelegate()/Run() read as policy and dispatch logic,
/// not FreeRTOS API plumbing. This class owns no policy decisions of its own
/// (FullPolicy, timeout computation, and stats stay in Thread.cpp) -- it only
/// knows how to move ThreadMsg* pointers through two fixed-capacity FreeRTOS
/// queues in priority order.
///
/// @note Requires configUSE_COUNTING_SEMAPHORES == 1 in the application's
/// FreeRTOSConfig.h (needed for xSemaphoreCreateCounting).
///
/// Memory: with configSUPPORT_STATIC_ALLOCATION == 1 the four control blocks
/// live inside this object, and SetStorage() supplies the lanes' storage
/// (MemSize(capacity) bytes), so Create() takes nothing from the FreeRTOS
/// heap. Without SetStorage() the lanes' storage comes from the heap
/// (xQueueCreate()), which configSUPPORT_DYNAMIC_ALLOCATION == 0 doesn't
/// allow: Create() then faults (DMQ_ASSERT).

#include "FreeRTOSHeaders.h"
#include "delegate-mq/port/os/common/ThreadMsg.h"
#include <cstdint>

namespace dmq::os {

class FreeRTOSDelegateQueue
{
public:
    FreeRTOSDelegateQueue() = default;
    ~FreeRTOSDelegateQueue() { Destroy(); }

    FreeRTOSDelegateQueue(const FreeRTOSDelegateQueue&) = delete;
    FreeRTOSDelegateQueue& operator=(const FreeRTOSDelegateQueue&) = delete;

    /// Bytes of lane storage SetStorage() needs for 'capacity' messages per lane
    static constexpr size_t MemSize(size_t capacity) { return 2 * capacity * sizeof(ThreadMsg*); }

    /// Use 'storage' (at least MemSize(capacity) bytes, outliving this object)
    /// for both lanes instead of the heap. Call before Create(); nullptr goes
    /// back to the heap. Needs configSUPPORT_STATIC_ALLOCATION == 1.
    void SetStorage(uint8_t* storage, size_t bytes)
    {
        DMQ_ASSERT_TRUE(!IsCreated());
#if (configSUPPORT_STATIC_ALLOCATION != 1)
        // xQueueCreateStatic(): set configSUPPORT_STATIC_ALLOCATION to 1
        DMQ_ASSERT_TRUE(storage == nullptr);
#endif
        m_storage = storage;
        m_storageBytes = (storage != nullptr) ? bytes : 0;
    }

    /// Create the underlying URGENT and NORMAL queues, each with room for
    /// 'capacity' pointers, the free-slot semaphore (count 'capacity': the
    /// total across both lanes) and the doorbell (max count 2 * capacity).
    /// @return true on success, false if any FreeRTOS object could not be
    /// created (OOM).
    bool Create(size_t capacity)
    {
        if (IsCreated())
            return true;

        const UBaseType_t cap = static_cast<UBaseType_t>(capacity);
#if (configSUPPORT_STATIC_ALLOCATION == 1)
        if (m_storage != nullptr) {
            // Too small for the thread's queue size: see FreeRTOSThread::SetQueueMem()
            DMQ_ASSERT_TRUE(m_storageBytes >= MemSize(capacity));
            uint8_t* const normalStorage = m_storage + capacity * sizeof(ThreadMsg*);
            if (!m_highQueue)
                m_highQueue = xQueueCreateStatic(cap, sizeof(ThreadMsg*), m_storage, &m_highBuf);
            if (!m_normalQueue)
                m_normalQueue = xQueueCreateStatic(cap, sizeof(ThreadMsg*), normalStorage, &m_normalBuf);
        }
        else
#endif
        {
#if (configSUPPORT_DYNAMIC_ALLOCATION == 1)
            if (!m_highQueue)
                m_highQueue = xQueueCreate(cap, sizeof(ThreadMsg*));
            if (!m_normalQueue)
                m_normalQueue = xQueueCreate(cap, sizeof(ThreadMsg*));
#else
            // No FreeRTOS heap (configSUPPORT_DYNAMIC_ALLOCATION == 0): the
            // queue needs static storage, FreeRTOSThread::SetQueueMem()
            DMQ_ASSERT_TRUE(m_storage != nullptr);
#endif
        }
        if (!m_countSem) {
#if (configSUPPORT_STATIC_ALLOCATION == 1)
            m_countSem = xSemaphoreCreateCountingStatic(cap * 2, 0, &m_semBuf);
#else
            m_countSem = xSemaphoreCreateCounting(cap * 2, 0);
#endif
        }
        if (!m_spaceSem) {
#if (configSUPPORT_STATIC_ALLOCATION == 1)
            m_spaceSem = xSemaphoreCreateCountingStatic(cap, cap, &m_spaceBuf);
#else
            m_spaceSem = xSemaphoreCreateCounting(cap, cap);
#endif
        }

        if (!IsCreated()) {
            Destroy();
            return false;
        }
        return true;
    }

    bool IsCreated() const
    {
        return m_highQueue != nullptr && m_normalQueue != nullptr && m_countSem != nullptr && m_spaceSem != nullptr;
    }

    /// Send a message pointer. 'highPriority' routes to the URGENT lane, which
    /// Receive() always drains first; otherwise the NORMAL lane. Both lanes
    /// are always pushed to the BACK -- see the file-level comment for why
    /// "send to front" must never be reintroduced here. 'waitTicks' is 0 for
    /// non-blocking, portMAX_DELAY to block forever, or a finite tick count
    /// for a bounded wait, for a free slot (the capacity is the total of both
    /// lanes). With a slot taken, the lane push can't fail: each lane holds
    /// 'capacity'. Giving the doorbell never blocks.
    /// @return true if the message was enqueued, false if no slot freed in time.
    bool Send(ThreadMsg* msg, bool highPriority, TickType_t waitTicks)
    {
        if (xSemaphoreTake(m_spaceSem, waitTicks) != pdPASS)
            return false;
        QueueHandle_t q = highPriority ? m_highQueue : m_normalQueue;
        const BaseType_t sent = xQueueSendToBack(q, &msg, 0);
        DMQ_ASSERT_TRUE(sent == pdPASS);   // a slot was free, so the lane had room
        (void)sent;
        (void)xSemaphoreGive(m_countSem);  // full only racing an exit drain, harmless: see the file comment
        return true;
    }

    /// Receive a message pointer, blocking up to 'waitTicks'. The URGENT lane
    /// is always checked -- and drained -- first, so a pending URGENT message
    /// is returned even if NORMAL messages arrived earlier. Blocks on the
    /// doorbell semaphore (the single native wait), then does a
    /// non-blocking pop from whichever lane has data; the semaphore count
    /// guarantees at least one lane is non-empty once the take succeeds.
    /// @return the message, or nullptr on timeout.
    ThreadMsg* Receive(TickType_t waitTicks)
    {
        if (xSemaphoreTake(m_countSem, waitTicks) != pdPASS)
            return nullptr; // timed out waiting for either lane

        ThreadMsg* msg = nullptr;
        if (xQueueReceive(m_highQueue, &msg, 0) == pdPASS ||
            xQueueReceive(m_normalQueue, &msg, 0) == pdPASS) {
            (void)xSemaphoreGive(m_spaceSem);   // its slot is free again
            return msg;
        }
        return nullptr;   // a stale doorbell count after a drain at exit
    }

    /// Combined number of messages waiting across both lanes.
    size_t Size() const
    {
        if (!m_highQueue || !m_normalQueue)
            return 0;
        return static_cast<size_t>(uxQueueMessagesWaiting(m_highQueue))
             + static_cast<size_t>(uxQueueMessagesWaiting(m_normalQueue));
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
        while (xQueueReceive(m_highQueue, &msg, 0) == pdPASS) {
            (void)xSemaphoreGive(m_spaceSem);
            if (CancelThreadMsg(*msg))  // Release a sender blocked on it
                ++discarded;
            delete msg;
        }
        while (xQueueReceive(m_normalQueue, &msg, 0) == pdPASS) {
            (void)xSemaphoreGive(m_spaceSem);
            if (CancelThreadMsg(*msg))  // Release a sender blocked on it
                ++discarded;
            delete msg;
        }
        return discarded;
    }

    void Destroy()
    {
        if (m_highQueue) {
            vQueueDelete(m_highQueue);
            m_highQueue = nullptr;
        }
        if (m_normalQueue) {
            vQueueDelete(m_normalQueue);
            m_normalQueue = nullptr;
        }
        if (m_countSem) {
            vSemaphoreDelete(m_countSem);
            m_countSem = nullptr;
        }
        if (m_spaceSem) {
            vSemaphoreDelete(m_spaceSem);
            m_spaceSem = nullptr;
        }
    }

private:
    QueueHandle_t m_highQueue = nullptr;
    QueueHandle_t m_normalQueue = nullptr;
    SemaphoreHandle_t m_countSem = nullptr;   // doorbell: messages waiting
    SemaphoreHandle_t m_spaceSem = nullptr;   // free slots, both lanes together
    uint8_t* m_storage = nullptr;      // SetStorage(): both lanes, or nullptr (heap)
    size_t m_storageBytes = 0;
#if (configSUPPORT_STATIC_ALLOCATION == 1)
    StaticQueue_t m_highBuf;           // control blocks, in this object
    StaticQueue_t m_normalBuf;
    StaticSemaphore_t m_semBuf;
    StaticSemaphore_t m_spaceBuf;
#endif
};

} // namespace dmq::os

#endif // FREERTOS_DELEGATE_QUEUE_H
