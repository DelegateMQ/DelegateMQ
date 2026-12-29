#ifndef DMQ_THREAD_ZEPHYR_H
#define DMQ_THREAD_ZEPHYR_H

/// @file ZephyrThread.h
/// @brief Zephyr RTOS implementation of the DelegateMQ IThread interface.
///
/// @note This implementation is a basic port. For reference, the stdlib and win32
/// implementations provide additional features:
/// 1. Synchronized Startup: CreateThread() blocks until the worker thread is ready.
///
/// **Key Features:**
/// * **Task Integration:** Wraps `k_thread_create` to establish a dedicated worker loop.
/// * **FullPolicy Support:** Configurable back-pressure (DROP or TIMEOUT) when the
///   message queue is full.
/// * **Priority Support:** NORMAL and URGENT priorities. Since Zephyr's `k_msgq` has
///   no native "send to front", `ZephyrDelegateQueue` keeps two `k_msgq` instances
///   (mirroring the desktop two-deque model) and always drains the URGENT
///   one first -- see ZephyrDelegateQueue.h for the tradeoffs this implies.
/// * **Queue-Based Dispatch:** Uses `ZephyrDelegateQueue` (a thin RAII wrapper
///   around a pair of `k_msgq` instances) to receive and process incoming
///   delegate messages in a thread-safe manner.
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
#include "ZephyrDelegateQueue.h"
#include "delegate-mq/extras/util/Timer.h"
#include <zephyr/kernel.h>
#include <memory>
#include <atomic>
#include <string>
#include <optional>

namespace dmq::os {

/// @brief Policy applied when the thread message queue is full. See dmq::FullPolicy
/// in DelegateOpt.h for the canonical definition, shared by every dmq::os::Thread port.
using FullPolicy = dmq::FullPolicy;

/// @brief What ExitThread() does with queued messages. See dmq::ExitPolicy in DelegateOpt.h.
using ExitPolicy = dmq::ExitPolicy;

class ZephyrThread : public dmq::IThread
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
    static const size_t DEFAULT_QUEUE_SIZE = dmq::DEFAULT_QUEUE_SIZE;

    /// Constructor
    /// @param threadName Name for the Zephyr thread
    /// @param maxQueueSize Max number of messages in queue (0 = Default dmq::DEFAULT_QUEUE_SIZE)
    /// @param fullPolicy Action when queue is full: FAULT (default), DROP, or TIMEOUT.
    /// @param dispatchTimeout Duration to wait before giving up when policy is TIMEOUT.
    /// @param cpuName Optional CPU/Core name grouping for monitoring tools.
    ZephyrThread(const char* threadName, size_t maxQueueSize = 0, FullPolicy fullPolicy = FullPolicy::FAULT,
           dmq::Duration dispatchTimeout = dmq::DEFAULT_DISPATCH_TIMEOUT, const char* cpuName = "");

    ZephyrThread(const std::string& threadName, size_t maxQueueSize = 0, FullPolicy fullPolicy = FullPolicy::FAULT,
           dmq::Duration dispatchTimeout = dmq::DEFAULT_DISPATCH_TIMEOUT, const std::string& cpuName = "")
        : ZephyrThread(threadName.c_str(), maxQueueSize, fullPolicy, dispatchTimeout, cpuName.c_str()) {}

    ~ZephyrThread();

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
    bool IsThreadCreated() const { return m_stackBase != nullptr && !m_selfExited.load(); }

    // Note: k_tid_t is a struct k_thread* in Zephyr
    k_tid_t GetThreadId();
    static k_tid_t GetCurrentThreadId();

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

    /// Set the Zephyr Priority.
    /// Can be called before or after CreateThread().
    /// @return false if priority is outside the application range
    /// (K_HIGHEST_APPLICATION_THREAD_PRIO to K_LOWEST_APPLICATION_THREAD_PRIO);
    /// nothing is changed then.
    bool SetThreadPriority(int priority);

    /// The thread's priority: the last one SetThreadPriority() accepted, or the
    /// default (K_PRIO_PREEMPT(DMQ_ZEPHYR_THREAD_PRIORITY))
    int GetThreadPriority() const { return m_priority; }

    dmq::xstring GetThreadName() { return THREAD_NAME; }

    /// Get current queue size
    size_t GetQueueSize();

    /// The thread's stack size in bytes: DMQ_ZEPHYR_STACK_BYTES, or SetStackMem()'s.
    uint32_t GetStackSize() const { return m_stackBytes.load(); }

    /// The least free stack the thread has had, in bytes (its high-water mark):
    /// how close it came to overflowing. Callable from any thread, also after the
    /// thread has exited (its last value). Needs CONFIG_INIT_STACKS and
    /// CONFIG_THREAD_STACK_INFO (k_thread_stack_space_get()); otherwise, and
    /// before CreateThread(), dmq::STACK_UNKNOWN.
    uint32_t GetStackFreeMin();

    /// Sleep for a duration.
    /// @param[in] timeout - the duration to sleep.
    static void Sleep(dmq::Duration timeout);

    /// Optional: the thread's stack from the application instead of the heap
    /// (k_aligned_alloc()). Call before CreateThread(); nullptr goes back to a
    /// heap stack of DMQ_ZEPHYR_STACK_BYTES. With SetQueueMem() as well,
    /// CreateThread() takes nothing from the heap.
    /// @code
    /// K_THREAD_STACK_DEFINE(workerStack, 2048);
    /// worker.SetStackMem(workerStack, K_THREAD_STACK_SIZEOF(workerStack));
    /// @endcode
    /// @param stack the stack, defined with K_THREAD_STACK_DEFINE() (its
    ///        alignment and guard), outliving the thread: free to reuse once
    ///        ExitThread() returns (after a self-exit, once a later
    ///        ExitThread(), CreateThread() or SetStackMem() returns)
    /// @param stackSizeBytes K_THREAD_STACK_SIZEOF() of it
    void SetStackMem(k_thread_stack_t* stack, size_t stackSizeBytes);

    /// Bytes SetQueueMem() needs for a queue of maxQueueSize messages (the
    /// constructor's; 0 is dmq::DEFAULT_QUEUE_SIZE, as there): two lanes of one
    /// pointer per message.
    static constexpr size_t QueueMemSize(size_t maxQueueSize = 0)
    {
        return ZephyrDelegateQueue::MemSize(maxQueueSize == 0 ? dmq::DEFAULT_QUEUE_SIZE : maxQueueSize);
    }

    /// Optional: the message queue's storage from the application instead of
    /// the heap. Call before CreateThread(); nullptr goes back to the heap.
    /// @code
    /// alignas(void*) static uint8_t queueMem[dmq::os::Thread::QueueMemSize(16)];
    /// dmq::os::Thread worker("Worker", 16);
    /// worker.SetQueueMem(queueMem, sizeof(queueMem));
    /// @endcode
    /// @param queueBuffer at least QueueMemSize(maxQueueSize) bytes, pointer
    ///        aligned, outliving the thread
    ///        (after a self-exit the queue stays on it until a later
    ///        ExitThread(), CreateThread(), SetStackMem() or SetQueueMem() returns)
    /// @param bytes its size; split evenly between the two lanes
    void SetQueueMem(void* queueBuffer, size_t bytes);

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
    /// Run the thread only on the cores in coreMask: bit 0 = CPU 0, bit 1 = CPU 1,
    /// ... 0 (the default) = any CPU. Call before CreateThread().
    /// - CONFIG_SCHED_CPU_MASK: the thread is created unstarted, given the mask
    ///   (k_thread_cpu_mask_*()), then started.
    /// - Otherwise: only a mask that includes CPU 0.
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
    /// owning ZephyrThread may already be destroyed, so it must not touch that object.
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
    ZephyrThread(const ZephyrThread&) = delete;
    ZephyrThread& operator=(const ZephyrThread&) = delete;

    // ZephyrThread entry point
    static void Process(void* p1, void* p2, void* p3);
    void Run();

    /// Stop watchdog checks of this thread (exit, failed create).
    void DisarmWatchdog();

    /// Free stack in bytes (k_thread_stack_space_get()), or STACK_UNKNOWN
    uint32_t MeasureStackFree();

    /// Get registry head using the "Immortal" Pattern
    static ZephyrThread*& GetWatchdogHead();

    /// Get registry lock using the "Immortal" Pattern
    static dmq::RecursiveMutex& GetWatchdogLock();

    const dmq::xstring THREAD_NAME;
    const dmq::xstring CPU_NAME;
    const size_t m_queueSize;
    const FullPolicy FULL_POLICY;
    const dmq::Duration m_dispatchTimeout;
    int m_priority;

    // Zephyr Kernel Objects
    struct k_thread m_thread;
    ZephyrDelegateQueue m_queue;

    // Optional handler invoked when a message is dropped (FullPolicy::DROP or TIMEOUT)
    dmq::UnicastDelegate<void(size_t)> m_droppedHandler;

    // Optional handlers invoked on the worker thread at start, exit and when idle
    dmq::UnicastDelegate<void()> m_startHandler;
    uint32_t m_coreMask = 0;  // SetCoreAffinity(); 0 = any CPU
    dmq::UnicastDelegate<void()> m_exitHandler;
    dmq::UnicastDelegate<void()> m_idleHandler;
    dmq::Duration m_idleInterval = dmq::Duration::zero();
    struct k_sem m_exitSem; // Semaphore to signal thread completion
    struct k_sem m_startSem; // Given by Run() once the start handler has run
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
    // thread can end
    detail::DispatchGate m_priorityGate;
    std::atomic<bool> m_discard = false; // ExitPolicy::DISCARD: cancel queued messages instead of invoking
    uint32_t m_discardedAtExit = 0;      // Messages Run() canceled under m_discard; written by the thread, reported by ExitThread()
    bool* m_selfExitPtr = nullptr;

    // Set when the thread terminates itself (ExitThread() called from within
    // its own dispatched callback). A self-exiting thread cannot join or free
    // its own stack, so a later ExitThread() call (typically from ~ZephyrThread(),
    // made from a different thread context) checks this to skip the
    // message-send/semaphore handshake and go straight to the k_thread_join()
    // + stack-free cleanup instead.
    std::atomic<bool> m_selfExited = false;

    // Messages finished: progress for the bounded waits (HangGuard.h), which
    // restart their limit while it moves. Written only by the thread itself
    // (a plain store, no read-modify-write).
    std::atomic<uint32_t> m_progress{ 0 };

    // Custom deleter for Zephyr kernel memory (wraps k_free)
    using ZephyrDeleter = void(*)(void*);

    // Dynamically allocated stack, managed by unique_ptr but allocated via
    // k_aligned_alloc and freed via k_free; null with SetStackMem()
    std::unique_ptr<char, ZephyrDeleter> m_stackMemory{nullptr, k_free};
    // The running thread's stack (m_stackMemory or SetStackMem()'s): the
    // "is thread created" sentinel checked throughout this class
    k_thread_stack_t* m_stackBase = nullptr;
    // SetStackMem(): the application's stack, or nullptr
    k_thread_stack_t* m_stackMem = nullptr;
    size_t m_stackMemSize = 0;
    std::atomic<uint32_t> m_stackBytes{static_cast<uint32_t>(dmq::ZEPHYR_STACK_BYTES)};   // GetStackSize()
    detail::StackWatermark m_stackWatermark;   // GetStackFreeMin()

    // Stack size in bytes
    static const size_t STACK_SIZE = dmq::ZEPHYR_STACK_BYTES; // DMQ_ZEPHYR_STACK_BYTES

    // Timeout and heartbeat (port/os/common/ThreadWatchdog.h)
    detail::ThreadWatchdog m_watchdog;
    ZephyrThread* m_watchdogNext = nullptr;

#if defined(DMQ_DATABUS_TOOLS)
    struct k_mutex m_statMutex; // Mutex to protect statistics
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
/// keeps compiling unchanged against the Zephyr port.
using Thread = ZephyrThread;

} // namespace dmq::os

#endif // DMQ_THREAD_ZEPHYR_H
