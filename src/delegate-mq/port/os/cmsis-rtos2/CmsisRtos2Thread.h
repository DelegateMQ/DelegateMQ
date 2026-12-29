#ifndef DMQ_THREAD_CMSIS_RTOS2_H
#define DMQ_THREAD_CMSIS_RTOS2_H

/// @file CmsisRtos2Thread.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief CMSIS-RTOS2 implementation of the DelegateMQ IThread interface.
///
/// @details
/// This class provides a concrete implementation of the `IThread` interface using 
/// the CMSIS-RTOS2 standard API (`cmsis_os2.h`). It enables DelegateMQ to dispatch 
/// asynchronous delegates to a dedicated thread on any CMSIS-compliant RTOS 
/// (e.g., Keil RTX, FreeRTOS wrapped by CMSIS, Zephyr, etc.).
///
/// @note This implementation is a basic port. For reference, the stdlib and win32
/// implementations provide additional features:
/// 1. Synchronized Startup: CreateThread() blocks until the worker thread is ready.
///
/// **Key Features:**
/// * **Task Integration:** Wraps `osThreadNew` to establish a dedicated worker loop.
/// * **FullPolicy Support:** Configurable back-pressure (DROP or TIMEOUT) when the
///   message queue is full.
/// * **Priority Support:** NORMAL and URGENT priorities, as two queue lanes drained
///   URGENT first (see `CmsisRtos2DelegateQueue` for why `osMessageQueuePut`'s
///   `msg_prio` isn't relied on).
/// * **Queue-Based Dispatch:** Uses `CmsisRtos2DelegateQueue` (a thin RAII wrapper
///   around two `osMessageQueue` lanes and a counting `osSemaphore`) to receive
///   and process incoming delegate messages in a thread-safe manner.
/// * **Priority Control:** Supports runtime priority configuration via `SetThreadPriority`
///   using standard `osPriority_t` levels.
/// * **Graceful Shutdown:** Implements robust termination logic using semaphores to ensure
///   the thread exits cleanly before destruction.
/// * **Watchdog Integration:** Optional heartbeat mechanism detects stalled or deadlocked
///   threads. Enable by passing a timeout to CreateThread(). Requires
///   Thread::WatchdogCheckAll() to be called periodically from a context that can preempt
///   watched threads -- the highest-priority task in the system, not an ISR.
/// * **Start Gate:** Optional `SetStartGate(StartGate*)`, called before `CreateThread()`,
///   holds the thread ready but processing no messages, at any priority, until
///   `StartGate::Open()` releases every thread sharing the gate at once.

#include "delegate-mq/delegate/IThread.h"
#include "delegate-mq/delegate/UnicastDelegate.h"
#include "delegate-mq/extras/util/Timer.h"
#include "delegate-mq/port/os/common/ThreadMsg.h"
#include "delegate-mq/port/os/common/StartGate.h"
#include "delegate-mq/port/os/common/DispatchGate.h"
#include "delegate-mq/port/os/common/StackWatermark.h"
#include "delegate-mq/port/os/common/ThreadPriority.h"
#include "delegate-mq/port/os/common/ThreadWatchdog.h"
#include "CmsisRtos2DelegateQueue.h"
#include "cmsis_os2.h"
#include <string>
#include <memory>
#include <atomic>
#include <optional>

namespace dmq::os {

/// @brief Policy applied when the thread message queue is full. See dmq::FullPolicy
/// in DelegateOpt.h for the canonical definition, shared by every dmq::os::Thread port.
using FullPolicy = dmq::FullPolicy;

/// @brief What ExitThread() does with queued messages. See dmq::ExitPolicy in DelegateOpt.h.
using ExitPolicy = dmq::ExitPolicy;

class CmsisRtos2Thread : public dmq::IThread
{
    XALLOCATOR
public:
#if defined(DMQ_DATABUS_TOOLS)
    /// @brief Statistics captured for thread monitoring.
    struct ThreadStats {
        dmq::xstring cpu_name;
        dmq::xstring thread_name;
        size_t queue_depth = 0;           // Current depth
        size_t queue_depth_max_window = 0;// Max depth since last snapshot
        size_t queue_depth_max_all = 0;   // All-time max depth
        size_t queue_size_limit = 0;      // Max allowed
        float latency_avg_ms = 0.0f;        // Avg wait in window
        float latency_max_window_ms = 0.0f; // Max wait since last snapshot
        float latency_max_all_ms = 0.0f;    // All-time max wait
        float invoke_avg_ms = 0.0f;         // Avg execution in window
        float invoke_max_window_ms = 0.0f;  // Max execution since last snapshot
        float invoke_max_all_ms = 0.0f;     // All-time max execution
        uint64_t dispatch_count = 0;      // Total dispatches (all-time)
        uint32_t stack_size = 0;          // Bytes, or dmq::STACK_UNKNOWN (GetStackSize())
        uint32_t stack_free_min = 0;      // Least free stack seen, bytes, or dmq::STACK_UNKNOWN
    };
#endif

    /// Default queue size if 0 is passed
    static const uint32_t DEFAULT_QUEUE_SIZE = dmq::DEFAULT_QUEUE_SIZE;

    /// Constructor
    /// @param threadName Name for the thread
    /// @param maxQueueSize Max number of messages in queue (0 = Default dmq::DEFAULT_QUEUE_SIZE)
    /// @param fullPolicy Action when queue is full: FAULT (default), DROP, or TIMEOUT.
    /// @param dispatchTimeout Duration to wait before giving up when policy is TIMEOUT.
    /// @param cpuName Optional CPU/Core name grouping for monitoring tools.
    CmsisRtos2Thread(const char* threadName, size_t maxQueueSize = 0, FullPolicy fullPolicy = FullPolicy::FAULT,
           dmq::Duration dispatchTimeout = dmq::DEFAULT_DISPATCH_TIMEOUT, const char* cpuName = "");
    
    CmsisRtos2Thread(const std::string& threadName, size_t maxQueueSize = 0, FullPolicy fullPolicy = FullPolicy::FAULT,
           dmq::Duration dispatchTimeout = dmq::DEFAULT_DISPATCH_TIMEOUT, const std::string& cpuName = "")
        : CmsisRtos2Thread(threadName.c_str(), maxQueueSize, fullPolicy, dispatchTimeout, cpuName.c_str()) {}

    ~CmsisRtos2Thread();

    /// Called once to create the worker thread. If watchdogTimeout value
    /// provided, the maximum watchdog interval is used. Otherwise no watchdog.
    /// @param[in] watchdogTimeout - optional watchdog timeout; std::nullopt or zero
    ///   for none. Faults if negative, above dmq::os::WATCHDOG_MAX_TIMEOUT_MS, or
    ///   shorter than DMQ_WATCHDOG_HEARTBEAT_DIVISOR + 2 kernel ticks. Watching
    ///   starts after the start handler and start gate (port/os/common/ThreadWatchdog.h).
    /// @return TRUE if thread is created (or already was). FALSE if the OS
    /// couldn't create its queue or thread (out of memory): logged, and the
    /// Thread is left as before, so CreateThread() may be called again.
    bool CreateThread(std::optional<dmq::Duration> watchdogTimeout = std::nullopt);

    /// Shut down the worker thread.
    /// @param[in] policy - DRAIN (default) invokes every message queued before this
    ///   call first; DISCARD invokes only the message already running and cancels
    ///   the rest (see dmq::ExitPolicy). Called from the thread's own message
    ///   handler (a self-exit), queued messages are always discarded.
    void ExitThread(ExitPolicy policy = ExitPolicy::DRAIN);

    /// @return true from CreateThread() until ExitThread() (from any thread,
    /// this one too) has finished with it
    bool IsThreadCreated() const { return m_thread.load() != NULL; }

    osThreadId_t GetThreadId();
    static osThreadId_t GetCurrentThreadId();

    /// Returns true if the calling thread is this thread
    virtual bool IsCurrentThread() override;

    /// Set the priority as a portable band (port/os/common/ThreadPriority.h),
    /// placed across this kernel's range, or where DMQ_PRIORITY_BAND_* in the
    /// config puts it. Can be called before or after CreateThread().
    /// @param band the band
    /// @param step native levels within the band: +1 more urgent, -1 less.
    /// A step that would reach the next band faults (DMQ_ASSERT).
    /// @return true
    bool SetPriority(dmq::os::ThreadPriority band, int step = 0);

    /// Set the thread priority.
    /// Can be called before or after CreateThread().
    /// @return false if priority is outside osPriorityLow to
    /// osPriorityRealtime7, or the running thread's priority couldn't be
    /// changed (the OS rejected it); nothing is changed then.
    bool SetThreadPriority(osPriority_t priority);

    /// The thread's priority: the last one SetThreadPriority() accepted, or the
    /// default (DMQ_CMSIS_RTOS2_THREAD_PRIORITY)
    osPriority_t GetThreadPriority();

    dmq::xstring GetThreadName() { return THREAD_NAME; }

    /// Get current queue size
    size_t GetQueueSize();

    /// The thread's stack size in bytes: what the kernel gave it
    /// (osThreadGetStackSize()), which can be more than the
    /// DMQ_CMSIS_RTOS2_STACK_BYTES requested (Zephyr's CMSIS-RTOS2 layer takes
    /// stacks from a pool of CONFIG_CMSIS_V2_THREAD_MAX_STACK_SIZE). The
    /// requested size before CreateThread() or if the kernel doesn't say.
    uint32_t GetStackSize() const { return m_stackSize.load(); }

    /// The least free stack the thread has had, in bytes (its high-water mark):
    /// how close it came to overflowing. Callable from any thread, also after the
    /// thread has exited (its last value). From osThreadGetStackSpace(), which
    /// needs the kernel's stack watermarking (Keil RTX: OS_STACK_WATERMARK;
    /// Zephyr: CONFIG_INIT_STACKS and CONFIG_THREAD_STACK_INFO). It returns 0
    /// without it, which this reports as dmq::STACK_UNKNOWN, as before
    /// CreateThread().
    uint32_t GetStackFreeMin();

    /// Sleep for a duration.
    /// @param[in] timeout - the duration to sleep.
    static void Sleep(dmq::Duration timeout);

    /// Optional: the thread's stack from the application instead of the
    /// kernel's allocator (osThreadAttr_t::stack_mem). Call before CreateThread().
    /// Its alignment is the implementation's: 8 bytes on Keil RTX5; on Zephyr,
    /// define it with K_THREAD_STACK_DEFINE() and pass K_THREAD_STACK_SIZEOF().
    /// The control blocks (thread, queues, semaphores) still come from the
    /// implementation: Keil RTX5's object pools and Zephyr's slabs are static.
    /// @param stackBuffer the stack, outliving the thread
    /// @param stackSizeBytes its size in bytes
    /// @note With an application stack, deleting this Thread from its own
    /// callback faults (DMQ_ASSERT): the thread still runs on that stack. Exit it
    /// from its callback, and delete it from another thread.
    void SetStackMem(void* stackBuffer, uint32_t stackSizeBytes);

    /// Bytes SetQueueMem() needs for a queue of maxQueueSize messages (the
    /// constructor's; 0 is dmq::DEFAULT_QUEUE_SIZE, as there): two lanes of
    /// bytesPerMessage each, each rounded up to 8 bytes. bytesPerMessage is the implementation's storage
    /// for one pointer-sized message: sizeof(void*) on Zephyr and the FreeRTOS
    /// CMSIS-RTOS2 wrapper; osRtxMessageQueueMemSize(1, sizeof(void*)) (16) on
    /// Keil RTX5, which adds a header to each message.
    static constexpr uint32_t QueueMemSize(size_t maxQueueSize = 0, uint32_t bytesPerMessage = sizeof(void*))
    {
        return CmsisRtos2DelegateQueue::MemSize(maxQueueSize == 0 ? dmq::DEFAULT_QUEUE_SIZE : maxQueueSize,
                                                bytesPerMessage);
    }

    /// Optional: the message queue's storage from the application instead of
    /// the kernel's allocator (osMessageQueueAttr_t::mq_mem; Zephyr's
    /// CMSIS-RTOS2 layer otherwise takes it from the heap). Call before
    /// CreateThread().
    /// @code
    /// alignas(8) static uint8_t queueMem[dmq::os::Thread::QueueMemSize(16)];
    /// dmq::os::Thread worker("Worker", 16);
    /// worker.SetQueueMem(queueMem, sizeof(queueMem));
    /// @endcode
    /// @param queueBuffer at least QueueMemSize(maxQueueSize) bytes, 8-byte
    ///        aligned, outliving the thread
    /// @param bytes its size; split evenly between the two lanes
    void SetQueueMem(void* queueBuffer, uint32_t bytes);

    virtual bool DispatchDelegate(std::shared_ptr<dmq::DelegateMsg> msg) override;

    /// @brief Register a handler invoked when DispatchDelegate() drops a message:
    /// under FullPolicy::DROP (queue full, discarded immediately) or
    /// FullPolicy::TIMEOUT (queue stayed full for dispatchTimeout, discarded).
    /// Optional; unset by default. Called synchronously on the calling (producer)
    /// thread, with the queue depth at the time of the drop.
    void SetDroppedHandler(const dmq::UnicastDelegate<void(size_t)>& handler) { m_droppedHandler = handler; }
    void SetDroppedHandler(dmq::UnicastDelegate<void(size_t)>&& handler) { m_droppedHandler = std::move(handler); }

    /// @brief Register a handler invoked on the worker thread before it processes
    /// any message. Use it for per-thread setup (COM, a language runtime attach,
    /// thread-local state, affinity). CreateThread() returns only after it completes.
    /// @details Must be called while the thread is not running (before CreateThread(),
    /// or after ExitThread()); calling it on a running thread faults. It runs again
    /// on each CreateThread(). Messages dispatched meanwhile are queued, not lost.
    /// Run the thread only on the cores in coreMask: bit 0 = core 0, bit 1 = core 1,
    /// ... 0 (the default) = any core. Call before CreateThread().
    /// - CMSIS-RTOS2 API 2.3 or later (osThreadProcessor() defined): passed in
    ///   osThreadAttr_t::affinity_mask; a kernel without SMP may ignore it.
    /// - Older API: only a mask that includes core 0.
    /// Any other mask faults (DMQ_ASSERT) in CreateThread().
    void SetCoreAffinity(uint32_t coreMask) { DMQ_ASSERT_TRUE(!IsThreadCreated()); m_coreMask = coreMask; }
    uint32_t GetCoreAffinity() const { return m_coreMask; }

    void SetStartHandler(const dmq::UnicastDelegate<void()>& handler) { DMQ_ASSERT_TRUE(!IsThreadCreated()); m_startHandler = handler; }
    void SetStartHandler(dmq::UnicastDelegate<void()>&& handler) { DMQ_ASSERT_TRUE(!IsThreadCreated()); m_startHandler = std::move(handler); }

    /// @brief Optional: hold this thread at `gate` once it is created, until
    /// `gate->Open()`. Pass nullptr (the default) to start at once.
    /// @details CreateThread() still runs the start handler and returns when the
    /// thread is ready; the thread then processes nothing, at any priority, until
    /// the gate opens. Use one gate for a group of threads so they all start
    /// together after setup. See port/os/common/StartGate.h. Must be called while
    /// the thread is not running; calling it on a running thread faults.
    void SetStartGate(StartGate* gate) { DMQ_ASSERT_TRUE(!IsThreadCreated()); m_startGate.Set(gate); }

    /// @brief Register a handler invoked on the worker thread after it processes
    /// its last message, as the thread exits. Use it to undo SetStartHandler() setup.
    /// @details Must be called while the thread is not running; calling it on a
    /// running thread faults. The handler is copied when the thread starts.
    /// ExitThread() from another thread returns after it completes. If the thread
    /// exits itself (ExitThread() from a handler on this thread), it runs after the
    /// owning CmsisRtos2Thread may already be destroyed, so it must not touch that object.
    void SetExitHandler(const dmq::UnicastDelegate<void()>& handler) { DMQ_ASSERT_TRUE(!IsThreadCreated()); m_exitHandler = handler; }
    void SetExitHandler(dmq::UnicastDelegate<void()>&& handler) { DMQ_ASSERT_TRUE(!IsThreadCreated()); m_exitHandler = std::move(handler); }

    /// @brief Register a handler invoked on the worker thread when its queue has
    /// been empty for `interval`, then again every `interval` while it stays empty.
    /// Any message processed restarts the countdown. A queue that never empties
    /// doesn't starve it: after 2 intervals without a run it runs between two
    /// messages. Use it for background work that should yield to messages:
    /// polling, housekeeping, entering low power.
    /// @details Must be called while the thread is not running; calling it on a
    /// running thread faults. The handler and interval are copied when the thread
    /// starts. Not called once ExitThread() has been requested.
    /// @param[in] handler - the idle handler, or an empty delegate to disable.
    /// @param[in] interval - quiet time before each call. Must be greater than zero.
    ///                       Defaults to dmq::THREAD_IDLE_INTERVAL (DMQ_THREAD_IDLE_INTERVAL).
    void SetIdleHandler(const dmq::UnicastDelegate<void()>& handler, dmq::Duration interval = dmq::THREAD_IDLE_INTERVAL)
    {
        DMQ_ASSERT_TRUE(!IsThreadCreated());
        DMQ_ASSERT_TRUE(interval > dmq::Duration::zero());
        m_idleHandler = handler;
        m_idleInterval = interval;
    }
    void SetIdleHandler(dmq::UnicastDelegate<void()>&& handler, dmq::Duration interval = dmq::THREAD_IDLE_INTERVAL)
    {
        DMQ_ASSERT_TRUE(!IsThreadCreated());
        DMQ_ASSERT_TRUE(interval > dmq::Duration::zero());
        m_idleHandler = std::move(handler);
        m_idleInterval = interval;
    }

    /// @brief Manually update the watchdog alive timestamp.
    /// @details The Run() loop refreshes the timestamp before each message and idle
    /// handler. Call this from inside a long-running handler to prevent a false
    /// watchdog alarm when it legitimately takes longer than watchdogTimeout (or
    /// dmq::ThisThread::ThreadCheck() from code that doesn't know its Thread).
    void ThreadCheck() override { m_watchdog.Beat(); }

    /// @brief Static method to check all registered threads for watchdog expiration.
    static void WatchdogCheckAll();

    /// Eagerly construct internal thread locks (called by dmq::Init()).
    static void Init() { (void)GetWatchdogLock(); }

#if defined(DMQ_DATABUS_TOOLS)
    /// @brief Capture and reset windowed statistics.
    ThreadStats SnapshotStats();
#endif

private:
    CmsisRtos2Thread(const CmsisRtos2Thread&) = delete;
    CmsisRtos2Thread& operator=(const CmsisRtos2Thread&) = delete;

    // Entry point
    static void Process(void* argument);
    void Run();

    /// Stop watchdog checks of this thread (exit, failed create).
    void DisarmWatchdog();

    /// Free stack of thread in bytes (osThreadGetStackSpace()), or STACK_UNKNOWN
    static uint32_t MeasureStackFree(osThreadId_t thread);

    /// Record the thread's final stack reading; on this thread, before it can exit
    void FinishStackWatermark();

    /// Wait for a thread on an application stack to leave Run() and park (see
    /// Process()), then terminate it, so its stack can be reused or freed
    void ReapUserStackThread(osThreadId_t thread);

    // SetStackMem(): the application's stack, or nullptr (the kernel's)
    void* m_stackMem = nullptr;
    uint32_t m_stackMemSize = 0;
    // The running thread is on m_stackMem. It doesn't end itself (osThreadExit()
    // could leave it on that stack after ExitThread() returns): once Run()
    // returns it parks, and ExitThread() (or, after a self-exit, the next
    // CreateThread() or the destructor) terminates it from another thread.
    bool m_userStack = false;
    std::atomic<bool> m_threadParked{false};    // it has left Run() for good

    // Messages finished: progress for the bounded waits (HangGuard.h), which
    // restart their limit while it moves. Written only by the thread itself
    // (a plain store, no read-modify-write).
    std::atomic<uint32_t> m_progress{ 0 };
    osThreadId_t m_parkedThread = NULL;         // exited itself, not yet terminated

    detail::StackWatermark m_stackWatermark;   // GetStackFreeMin()
    std::atomic<uint32_t> m_stackSize{0};      // GetStackSize(); set by the constructor and CreateThread()

    /// Get registry head using the "Immortal" Pattern
    static CmsisRtos2Thread*& GetWatchdogHead();

    /// Get registry lock using the "Immortal" Pattern
    static dmq::RecursiveMutex& GetWatchdogLock();

    const dmq::xstring THREAD_NAME;
    const dmq::xstring CPU_NAME;
    const size_t m_queueSize;
    const FullPolicy FULL_POLICY;
    const dmq::Duration m_dispatchTimeout;
    osPriority_t m_priority;

    // Atomic: another thread polls it (GetThreadId()) while a self-exit clears it
    std::atomic<osThreadId_t> m_thread{NULL};
    CmsisRtos2DelegateQueue m_queue;

    // Optional handler invoked when a message is dropped (FullPolicy::DROP or TIMEOUT)
    dmq::UnicastDelegate<void(size_t)> m_droppedHandler;

    // Optional handlers invoked on the worker thread at start, exit and when idle
    dmq::UnicastDelegate<void()> m_startHandler;
    uint32_t m_coreMask = 0;  // SetCoreAffinity(); 0 = any core
    dmq::UnicastDelegate<void()> m_exitHandler;
    dmq::UnicastDelegate<void()> m_idleHandler;
    dmq::Duration m_idleInterval = dmq::Duration::zero();
    osSemaphoreId_t m_exitSem = NULL; // Semaphore to signal thread completion
    osSemaphoreId_t m_startSem = NULL; // Released by Run() once the start handler has run
    bool m_startSync = false; // CreateThread() waits for the start handler (kernel running)
    std::atomic<bool> m_exit = false;

    // Optional start gate (SetStartGate()): its state, and whether the thread is
    // held at it (the watchdog doesn't report a thread waiting by design)
    StartGateClient m_startGate;
    // Closed while the thread isn't running: DispatchDelegate() refuses posts,
    // and ExitThread() waits out the ones in progress before deleting the queue
    detail::DispatchGate m_gate;
    // Open while SetThreadPriority() may change the running thread's priority:
    // ExitThread() closes it, and waits for a change in progress, before the
    // thread can end
    detail::DispatchGate m_priorityGate;
    std::atomic<bool> m_discard = false; // ExitPolicy::DISCARD: cancel queued messages instead of invoking
    uint32_t m_discardedAtExit = 0;      // Messages Run() canceled under m_discard; written by the thread, reported by ExitThread()
    bool* m_selfExitPtr = nullptr;
    
    // Configurable sizes
    static const uint32_t STACK_SIZE = static_cast<uint32_t>(dmq::CMSIS_RTOS2_STACK_BYTES); // Bytes, DMQ_CMSIS_RTOS2_STACK_BYTES
    static const uint32_t START_FLAG = 0x1U; // Thread flag: CreateThread() has stored m_thread

    // Timeout and heartbeat (port/os/common/ThreadWatchdog.h)
    detail::ThreadWatchdog m_watchdog;
    CmsisRtos2Thread* m_watchdogNext = nullptr;

#if defined(DMQ_DATABUS_TOOLS)
    osMutexId_t m_statMutex = NULL; // Mutex to protect statistics
    // Monitoring statistics members
    size_t m_queueDepthMaxWindow = 0;
    size_t m_queueDepthMaxAll = 0;

    dmq::HighResClock::duration m_latencyTotalWindow = dmq::HighResClock::duration::zero();
    uint32_t m_latencyCountWindow = 0;
    dmq::HighResClock::duration m_latencyMaxWindow = dmq::HighResClock::duration::zero();
    dmq::HighResClock::duration m_latencyMaxAll = dmq::HighResClock::duration::zero();

    dmq::HighResClock::duration m_invokeTotalWindow = dmq::HighResClock::duration::zero();
    uint32_t m_invokeCountWindow = 0;
    dmq::HighResClock::duration m_invokeMaxWindow = dmq::HighResClock::duration::zero();
    dmq::HighResClock::duration m_invokeMaxAll = dmq::HighResClock::duration::zero();

    uint64_t m_dispatchCountAll = 0;
#endif
};

/// @brief Backward-compatible name: existing code referencing dmq::os::Thread
/// keeps compiling unchanged against the CMSIS-RTOS2 port.
using Thread = CmsisRtos2Thread;

} // namespace dmq::os

#endif // DMQ_THREAD_CMSIS_RTOS2_H
