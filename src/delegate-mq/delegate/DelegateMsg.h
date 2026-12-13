#ifndef DMQ_DELEGATE_MSG_H
#define DMQ_DELEGATE_MSG_H

/// @file
/// @brief Delegate inter-thread message base class. 

#include "IInvoker.h"
#include "DelegateOpt.h"
#include "make_tuple_heap.h"
#include <tuple>
#include <memory>

namespace dmq {

// Async delegate message priority
//
// Contract every dmq::os::Thread port's queue implementation must uphold:
// an URGENT message is always dispatched ahead of any NORMAL message already
// waiting, but URGENT does NOT mean "jump to the very front" -- among multiple
// URGENT messages (or multiple NORMAL messages), FIFO order relative to each
// other must be preserved. I.e. per-priority-lane FIFO, not a LIFO stack.
//
// A single queue with a "send to front" primitive (FreeRTOS xQueueSendToFront,
// ThreadX tx_queue_front_send) gets this wrong: a second URGENT message sent to
// the front lands ahead of the first URGENT message, turning URGENT ordering into
// a stack. The correct shape -- used by every port -- is two lanes (one per
// priority) with new messages always pushed to the BACK of their lane, and
// the consumer draining the URGENT lane before the NORMAL lane:
//   - StdlibThread / Win32Thread: two std::deque, one shared mutex+condition_variable.
//   - ZephyrDelegateQueue:        two k_msgq,       drained via k_poll on both.
//   - FreeRTOSDelegateQueue / ThreadXDelegateQueue / CmsisRtos2DelegateQueue: two native queues, woken by
//     one shared counting semaphore "doorbell" (the RTOS-native stand-in for
//     the stdlib condition_variable, since none of these queue APIs exposes one).
//     CMSIS-RTOS2's osMessageQueuePut msg_prio is not used: implementations may
//     ignore it (Zephyr's does).
enum class Priority
{
	NORMAL,
	URGENT
};

/// @brief Base class for all delegate inter-thread messages
class DelegateMsg
{
public:
	/// Constructor
	/// @param[in] invoker - the invoker instance the delegate is registered with.
	/// @param[in] priority - the message's priority in the destination thread's queue.
	DelegateMsg(std::shared_ptr<IThreadInvoker> invoker, Priority priority) :
		m_invoker(invoker), m_priority(priority)
	{
	}

	virtual ~DelegateMsg() = default;

	/// Get the delegate invoker instance the delegate is registered with.
	/// @return The invoker instance. 
	std::shared_ptr<IThreadInvoker> GetInvoker() const { return m_invoker; }

	/// Get the delegate message priority
	/// @return Delegate message priority
	Priority GetPriority() const { return m_priority; }

	/// @brief Called by a thread that discards this message without invoking it
	/// (e.g. dmq::ExitPolicy::DISCARD). Releases a sender blocked waiting on the
	/// invoke, which then sees the call as failed instead of waiting out its timeout.
	/// No-op for messages nobody waits on.
	virtual void Cancel() {}

#if defined(DMQ_NO_RTTI)
	/// The message class's TypeId, for MsgCast() without RTTI (DelegateCast.h).
	/// Each message class overrides it with DMQ_MSG_TYPE().
	virtual dmq::TypeId GetMsgType() const noexcept { return dmq::TypeIdOf<DelegateMsg>(); }
#endif

private:
	/// The IThreadInvoker instance used to invoke the target function 
    /// on the destination thread of control
	std::shared_ptr<IThreadInvoker> m_invoker;

	/// The delegate message priority
	Priority m_priority = Priority::NORMAL;

	// Use fixed-block memory allocator if DMQ_ALLOCATOR set
	XALLOCATOR
};

}

#endif
