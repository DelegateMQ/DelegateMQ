#ifndef DMQ_THREAD_FREERTOS_H
#define DMQ_THREAD_FREERTOS_H

/// @file FreeRTOSThread.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2025.
///
/// @brief FreeRTOS implementation of the DelegateMQ IThread interface.
///
/// @details
/// This class provides a concrete implementation of the `IThread` interface using 
/// FreeRTOS primitives (Tasks and Queues). It enables DelegateMQ to dispatch 
/// asynchronous delegates to a dedicated FreeRTOS task.
///
/// @note This implementation is a basic port. For reference, the stdlib and win32
/// implementations provide additional features:
/// 1. Synchronized Startup: CreateThread() blocks until the worker thread is ready.
///
/// **Key Features:**
/// * **Task Integration:** Wraps a FreeRTOS `xTaskCreate` call to establish a
///   dedicated worker loop.
/// * **FullPolicy Support:** Configurable back-pressure (DROP or TIMEOUT) when the
///   message queue is full.
/// * **Priority Support:** NORMAL and URGENT priorities, as two FIFO queue lanes drained
///   URGENT first, so same-priority messages keep dispatch order (see
///   `FreeRTOSDelegateQueue` for why one queue + `xQueueSendToFront()` is wrong).
/// * **Queue-Based Dispatch:** Uses `FreeRTOSDelegateQueue` (a thin RAII wrapper
///   around a FreeRTOS `QueueHandle_t`) to receive and process incoming delegate
///   messages in a thread-safe manner.
/// * **Thread Identification:** Implements `GetThreadId()` using `TaskHandle_t`
///   to ensure correct thread context checks (used by `AsyncInvoke` optimizations).
/// * **Graceful Shutdown:** Provides mechanisms (`ExitThread`) to cleanup resources,
///   though typical embedded tasks often run forever.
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
#include "FreeRTOSDelegateQueue.h"
#include "FreeRTOSHeaders.h"
#include <string>
#include <memory>
#include <atomic>
#include <new>
#include <optional>

namespace dmq::os {

/// @brief Policy applied when the FreeRTOS task queue is full (see dmq::FullPolicy
/// in DelegateOpt.h for the canonical definition, shared by every dmq::os::Thread port).
/// DROP/FAULT map to xQueueSend() with timeout 0; TIMEOUT to a finite timeout.
/// FAULT is the default. For embedded targets where the caller may be an ISR or
/// high-priority task, consider DROP to avoid blocking at an unsafe context.
using FullPolicy = dmq::FullPolicy;

/// @brief What ExitThread() does with queued messages. See dmq::ExitPolicy in DelegateOpt.h.
using ExitPolicy = dmq::ExitPolicy;

class FreeRTOSThread : public dmq::IThread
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
    /// @param threadName Name for the FreeRTOS task
    /// @param maxQueueSize Max number of messages in queue (0 = Default dmq::DEFAULT_QUEUE_SIZE)
    /// @param fullPolicy Action when queue is full: FAULT (default), DROP, or TIMEOUT.
    /// @param dispatchTimeout Duration to wait before giving up when policy is TIMEOUT.
    /// @param cpuName Optional CPU/Core name grouping for monitoring tools.
    FreeRTOSThread(const char* threadName, size_t maxQueueSize = 0, FullPolicy fullPolicy = FullPolicy::FAULT,
           dmq::Duration dispatchTimeout = dmq::DEFAULT_DISPATCH_TIMEOUT, const char* cpuName = "");

    FreeRTOSThread(const std::string& threadName, size_t maxQueueSize = 0, FullPolicy fullPolicy = FullPolicy::FAULT,
           dmq::Duration dispatchTimeout = dmq::DEFAULT_DISPATCH_TIMEOUT, const std::string& cpuName = "")
        : FreeRTOSThread(threadName.c_str(), maxQueueSize, fullPolicy, dispatchTimeout, cpuName.c_str()) {}

    /// Destructor
    ~FreeRTOSThread();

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

    /// @return true from CreateThread() until ExitThread() (from any thread,
    /// this one too) has finished with it
    bool IsThreadCreated() const { return m_thread != nullptr; }

    /// Shut down the worker thread.
    /// @param[in] policy - DRAIN (default) invokes every message queued before this
    ///   call first; DISCARD invokes only the message already running and cancels
    ///   the rest (see dmq::ExitPolicy). Called from the thread's own message
    ///   handler (a self-exit), queued messages are always discarded.
    void ExitThread(ExitPolicy policy = ExitPolicy::DRAIN);

    /// Get the ID of this thread instance
    TaskHandle_t GetThreadId();

    /// Get the ID of the currently executing thread
    static TaskHandle_t GetCurrentThreadId();

    /// Returns true if the calling thread is this thread
    virtual bool IsCurrentThread() override;

    /// Get thread name
    dmq::xstring GetThreadName() { return THREAD_NAME; }

    /// Get current queue size
    size_t GetQueueSize();

    /// The task's stack size in bytes: DMQ_FREERTOS_STACK_WORDS or SetStackMem()'s
    /// size, times sizeof(StackType_t).
    uint32_t GetStackSize() const { return m_stackSize * static_cast<uint32_t>(sizeof(StackType_t)); }

    /// The least free stack the task has had, in bytes (its high-water mark):
    /// how close it came to overflowing. Callable from any thread, also after the
    /// task has exited (its last value). dmq::STACK_UNKNOWN before CreateThread(),
    /// or without INCLUDE_uxTaskGetStackHighWaterMark in FreeRTOSConfig.h.
    uint32_t GetStackFreeMin();

    /// Sleep for a duration.
    /// @param[in] timeout - the duration to sleep.
    static void Sleep(dmq::Duration timeout);

    /// Set the priority as a portable band (port/os/common/ThreadPriority.h),
    /// placed across this kernel's range, or where DMQ_PRIORITY_BAND_* in the
    /// config puts it. Can be called before or after CreateThread().
    /// @param band the band
    /// @param step native levels within the band: +1 more urgent, -1 less.
    /// A step that would reach the next band faults (DMQ_ASSERT).
    /// @return true
    bool SetPriority(dmq::os::ThreadPriority band, int step = 0);

    /// Set the FreeRTOS Task Priority.
    /// Can be called before or after CreateThread(); after it needs
    /// INCLUDE_vTaskPrioritySet in FreeRTOSConfig.h, and faults without it.
    /// @param priority FreeRTOS priority level (0 to configMAX_PRIORITIES-1)
    /// @return false if priority is out of range (FreeRTOS would clamp it to
    /// configMAX_PRIORITIES-1); nothing is changed then.
    bool SetThreadPriority(int priority);

    /// The task's priority: the last one SetThreadPriority() accepted, or the
    /// default (DMQ_FREERTOS_THREAD_PRIORITY)
    int GetThreadPriority() const { return m_priority; }

    /// Optional: Provide a static buffer for the task stack to avoid Heap usage.
    /// The task's control block is then in this object (xTaskCreateStatic()).
    /// Call before CreateThread(). Needs configSUPPORT_STATIC_ALLOCATION == 1.
    /// @param stackBuffer Pointer to a buffer of type StackType_t.
    /// nullptr goes back to a heap stack of DMQ_FREERTOS_STACK_WORDS. On SMP
    /// FreeRTOS (ESP-IDF, configNUMBER_OF_CORES > 1) a static stack also needs
    /// INCLUDE_eTaskGetState, to delete the task only once it's off its core;
    /// without it this faults.
    /// @param stackSizeInWords Size of the buffer in StackType_t units: words on
    /// mainline FreeRTOS (4 bytes on a 32-bit MCU), but BYTES on ESP-IDF, where
    /// StackType_t is uint8_t. 4096 is a 16 KB stack on an STM32 and 4 KB on an
    /// ESP32. The same holds for DMQ_FREERTOS_STACK_WORDS.
    /// @note With a static stack, deleting this Thread from its own callback
    /// faults (DMQ_ASSERT): the task still runs on the control block in this
    /// object. Exit it from its callback, and delete it from another task.
    void SetStackMem(StackType_t* stackBuffer, uint32_t stackSizeInWords);

    /// Bytes SetQueueMem() needs for a queue of maxQueueSize messages (the
    /// constructor's; 0 is dmq::DEFAULT_QUEUE_SIZE, as there): two lanes of pointers.
    static constexpr size_t QueueMemSize(size_t maxQueueSize = 0)
    {
        return FreeRTOSDelegateQueue::MemSize(maxQueueSize == 0 ? dmq::DEFAULT_QUEUE_SIZE : maxQueueSize);
    }

    /// Optional: Provide a static buffer for the message queue to avoid Heap
    /// usage. With SetStackMem() as well, CreateThread() takes nothing from the
    /// FreeRTOS heap, so the thread works with configSUPPORT_DYNAMIC_ALLOCATION
    /// == 0, where both are required. Call before CreateThread().
    /// Needs configSUPPORT_STATIC_ALLOCATION == 1.
    /// @code
    /// static StackType_t stack[1024];
    /// static uint8_t queueMem[dmq::os::Thread::QueueMemSize(16)];
    /// dmq::os::Thread worker("Worker", 16);
    /// worker.SetStackMem(stack, 1024);
    /// worker.SetQueueMem(queueMem, sizeof(queueMem));
    /// @endcode
    /// @param queueBuffer at least QueueMemSize(maxQueueSize) bytes, outliving the thread
    /// @param bytes its size; too small for maxQueueSize faults here
    void SetQueueMem(uint8_t* queueBuffer, size_t bytes);

    // IThread Interface Implementation
    virtual bool DispatchDelegate(std::shared_ptr<dmq::DelegateMsg> msg) override;

    /// @brief Register a handler invoked when DispatchDelegate() drops a message:
    /// under FullPolicy::DROP (queue full, discarded immediately) or
    /// FullPolicy::TIMEOUT (queue stayed full for dispatchTimeout, discarded).
    /// Optional; unset by default. Called synchronously on the calling (producer)
    /// thread, with the queue depth at the time of the drop.
    void SetDroppedHandler(const dmq::UnicastDelegate<void(size_t)>& handler) { m_droppedHandler = handler; }
    void SetDroppedHandler(dmq::UnicastDelegate<void(size_t)>&& handler) { m_droppedHandler = std::move(handler); }
    /// Run the task only on the cores in coreMask: bit 0 = core 0, bit 1 = core 1,
    /// ... 0 (the default) = any core. Call before CreateThread(); the core is
    /// chosen when the task is created and can't change after.
    /// - ESP-IDF: xTaskCreatePinnedToCore(). It pins to one core or allows any, so
    ///   coreMask must name one core, or all of them.
    /// - FreeRTOS SMP (configNUMBER_OF_CORES > 1, configUSE_CORE_AFFINITY = 1):
    ///   xTaskCreateAffinitySet() with the mask as is.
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
    /// owning FreeRTOSThread may already be destroyed, so it must not touch that object.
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

    /// @brief Check all registered threads for watchdog expiration.
    /// @details Call this from the highest-priority task in the system.
    static void WatchdogCheckAll();

    /// Eagerly construct internal thread locks (called by dmq::Init()).
    static void Init() { (void)GetWatchdogLock(); }

#if defined(DMQ_DATABUS_TOOLS)
    /// @brief Capture and reset windowed statistics.
    ThreadStats SnapshotStats();
#endif

private:
    FreeRTOSThread(const FreeRTOSThread&) = delete;
    FreeRTOSThread& operator=(const FreeRTOSThread&) = delete;

    /// Entry point for the thread
    static void Process(void* instance);

    // Run loop called by Process
    void Run();

    /// Free stack of task (nullptr: the calling task) in bytes, or STACK_UNKNOWN
    static uint32_t MeasureStackFree(TaskHandle_t task);

    /// Record the task's final stack reading; on this task, before it can exit
    void FinishStackWatermark();

    /// Create a binary semaphore, in sem's storage when static allocation is on
    static SemaphoreHandle_t CreateBinarySem(StaticSemaphore_t* storage);

    /// Wait for a static task to leave Run() and park (see Process()), then
    /// delete it, so its control block and stack can be reused or freed
    void ReapStaticTask(TaskHandle_t task);

    /// Stop watchdog checks of this thread (exit, failed create).
    void DisarmWatchdog();

    /// Get registry head using the "Immortal" Pattern
    static FreeRTOSThread*& GetWatchdogHead()
    {
        static FreeRTOSThread* head = nullptr;
        return head;
    }

    /// Get registry lock using the "Immortal" Pattern
    static dmq::RecursiveMutex& GetWatchdogLock()
    {
        static dmq::detail::Immortal<dmq::RecursiveMutex> s_lock;
        return s_lock.Get();
    }

    const dmq::xstring THREAD_NAME;
    const dmq::xstring CPU_NAME;
    const FullPolicy FULL_POLICY;
    const dmq::Duration m_dispatchTimeout;
    size_t m_queueSize;
    int m_priority;

    // Atomic: another task polls it (IsThreadCreated()) while a self-exit clears it
    std::atomic<TaskHandle_t> m_thread{nullptr};
    FreeRTOSDelegateQueue m_queue;

    // Optional handler invoked when a message is dropped (FullPolicy::DROP or TIMEOUT)
    dmq::UnicastDelegate<void(size_t)> m_droppedHandler;

    // Optional handlers invoked on the worker thread at start, exit and when idle
    dmq::UnicastDelegate<void()> m_startHandler;
    uint32_t m_coreMask = 0;  // SetCoreAffinity(); 0 = any core
    dmq::UnicastDelegate<void()> m_exitHandler;
    dmq::UnicastDelegate<void()> m_idleHandler;
    dmq::Duration m_idleInterval = dmq::Duration::zero();
    SemaphoreHandle_t m_exitSem = nullptr; // Synchronization for safe destruction
    SemaphoreHandle_t m_startSem = nullptr; // Given by Run() once the start handler has run
    bool m_startSync = false; // CreateThread() waits for the start handler (scheduler running)
    std::atomic<bool> m_exit = false;
    std::atomic<bool> m_discard = false; // ExitPolicy::DISCARD: cancel queued messages instead of invoking
    uint32_t m_discardedAtExit = 0;      // Messages Run() canceled under m_discard; written by the thread, reported by ExitThread()
    bool* m_selfExitPtr = nullptr;

    // Static allocation support
    StackType_t* m_stackBuffer = nullptr;
    uint32_t m_stackSize = dmq::FREERTOS_STACK_WORDS; // Default size (words), see DMQ_FREERTOS_STACK_WORDS
#if (configSUPPORT_STATIC_ALLOCATION == 1)
    StaticTask_t m_tcb;          // TCB storage for static creation
    StaticSemaphore_t m_exitSemBuf;     // m_exitSem and m_startSem, in this object
    StaticSemaphore_t m_startSemBuf;
#endif
    // The task was created with SetStackMem()'s stack (xTaskCreateStatic()). It
    // runs on m_tcb, so it doesn't delete itself: once Run() returns it parks,
    // and ExitThread() (or, after a self-exit, the next CreateThread() or the
    // destructor) deletes it from another task, after which m_tcb and the
    // stack are free again.
    bool m_staticTask = false;
    std::atomic<bool> m_taskParked{false};  // the static task has left Run() for good

    // Messages finished: progress for the bounded waits (HangGuard.h), which
    // restart their limit while it moves. Written only by the task itself
    // (a plain store, no read-modify-write).
    std::atomic<uint32_t> m_progress{ 0 };
    TaskHandle_t m_parkedTask = nullptr;    // a static task that exited itself, not yet deleted
    detail::StackWatermark m_stackWatermark;   // GetStackFreeMin()

    // Timeout and heartbeat (port/os/common/ThreadWatchdog.h)
    detail::ThreadWatchdog m_watchdog;

    // Optional start gate (SetStartGate())
    StartGateClient m_startGate;
    // Closed while the thread isn't running: DispatchDelegate() refuses posts,
    // and ExitThread() waits out the ones in progress before deleting the queue
    detail::DispatchGate m_gate;
    // Open while SetThreadPriority() may change the running task's priority:
    // ExitThread() closes it, and waits for a change in progress, before the
    // task can end and its handle go stale
    detail::DispatchGate m_priorityGate;
    FreeRTOSThread* m_watchdogNext = nullptr;

#if defined(DMQ_DATABUS_TOOLS)
    // Monitoring statistics members
    std::atomic<size_t> m_queueDepthMaxWindow{0};
    std::atomic<size_t> m_queueDepthMaxAll{0};

    // Use a mutex to protect 64-bit stats on 32-bit platforms without libatomic
    dmq::RecursiveMutex m_statsLock;
    int64_t m_latencyTotalWindow{0};
    uint32_t m_latencyCountWindow{0};
    int64_t m_latencyMaxWindow{0};
    int64_t m_latencyMaxAll{0};

    int64_t m_invokeTotalWindow{0};
    uint32_t m_invokeCountWindow{0};
    int64_t m_invokeMaxWindow{0};
    int64_t m_invokeMaxAll{0};

    uint64_t m_dispatchCountAll{0};
#endif
};

/// @brief Backward-compatible name: existing code referencing dmq::os::Thread
/// keeps compiling unchanged against the FreeRTOS port.
using Thread = FreeRTOSThread;

} // namespace dmq::os


#endif
