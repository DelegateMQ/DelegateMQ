#ifndef DMQ_QT_THREAD_H
#define DMQ_QT_THREAD_H

/// @file QtThread.h
/// @brief Qt implementation of the DelegateMQ IThread interface.
///
/// @note No message priority: dmq::Priority is ignored, and messages run in the
/// order they were dispatched (one queue). The other thread ports process
/// Priority::URGENT messages before NORMAL ones.
///
/// **Key Features:**
/// * **QThread Integration:** Wraps `QThread` and uses a Worker object to execute
///   delegates in the target thread's event loop. Messages wait in the
///   QtThread's own queue; a queued signal per message wakes the Worker to take
///   the next one, so a message never sits where ExitThread() can't cancel it.
/// * **FullPolicy Support:** Configurable back-pressure (FAULT, DROP or TIMEOUT) using
///   `QMutex` and `QWaitCondition`.
/// * **Signal/Slot Dispatch:** Uses Qt's meta-object system to bridge delegate
///   execution across thread boundaries.
/// * **Watchdog Integration:** Optional heartbeat mechanism detects stalled or deadlocked
///   threads. Enable by passing a timeout to CreateThread(). Requires
///   Thread::WatchdogCheckAll() to be called periodically from a context that can preempt
///   watched threads -- the highest-priority thread in the system, not an ISR.
/// * **Start Gate:** Optional `SetStartGate(StartGate*)`, called before `CreateThread()`,
///   holds the thread ready but processing no messages, at any priority, until
///   `StartGate::Open()` releases every thread sharing the gate at once.
///

#include "delegate-mq/delegate/IThread.h"
#include "delegate-mq/delegate/UnicastDelegate.h"
#include "delegate-mq/port/os/common/StartGate.h"
#include "delegate-mq/port/os/common/ThreadPriority.h"
#include "delegate-mq/port/os/common/DesktopPriorityState.h"
#include "delegate-mq/port/os/common/ThreadWatchdog.h"
#include <QThread>
#include <QObject>
#include <QMutex>
#include <QWaitCondition>
#include <QSemaphore>
#include <QTimer>
#include <memory>
#include <atomic>
#include <deque>
#include <optional>
#include <string>

namespace dmq::os {

/// @brief Policy applied when the thread message queue is full. See dmq::FullPolicy
/// in DelegateOpt.h for the canonical definition, shared by every dmq::os::Thread port.
using FullPolicy = dmq::FullPolicy;

/// @brief What ExitThread() does with queued messages. See dmq::ExitPolicy in DelegateOpt.h.
using ExitPolicy = dmq::ExitPolicy;

// ----------------------------------------------------------------------------
// Worker Object
// Lives on the target QThread and executes the slots
// ----------------------------------------------------------------------------
class QtThread;
class Worker : public QObject
{
    Q_OBJECT
public:
    Worker(QtThread* thread, const char* threadName) : m_thread(thread) { m_name.Set(threadName); }

    /// Detach from the QtThread on a self-exit: the event loop may outlive it.
    /// On the worker's thread.
    void ClearThread() { m_thread = nullptr; }
    bool HasThread() const { return m_thread != nullptr; }   ///< On the worker's thread

    /// Start the idle countdown. Must be called on the worker's thread.
    void StartIdleTimer(const dmq::UnicastDelegate<void()>& handler, dmq::Duration interval);

    /// Refresh the watchdog heartbeat every `interval` while the event loop is
    /// idle. Must be called on the worker's thread.
    void StartHeartbeat(dmq::Duration interval);

    /// Refresh the watchdog heartbeat now, if the QtThread still exists. On the
    /// worker's thread.
    void Heartbeat();
    /// Progress for ExitThread()'s bounded waits (HangGuard.h): a message, or
    /// the exit handler about to run. No-op after a self-exit (the QtThread
    /// may be gone).
    void NoteProgress();

    /// Register `thread` for dmq::ThisThread::GetCurrent() until EndCurrentScope().
    /// Both must be called on the worker's thread.
    void BeginCurrentScope(dmq::IThread* thread) { m_currentScope.emplace(thread); }
    void EndCurrentScope() { m_currentScope.reset(); }

    /// Take no more messages from the QtThread's queue: ExitThread() cancels
    /// what is left once the thread has ended. Set by ExitThread() (a self-exit
    /// while another call drains), or by the start lambda when the start gate
    /// stayed closed.
    void SetDiscard(bool discard) { m_discard.store(discard); }

    /// ExitThread() was requested: the idle handler no longer runs. Set by
    /// ExitThread() from any thread, before it queues the event loop's quit.
    void SetExiting() { m_exiting.store(true); }

public slots:
    /// One dispatched message is waiting: take it from the QtThread and run it
    void OnDispatch();

private:
    QtThread* m_thread;
    dmq::ErrorName m_name;   // for logs, also once m_thread is cleared
    const char* Name() const;   // m_name, or "" if none

    // Idle handler copy and its single-shot timer, restarted by every message.
    // Created on the worker's thread by StartIdleTimer(); null if no idle handler.
    void RunIdle();
    dmq::UnicastDelegate<void()> m_idleHandler;
    QTimer* m_idleTimer = nullptr;
    dmq::Duration m_idleInterval{};
    dmq::TimePoint m_idleLastRun{};   // last idle handler run, or StartIdleTimer()

    // Watchdog heartbeat: refreshes the alive timestamp while the event loop is
    // idle. Created by StartHeartbeat(); null if the thread has no watchdog.
    QTimer* m_heartbeatTimer = nullptr;

    // Held for the life of the event loop: a Qt worker has no loop stack frame
    std::optional<dmq::CurrentThreadScope> m_currentScope;

    std::atomic<bool> m_discard{ false };
    std::atomic<bool> m_exiting{ false };
};

class QtThread : public QObject, public dmq::IThread
{
    Q_OBJECT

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

    /// Default queue size if 0 is passed. Qt is desktop-only, so it uses the
    /// desktop cap like the stdlib/Win32/POSIX ports, not the RTOS default.
    static const size_t DEFAULT_QUEUE_SIZE = dmq::THREAD_DESKTOP_QUEUE_SIZE;

    /// Constructor
    /// @param threadName Name for debugging (QObject::objectName)
    /// @param maxQueueSize Max number of messages in queue (0 = Default dmq::THREAD_DESKTOP_QUEUE_SIZE)
    /// @param fullPolicy Action when queue is full: FAULT (default), DROP, or TIMEOUT.
    /// @param dispatchTimeout Duration to wait before giving up when policy is TIMEOUT.
    /// @param cpuName Optional CPU/Core name grouping for monitoring tools.
    QtThread(const char* threadName, size_t maxQueueSize = 0, FullPolicy fullPolicy = FullPolicy::FAULT,
           dmq::Duration dispatchTimeout = dmq::DEFAULT_DISPATCH_TIMEOUT, const char* cpuName = "");

    QtThread(const std::string& threadName, size_t maxQueueSize = 0, FullPolicy fullPolicy = FullPolicy::FAULT,
           dmq::Duration dispatchTimeout = dmq::DEFAULT_DISPATCH_TIMEOUT, const std::string& cpuName = "")
        : QtThread(threadName.c_str(), maxQueueSize, fullPolicy, dispatchTimeout, cpuName.c_str()) {}

    /// Destructor
    ~QtThread();

    /// Create and start the internal QThread. If watchdogTimeout value
    /// provided, the maximum watchdog interval is used. Otherwise no watchdog.
    /// @param[in] watchdogTimeout - optional watchdog timeout; std::nullopt or zero
    ///   for none. Faults if negative, above dmq::os::WATCHDOG_MAX_TIMEOUT_MS, or
    ///   shorter than DMQ_WATCHDOG_HEARTBEAT_DIVISOR + 2 kernel ticks. Watching
    ///   starts after the start handler and start gate (port/os/common/ThreadWatchdog.h).
    /// @return TRUE if thread is created. FALSE otherwise.
    bool CreateThread(std::optional<dmq::Duration> watchdogTimeout = std::nullopt);

    /// Shut down the worker thread.
    /// @param[in] policy - DRAIN (default) invokes every message queued before this
    ///   call first; DISCARD invokes only the message already running and cancels
    ///   the rest (see dmq::ExitPolicy). Called from the thread's own message
    ///   handler (a self-exit), queued messages are always discarded.
    void ExitThread(ExitPolicy policy = ExitPolicy::DRAIN);

    /// @return true from CreateThread() until ExitThread() (from any thread,
    /// this one too) has finished with it
    bool IsThreadCreated() const { return m_created.load(); }

    /// Get the QThread pointer (used as the ID): nullptr when the thread isn't
    /// running
    QThread* GetThreadId();

    /// Get the current executing QThread pointer
    static QThread* GetCurrentThreadId();

    /// Returns true if the calling thread is this thread
    virtual bool IsCurrentThread() override;

    dmq::xstring GetThreadName() const { return m_threadName; }

    /// Get current queue size
    size_t GetQueueSize() const { return m_queueSize.load(); }

    /// Stack size and high-water mark: not tracked on the desktop ports, so
    /// always dmq::STACK_UNKNOWN. On an RTOS port they report the thread's
    /// stack size and the least free stack it has had, in bytes.
    uint32_t GetStackSize() const { return dmq::STACK_UNKNOWN; }
    uint32_t GetStackFreeMin() const { return dmq::STACK_UNKNOWN; }

    /// Sleep for a duration.
    /// @param[in] timeout - the duration to sleep.
    static void Sleep(dmq::Duration timeout);

    // IThread Interface Implementation
    virtual bool DispatchDelegate(std::shared_ptr<dmq::DelegateMsg> msg) override;

    /// @brief Register a handler invoked when DispatchDelegate() drops a message:
    /// under FullPolicy::DROP (queue full, discarded immediately) or
    /// FullPolicy::TIMEOUT (queue stayed full for dispatchTimeout, discarded).
    /// Optional; unset by default. Called synchronously on the calling (producer)
    /// thread, with the queue depth at the time of the drop.
    /// @note Set it before CreateThread(): producers read it without a lock, so
    /// changing it while other threads post is a data race.
    void SetDroppedHandler(const dmq::UnicastDelegate<void(size_t)>& handler) { m_droppedHandler = handler; }
    void SetDroppedHandler(dmq::UnicastDelegate<void(size_t)>&& handler) { m_droppedHandler = std::move(handler); }

    /// Run the thread only on the cores in coreMask: bit 0 = core 0, bit 1 = core 1,
    /// ... 0 (the default) = any core. Call before CreateThread().
    /// The thread pins itself as it starts, before the start handler
    /// (SetThreadAffinityMask() on Windows, pthread_setaffinity_np() on Linux).
    /// A mask the OS rejects faults (DMQ_ASSERT); macOS supports only 0.
    void SetCoreAffinity(uint32_t coreMask) { DMQ_ASSERT_TRUE(!m_thread); m_coreMask = coreMask; }
    uint32_t GetCoreAffinity() const { return m_coreMask; }

    /// Set the priority as a portable band (port/os/common/ThreadPriority.h),
    /// mapped to the OS's thread priorities (DesktopPriority.h). Can be called
    /// before or after CreateThread(); set before, it applies as the thread
    /// starts, and an OS refusal then is reported (THREAD/PRIORITY_REFUSED,
    /// dmq::SetErrorHandler) with the thread left at its default priority.
    /// @param band the band
    /// @param step ignored here (on an RTOS port, native levels within the band)
    /// @return false if the OS refused the running thread's new priority
    /// (Linux: raising it needs CAP_SYS_NICE; macOS: any band but NORMAL)
    /// @note A refused band isn't stored: the next CreateThread() keeps the last
    /// accepted one.
    bool SetPriority(dmq::os::ThreadPriority band, int step = 0);

    /// @brief Register a handler invoked on the worker thread before it processes
    /// any message. Use it for per-thread setup (COM, a language runtime attach,
    /// thread-local state, affinity). CreateThread() returns only after it completes.
    /// @details Must be called while the thread is not running (before CreateThread(),
    /// or after ExitThread()); calling it on a running thread faults. It runs again
    /// on each CreateThread(). Messages dispatched meanwhile are queued, not lost.
    void SetStartHandler(const dmq::UnicastDelegate<void()>& handler) { DMQ_ASSERT_TRUE(!m_thread); m_startHandler = handler; }
    void SetStartHandler(dmq::UnicastDelegate<void()>&& handler) { DMQ_ASSERT_TRUE(!m_thread); m_startHandler = std::move(handler); }

    /// @brief Optional: hold this thread at `gate` once it is created, until
    /// `gate->Open()`. Pass nullptr (the default) to start at once.
    /// @details CreateThread() still runs the start handler and returns when the
    /// thread is ready; the thread then processes nothing, at any priority, until
    /// the gate opens. Use one gate for a group of threads so they all start
    /// together after setup. See port/os/common/StartGate.h. Must be called while
    /// the thread is not running; calling it on a running thread faults.
    void SetStartGate(StartGate* gate) { DMQ_ASSERT_TRUE(!m_thread); m_startGate.Set(gate); }

    /// @brief Register a handler invoked on the worker thread after it processes
    /// its last message, as the thread exits. Use it to undo SetStartHandler() setup.
    /// @details Must be called while the thread is not running; calling it on a
    /// running thread faults. The handler is copied when the thread starts.
    /// ExitThread() from another thread returns after it completes. If the thread
    /// exits itself (ExitThread() from a handler on this thread), it runs after the
    /// owning QtThread may already be destroyed, so it must not touch that object.
    void SetExitHandler(const dmq::UnicastDelegate<void()>& handler) { DMQ_ASSERT_TRUE(!m_thread); m_exitHandler = handler; }
    void SetExitHandler(dmq::UnicastDelegate<void()>&& handler) { DMQ_ASSERT_TRUE(!m_thread); m_exitHandler = std::move(handler); }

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
        DMQ_ASSERT_TRUE(!m_thread);
        DMQ_ASSERT_TRUE(interval > dmq::Duration::zero());
        m_idleHandler = handler;
        m_idleInterval = interval;
    }
    void SetIdleHandler(dmq::UnicastDelegate<void()>&& handler, dmq::Duration interval = dmq::THREAD_IDLE_INTERVAL)
    {
        DMQ_ASSERT_TRUE(!m_thread);
        DMQ_ASSERT_TRUE(interval > dmq::Duration::zero());
        m_idleHandler = std::move(handler);
        m_idleInterval = interval;
    }

    /// @brief Manually update the watchdog alive timestamp.
    /// @details The event loop refreshes the timestamp before each message and idle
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

    /// @brief Internal method for Worker to update invoke stats.
    void UpdateInvokeStats(dmq::HighResClock::duration invokeTime);
#endif

signals:
    // Queued to the Worker once per message pushed to m_queue: wakes it to take one
    void SignalDispatch();

private:
    friend class Worker;

    /// The oldest queued message, or nullptr if none (taken by ExitThread()).
    /// Called by the Worker on the worker thread.
    std::shared_ptr<dmq::DelegateMsg> TakeNext();

    QtThread(const QtThread&) = delete;
    QtThread& operator=(const QtThread&) = delete;

    /// Stop watchdog checks of this thread (exit, failed create).
    void DisarmWatchdog();

    /// Get registry head using the "Immortal" Pattern
    static QtThread*& GetWatchdogHead();

    /// Get registry lock using the "Immortal" Pattern
    static dmq::RecursiveMutex& GetWatchdogLock();

    const dmq::xstring m_threadName;
    const dmq::xstring m_cpuName;
    const size_t m_maxQueueSize;
    const FullPolicy m_fullPolicy;
    const dmq::Duration m_dispatchTimeout;
    QThread* m_thread = nullptr;
    // m_thread exists: read by DispatchDelegate() on other threads, without m_mutex
    std::atomic<bool> m_created{ false };
    // m_thread while it exists, for IsCurrentThread() on any thread
    // (ExitThread() clears m_thread)
    std::atomic<QThread*> m_currentQThread{ nullptr };
    Worker* m_worker = nullptr;

    // Messages dispatched and not yet taken by the Worker, under m_mutex.
    // m_queueSize mirrors its size for GetQueueSize() without the lock.
    std::deque<std::shared_ptr<dmq::DelegateMsg>> m_queue;
    std::atomic<size_t> m_queueSize{0};
    QMutex m_mutex;
    QWaitCondition m_cvNotFull;

    // ExitThread() in progress (under m_mutex): only one call waits for and
    // deletes the QThread; another waits on m_cvExitDone until it is finished
    bool m_exitClaimed = false;
    QWaitCondition m_cvExitDone;

    // Released on the worker thread once the start handler has run
    QSemaphore m_startSem;

    // Messages finished: progress for the bounded waits (HangGuard.h), which
    // restart their limit while it moves. Written only by the worker thread.
    std::atomic<uint32_t> m_progress{ 0 };

    // Set by ExitThread(): DispatchDelegate() rejects new messages, which would
    // otherwise queue behind the event loop's quit and never run
    std::atomic<bool> m_exiting{ false };

    // Optional handler invoked when a message is dropped (FullPolicy::DROP or TIMEOUT)
    dmq::UnicastDelegate<void(size_t)> m_droppedHandler;

    // Optional handlers invoked on the worker thread at start, exit and when idle
    dmq::UnicastDelegate<void()> m_startHandler;
    uint32_t m_coreMask = 0;  // SetCoreAffinity(); 0 = any core

    // SetPriority(): the band, and the OS id while the thread runs
    dmq::os::detail::DesktopPriorityState m_priority;
    dmq::UnicastDelegate<void()> m_exitHandler;
    dmq::UnicastDelegate<void()> m_idleHandler;
    dmq::Duration m_idleInterval = dmq::Duration::zero();

    // Timeout and heartbeat (port/os/common/ThreadWatchdog.h)
    detail::ThreadWatchdog m_watchdog;
    QtThread* m_watchdogNext = nullptr;

    // Optional start gate (SetStartGate()): its state, and whether the thread is
    // held at it (the watchdog doesn't report a thread waiting by design)
    StartGateClient m_startGate;

#if defined(DMQ_DATABUS_TOOLS)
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
/// keeps compiling unchanged against the Qt port.
using Thread = QtThread;

} // namespace dmq::os

#endif // DMQ_QT_THREAD_H
