#ifndef DMQ_ITHREAD_H
#define DMQ_ITHREAD_H

/// @file IThread.h
/// @brief Interface for cross-thread delegate dispatching.
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2025.

#include "DelegateMsg.h"

namespace dmq {

/// @TODO Implement the IThread interface if necessary.
/// @brief A base class for a delegate enabled execution thread. Implemented by 
/// application code if asynchronous delegates are used. 
/// 
/// @details Each platform specific implementation must inherit from `IThread`
/// and provide an implementation for `DispatchDelegate()`. The `DispatchDelegate()`
/// function is called by the source thread to initiate an asynchronous function call
/// onto the destination thread of control.
class IThread
{
public:
	/// Destructor
	virtual ~IThread() = default;

	/// @brief Enqueues a delegate message for execution on this thread.
	///
	/// @details
	/// This function is called by the *source* thread (the caller). The implementation must
	/// thread-safely transfer ownership of the `msg` into the target thread's processing queue.
	///
	/// Once the message is received by the target thread's main loop, that loop is responsible
	/// for calling `IThreadInvoker::Invoke(msg)` to actually execute the function.
	///
	/// An implementation must also:
	/// - Report every message it rejects (`dmq::ReportError`, e.g. `THREAD/QUEUE_DROPPED` or
	///   `THREAD/NOT_RUNNING`) as well as returning false: a non-blocking async delegate
	///   ignores the return value, so the report is the only trace of the lost call.
	/// - Call `msg->Cancel()` on a message it discards without invoking it (a full queue,
	///   an exit that discards the queue): it releases an async-wait caller blocked on that
	///   message, which otherwise waits until its timeout.
	///
	/// @param[in] msg A shared pointer to the delegate message. This pointer must remain valid
	/// until the target thread finishes execution.
	/// @return true if the message was successfully enqueued, false otherwise.
	virtual bool DispatchDelegate(std::shared_ptr<DelegateMsg> msg) = 0;

	/// @brief Returns true if the calling thread is this thread.
	/// Used to decide whether to marshal an event or execute inline.
	/// @note Safe from any thread at any time, also while another thread runs
	///       ExitThread() or CreateThread(). False from an interrupt. After a
	///       thread exits itself (ExitThread() from its own handler), the rest
	///       of that handler sees false on the stdlib, Qt, POSIX, Win32, FreeRTOS
	///       and CMSIS-RTOS2 ports and true on ThreadX, Zephyr and NuttX.
	virtual bool IsCurrentThread() = 0;

	/// @brief Refresh this thread's watchdog heartbeat, if it has a watchdog.
	/// Called on the thread itself, from a handler that runs long, or through
	/// dmq::ThisThread::ThreadCheck(). The default does nothing, for an IThread
	/// with no watchdog.
	virtual void ThreadCheck() {}
};

/// @brief Registers `thread` as the calling thread's dmq::ThisThread::GetCurrent()
/// for the lifetime of this object, restoring the previous value when destroyed.
///
/// @details An IThread implementation creates one on its worker thread at the top
/// of its worker loop, so code running there can find the thread it runs on. A
/// custom IThread does the same to be found by GetCurrent(). Does nothing on ports
/// without current-thread storage (GetCurrent() then always returns nullptr).
class CurrentThreadScope
{
public:
	explicit CurrentThreadScope(IThread* thread) noexcept : m_prev(ThisThread::SetCurrent(thread)) {}
	~CurrentThreadScope() { ThisThread::SetCurrent(m_prev); }

	CurrentThreadScope(const CurrentThreadScope&) = delete;
	CurrentThreadScope& operator=(const CurrentThreadScope&) = delete;

private:
	IThread* m_prev;
};

}

#endif
