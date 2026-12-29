#ifndef DMQ_THREAD_THREADX_H
#define DMQ_THREAD_THREADX_H

/// @file ThreadXThread.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief ThreadX implementation of the DelegateMQ IThread interface.
///
/// @details
/// This class provides a concrete implementation of the `IThread` interface using
/// Azure RTOS ThreadX primitives. It enables DelegateMQ to dispatch asynchronous
/// delegates to a dedicated ThreadX thread.
///
/// @note This implementation is a basic port. For reference, the stdlib and win32
/// implementations provide additional features:
/// 1. Synchronized Startup: CreateThread() blocks until the worker thread is ready.
///
/// **Key Features:**
/// * **Task Integration:** Wraps `tx_thread_create` to establish a dedicated worker loop.
/// * **FullPolicy Support:** Configurable back-pressure (DROP or TIMEOUT) when the
///   message queue is full.
/// * **Priority Support:** NORMAL and URGENT priorities, as two FIFO queue lanes drained
///   URGENT first, so same-priority messages keep dispatch order (see
///   `ThreadXDelegateQueue` for why one queue + `tx_queue_front_send()` is wrong).
/// * **Queue-Based Dispatch:** Uses `ThreadXDelegateQueue` (a thin RAII wrapper
///   around a ThreadX `TX_QUEUE`) to receive and process incoming delegate
///   messages in a thread-safe manner.
/// * **Priority Control:** Supports runtime priority configuration via `SetThreadPriority`.
/// * **Dynamic Configuration:** Allows configuring stack size and queue depth at construction.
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
#include "delegate-mq/port/os/common/ThreadMsg.h"
#include "delegate-mq/port/os/common/StartGate.h"
#include "delegate-mq/port/os/common/DispatchGate.h"
#include "delegate-mq/port/os/common/StackWatermark.h"
#include "delegate-mq/port/os/common/ThreadPriority.h"
#include "delegate-mq/port/os/common/ThreadWatchdog.h"
#include "ThreadXDelegateQueue.h"
#include "delegate-mq/extras/util/Timer.h"
#include <tx_api.h>
#include <memory>
#include <atomic>
#include <optional>
#include <string>

namespace dmq::os {

/// @brief Policy applied when the thread message queue is full. See dmq::FullPolicy
/// in DelegateOpt.h for the canonical definition, shared by every dmq::os::Thread port.
using FullPolicy = dmq::FullPolicy;

/// @brief What ExitThread() does with queued messages. See dmq::ExitPolicy in DelegateOpt.h.
using ExitPolicy = dmq::ExitPolicy;

class ThreadXThread : public dmq::IThread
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
    static const ULONG DEFAULT_QUEUE_SIZE = dmq::DEFAULT_QUEUE_SIZE;

    /// Constructor
    /// @param threadName Name for the ThreadX thread
    /// @param maxQueueSize Max number of messages in queue (0 = Default dmq::DEFAULT_QUEUE_SIZE)
    /// @param fullPolicy Action when queue is full: FAULT (default), DROP, or TIMEOUT.
    /// @param dispatchTimeout Duration to wait before giving up when policy is TIMEOUT.
    /// @param cpuName Optional CPU/Core name grouping for monitoring tools.
    ThreadXThread(const char* threadName, size_t maxQueueSize = 0, FullPolicy fullPolicy = FullPolicy::FAULT,
           dmq::Duration dispatchTimeout = dmq::DEFAULT_DISPATCH_TIMEOUT, const char* cpuName = "");

    ThreadXThread(const std::string& threadName, size_t maxQueueSize = 0, FullPolicy fullPolicy = FullPolicy::FAULT,
           dmq::Duration dispatchTimeout = dmq::DEFAULT_DISPATCH_TIMEOUT, const std::string& cpuName = "")
        : ThreadXThread(threadName.c_str(), maxQueueSize, fullPolicy, dispatchTimeout, cpuName.c_str()) {}

    /// Destructor
    ~ThreadXThread();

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

    /// @return true from CreateThread() until the thread exits: ExitThread()
    /// from another thread, or from this one (a self-exit)
    bool IsThreadCreated() const { return m_thread.tx_thread_id != 0 && !m_selfExited.load(); }

    /// Get the ID of this thread instance
    TX_THREAD* GetThreadId();

    /// Get the ID of the currently executing thread
    static TX_THREAD* GetCurrentThreadId();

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

    /// Set the ThreadX Priority (0 = Highest).
    /// Can be called before or after CreateThread().
    /// @return false if priority is TX_MAX_PRIORITIES or more, or the running
    /// thread's priority couldn't be changed (the OS rejected it); nothing is
    /// changed then.
    bool SetThreadPriority(UINT priority);

    /// The thread's priority: the last one SetThreadPriority() accepted, or the
    /// default (DMQ_THREADX_THREAD_PRIORITY)
    UINT GetThreadPriority();

    /// Get thread name
    dmq::xstring GetThreadName() { return THREAD_NAME; }

    /// Get current queue size
    size_t GetQueueSize();

    /// The thread's stack size in bytes: DMQ_THREADX_STACK_BYTES rounded up to a
    /// whole ULONG, or SetStackMem()'s size.
    uint32_t GetStackSize() const { return m_stackBytes.load(); }

    /// The least free stack the thread has had, in bytes (its high-water mark):
    /// how close it came to overflowing. Callable from any thread, also after the
    /// thread has exited (its last value). Measured by scanning the stack for
    /// the fill pattern ThreadX writes when it creates a thread, so
    /// dmq::STACK_UNKNOWN with TX_DISABLE_STACK_FILLING, and before CreateThread().
    uint32_t GetStackFreeMin();

    /// Sleep for a duration.
    /// @param[in] timeout - the duration to sleep.
    static void Sleep(dmq::Duration timeout);

    /// Optional: the thread's stack from the application instead of the heap.
    /// Call before CreateThread(); nullptr goes back to a heap stack of
    /// DMQ_THREADX_STACK_BYTES. With SetQueueMem() as well, CreateThread() takes
    /// nothing from the heap.
    /// @code
    /// static ULONG stack[1024 / sizeof(ULONG)];
    /// worker.SetStackMem(stack, sizeof(stack));
    /// @endcode
    /// @param stackBuffer the stack, ULONG aligned, outliving the thread: free
    ///        to reuse once ExitThread() returns (after a self-exit, once a
    ///        later ExitThread(), CreateThread() or SetStackMem() returns)
    /// @param stackSizeBytes its size in bytes, at least TX_MINIMUM_STACK
    void SetStackMem(void* stackBuffer, uint32_t stackSizeBytes);

    /// Bytes SetQueueMem() needs for a queue of maxQueueSize messages (the
    /// constructor's; 0 is dmq::DEFAULT_QUEUE_SIZE, as there): two lanes of
    /// one ULONG-rounded pointer per message.
    static constexpr size_t QueueMemSize(size_t maxQueueSize = 0)
    {
        return ThreadXDelegateQueue::MemSize(maxQueueSize == 0 ? dmq::DEFAULT_QUEUE_SIZE : maxQueueSize);
    }

    /// Optional: the message queue's storage from the application instead of
    /// the heap. Call before CreateThread(); nullptr goes back to the heap.
    /// @code
    /// static ULONG queueMem[dmq::os::Thread::QueueMemSize(16) / sizeof(ULONG)];
    /// dmq::os::Thread worker("Worker", 16);
    /// worker.SetQueueMem(queueMem, sizeof(queueMem));
    /// @endcode
    /// @param queueBuffer at least QueueMemSize(maxQueueSize) bytes, ULONG
    ///        aligned, outliving the thread
    ///        (after a self-exit the queue stays on it until a later
    ///        ExitThread(), CreateThread(), SetStackMem() or SetQueueMem() returns)
    /// @param bytes its size; split evenly between the two lanes
    void SetQueueMem(void* queueBuffer, size_t bytes);

    // IThread Interface Implementation
    virtual bool DispatchDelegate(std::shared_ptr<dmq::DelegateMsg> msg) override;

    /// @brief Register a handler invoked when DispatchDelegate() drops a message:
    /// under FullPolicy::DROP (queue full, discarded immediately) or
    /// FullPolicy::TIMEOUT (queue stayed full for dispatchTimeout, discarded).
    /// Optional; unset by default. Called synchronously on the calling (producer)
    /// thread, with the queue depth at the time of the drop.
    void SetDroppedHandler(const dmq::UnicastDelegate<void(size_t)>& handler) { m_droppedHandler = handler; }
    void SetDroppedHandler(dmq::UnicastDelegate<void(size_t)>&& handler) { m_droppedHandler = std::move(handler); }

    /// Run the thread only on the cores in coreMask: bit 0 = core 0, bit 1 = core 1,
    /// ... 0 (the default) = any core. Call before CreateThread().
    /// - ThreadX SMP (TX_THREAD_SMP_MAX_CORES): tx_thread_smp_core_exclude() with
    ///   the other cores, before the thread first runs.
    /// - Single core: only a mask that includes core 0.
    /// Any other mask faults (DMQ_ASSERT) in CreateThread().
    void SetCoreAffinity(uint32_t coreMask) { DMQ_ASSERT_TRUE(!IsThreadCreated()); m_coreMask = coreMask; }
    uint32_t GetCoreAffinity() const { return m_coreMask; }

    /// @brief Register a handler invoked on the worker thread before it processes
    /// any message. Use it for per-thread setup (COM, a language runtime attach,
    /// thread-local state, affinity). CreateThread() returns only after it completes.
    /// @details Must be called while the thread is not running (before CreateThread(),
    /// or after ExitThread()); calling it on a running thread faults. It runs again
    /// on each CreateThread(). Messages dispatched meanwhile are queued, not lost.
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
    /// owning ThreadXThread may already be destroyed, so it must not touch that object.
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

    /// Eagerly construct internal thread locks and instance registry (called by dmq::Init()).
    static void Init()
    {
        (void)GetWatchdogLock();
        (void)GetInstanceRegistryLock();
        (void)GetInstanceRegistry();
    }

#if defined(DMQ_DATABUS_TOOLS)
    /// @brief Capture and reset windowed statistics.
    ThreadStats SnapshotStats();
#endif

private:
    ThreadXThread(const ThreadXThread&) = delete;
    ThreadXThread& operator=(const ThreadXThread&) = delete;

    /// Entry point for the thread
    static void Process(ULONG instance);

    // Run loop called by Process
    void Run();

    /// @brief Registry mapping a ThreadX TX_THREAD control block back to its
    /// owning ThreadXThread instance.
    /// @details ThreadX's tx_thread_create() entry_input parameter is a
    /// ULONG, which cannot safely carry a 64-bit 'this' pointer on hosts
    /// where ULONG is 32 bits (e.g. this Linux/GNU simulation port) --
    /// reinterpret_cast<ULONG>(this) would truncate it. Process() instead
    /// looks up 'this' via tx_thread_identify() against this registry.
    /// Entries are added before tx_thread_resume() is called, so Process()
    /// can never observe a not-yet-registered thread.
    static dmq::xmap<TX_THREAD*, ThreadXThread*>& GetInstanceRegistry();
    static dmq::RecursiveMutex& GetInstanceRegistryLock();

    /// Stop watchdog checks of this thread (exit, failed create).
    void DisarmWatchdog();

    /// Free stack in bytes: the untouched fill pattern at the stack's low end
    uint32_t MeasureStackFree() const;

    /// Get registry head using the "Immortal" Pattern
    static ThreadXThread*& GetWatchdogHead();

    /// Get registry lock using the "Immortal" Pattern
    static dmq::RecursiveMutex& GetWatchdogLock();

    const dmq::xstring THREAD_NAME;
    const dmq::xstring CPU_NAME;
    const size_t m_queueSize; // Stored queue size
    const FullPolicy FULL_POLICY;
    const dmq::Duration m_dispatchTimeout;
    UINT m_priority;    // Stored priority

    // ThreadX Control Blocks
    TX_THREAD m_thread;
    ThreadXDelegateQueue m_queue;

    // Optional handler invoked when a message is dropped (FullPolicy::DROP or TIMEOUT)
    dmq::UnicastDelegate<void(size_t)> m_droppedHandler;

    // Optional handlers invoked on the worker thread at start, exit and when idle
    dmq::UnicastDelegate<void()> m_startHandler;
    uint32_t m_coreMask = 0;  // SetCoreAffinity(); 0 = any core
    dmq::UnicastDelegate<void()> m_exitHandler;
    dmq::UnicastDelegate<void()> m_idleHandler;
    dmq::Duration m_idleInterval = dmq::Duration::zero();
    TX_SEMAPHORE m_exitSem; // Semaphore to signal thread completion
    TX_SEMAPHORE m_startSem; // Put by Run() once the start handler has run
    bool m_startSync = false; // CreateThread() waits for the start handler (called from a thread)
    std::atomic<bool> m_exit = false;

    // Optional start gate (SetStartGate()): its state, and whether the thread is
    // held at it (the watchdog doesn't report a thread waiting by design)
    StartGateClient m_startGate;
    // Closed while the thread isn't running: DispatchDelegate() refuses posts,
    // and ExitThread() waits out the ones in progress before deleting the queue
    detail::DispatchGate m_gate;
    // Open while SetThreadPriority() may change the running thread's priority:
    // ExitThread() closes it, and waits for a change in progress, before the
    // control block is deleted
    detail::DispatchGate m_priorityGate;
    std::atomic<bool> m_discard = false; // ExitPolicy::DISCARD: cancel queued messages instead of invoking
    uint32_t m_discardedAtExit = 0;      // Messages Run() canceled under m_discard; written by the thread, reported by ExitThread()
    bool* m_selfExitPtr = nullptr;

    // Set when ExitThread() is called from this thread itself (see ExitThread()):
    // the cleanup is then deferred to a later ExitThread() from another thread.
    std::atomic<bool> m_selfExited{false};

    // Messages finished: progress for the bounded waits (HangGuard.h), which
    // restart their limit while it moves. Written only by the thread itself
    // (a plain store, no read-modify-write).
    std::atomic<uint32_t> m_progress{ 0 };

    // Stack memory required by ThreadX (Managed by RAII)
    // Using ULONG[] ensures correct alignment for the ThreadX stack
    std::unique_ptr<ULONG[]> m_stackMemory;
    // SetStackMem(): the application's stack, or nullptr (m_stackMemory)
    void* m_stackMem = nullptr;
    uint32_t m_stackMemSize = 0;
    std::atomic<uint32_t> m_stackBytes{0};     // GetStackSize()
    detail::StackWatermark m_stackWatermark;   // GetStackFreeMin()

    // Configurable stack size (bytes)
    static const ULONG STACK_SIZE = static_cast<ULONG>(dmq::THREADX_STACK_BYTES); // DMQ_THREADX_STACK_BYTES

    // Timeout and heartbeat (port/os/common/ThreadWatchdog.h)
    detail::ThreadWatchdog m_watchdog;
    ThreadXThread* m_watchdogNext = nullptr;

#if defined(DMQ_DATABUS_TOOLS)
    TX_MUTEX m_statMutex; // Mutex to protect statistics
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
/// keeps compiling unchanged against the ThreadX port.
using Thread = ThreadXThread;

} // namespace dmq::os

#endif // DMQ_THREAD_THREADX_H
