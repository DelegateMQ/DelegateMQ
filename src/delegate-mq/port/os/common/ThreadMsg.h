#ifndef DMQ_OS_COMMON_THREAD_MSG_H
#define DMQ_OS_COMMON_THREAD_MSG_H

/// @file ThreadMsg.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief A class to hold a platform-specific thread message that will be passed
/// through a dmq::os::Thread port's OS message queue.
///
/// @details
/// Identical across every dmq::os::Thread port (FreeRTOS, ThreadX, Zephyr,
/// CMSIS-RTOS2, stdlib, Win32) except Qt, which dispatches via Qt's own
/// signal/slot queued-connection mechanism instead of a ThreadMsg wrapper --
/// kept as a single shared file here instead of one copy per port directory.

#include "delegate-mq/delegate/DelegateOpt.h"
#include <memory>

namespace dmq::os {

class ThreadMsg
{
public:
    /// Message IDs (GetId()). Class constants, not macros: an application's own
    /// MSG_* names can't collide with them.
    static constexpr int DISPATCH_DELEGATE = 1;   ///< Invoke the DelegateMsg in GetData()
    static constexpr int EXIT_THREAD       = 2;   ///< Exit the thread's loop

    /// Constructor
    /// @param[in] id - a unique identifier for the thread message
    /// @param[in] data - a pointer to the message data to be typecast
    ///     by the receiving task based on the id value.
    ThreadMsg(int id, std::shared_ptr<dmq::DelegateMsg> data = nullptr)
        : m_id(id), m_data(data) {
    }

    virtual ~ThreadMsg() = default;

    int GetId() const { return m_id; }
    std::shared_ptr<dmq::DelegateMsg> GetData() const { return m_data; }

    /// Get the message priority
    dmq::Priority GetPriority() const {
        return m_data ? m_data->GetPriority() : dmq::Priority::NORMAL;
    }

#if defined(DMQ_DATABUS_TOOLS)
    void SetEnqueueTime(dmq::HighResClock::time_point time) { m_enqueueTime = time; }
    dmq::HighResClock::time_point GetEnqueueTime() const { return m_enqueueTime; }
#endif

private:
    int m_id;
    std::shared_ptr<dmq::DelegateMsg> m_data;
#if defined(DMQ_DATABUS_TOOLS)
    dmq::HighResClock::time_point m_enqueueTime;   // dmq::HighResClock: latency below 1 ms isn't 0
#endif

    // Use fixed-block memory allocator if DMQ_ALLOCATOR set
    XALLOCATOR
};

/// @brief Discard a queued message without invoking it: a sender blocked waiting
/// on it is released and sees the call fail (DelegateMsg::Cancel()). Used for
/// dmq::ExitPolicy::DISCARD and for messages still queued when a thread exits.
/// @return true if it was a delegate message (worth counting as discarded)
inline bool CancelThreadMsg(const ThreadMsg& msg)
{
    if (auto delegateMsg = msg.GetData()) {
        delegateMsg->Cancel();
        return true;
    }
    return false;
}

/// @brief CancelThreadMsg() every message in a queue of std::shared_ptr<ThreadMsg>, then clear it.
/// @return how many delegate messages were discarded
template <typename Queue>
size_t CancelAll(Queue& queue)
{
    size_t discarded = 0;
    for (auto& msg : queue) {
        if (CancelThreadMsg(*msg))
            ++discarded;
    }
    queue.clear();
    return discarded;
}

/// @brief Report a post refused because the thread isn't running (not created
/// yet, exiting or exited): `THREAD/NOT_RUNNING`. Call outside the thread's lock.
/// Not logged: a timer or signal can keep posting to a stopped thread.
inline void ReportNotRunning(const char* threadName)
{
    dmq::ReportError(dmq::ErrorSource::THREAD, static_cast<int>(dmq::ThreadError::NOT_RUNNING),
                     0, 0, 0, threadName);
}

/// @brief Report messages a thread discarded at exit without invoking them
/// (ExitPolicy::DISCARD, or posted while it was exiting): one `THREAD/DISCARDED`
/// event for the batch, aux = how many. Nothing when count is 0. Call outside
/// the thread's lock.
inline void ReportDiscarded(size_t count, const char* threadName)
{
    if (count == 0)
        return;
    DMQ_LOG_WRN("Thread", "'%s' discarded %u queued message(s) at exit",
                threadName ? threadName : "", static_cast<unsigned>(count));
    dmq::ReportError(dmq::ErrorSource::THREAD, static_cast<int>(dmq::ThreadError::DISCARDED),
                     static_cast<int>(count), 0, 0, threadName);
}

} // namespace dmq::os

#endif // DMQ_OS_COMMON_THREAD_MSG_H
