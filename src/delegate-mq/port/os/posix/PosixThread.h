#ifndef DMQ_THREAD_POSIX_H
#define DMQ_THREAD_POSIX_H

/// @file PosixThread.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Raw POSIX implementation of the DelegateMQ IThread interface.
///
/// @details
/// This class provides a native POSIX implementation of the `IThread` interface using
/// `pthread_create`/`pthread_mutex_t`/`pthread_cond_t` directly, rather than going through
/// `std::thread`/`std::mutex`/`std::condition_variable` the way `StdlibThread` does. It
/// creates a dedicated worker thread with an event loop capable of processing asynchronous
/// delegates and system messages -- mirroring `Win32Thread`'s relationship to `StdlibThread`
/// (native OS API instead of the C++ standard library), but for POSIX.
///
/// `dmq::Mutex`, `dmq::ConditionVariable`, `dmq::Clock`, and `dmq::ThisThread` are NOT
/// reimplemented here -- they still resolve to `std::mutex`/`std::condition_variable`/
/// `std::chrono::steady_clock`/`std::this_thread` (see `DelegateOpt.h`'s
/// `DMQ_THREAD_STDLIB || DMQ_THREAD_WIN32 || DMQ_THREAD_QT || DMQ_THREAD_POSIX` branches),
/// since those are already thin, efficient wrappers over these same POSIX primitives under
/// glibc/libstdc++. This file is the only thing `DMQ_THREAD_POSIX` adds.
///
/// **Key Features:**
/// * **Priority Queue:** One FIFO `std::deque` per priority level, so high-priority
///   delegate messages (e.g. system signals) are processed before normal ones, and
///   messages of the same priority are processed in the order they were dispatched.
/// * **Queue Full Policy:** Configurable `FullPolicy` (DROP, FAULT, or TIMEOUT), always enforced --
///   `maxQueueSize == 0` falls back to `dmq::THREAD_DESKTOP_QUEUE_SIZE` rather than disabling
///   the cap, since this port backs its queue with a plain `std::deque` and would otherwise
///   grow without bound if the destination thread is dead/stuck. TIMEOUT waits up to
///   `dispatchTimeout` for the consumer before logging and dropping; DROP discards
///   immediately. Both report `THREAD/QUEUE_*` to the error hook and call the
///   dropped handler. FAULT (the default) triggers a system fault.
/// * **Monotonic Timed Waits:** The condition variables are created with `pthread_condattr_setclock(
///   CLOCK_MONOTONIC)` so `pthread_cond_timedwait()` deadlines are immune to `CLOCK_REALTIME`
///   jumps (NTP steps, manual clock changes) -- unlike a naive POSIX cv using the default clock.
///   `pthread_condattr_setclock()` itself is a common POSIX extension (present on Linux's glibc
///   and musl) rather than a portable POSIX-standard guarantee -- e.g. not implemented on Darwin/
///   macOS -- which is the one place this port leans on more than the base POSIX spec.
/// * **Watchdog Integration:** Includes a built-in heartbeat mechanism. If the thread loop
///   stalls (deadlock or infinite loop), the watchdog timer detects the failure.
/// * **Synchronized Start:** Uses a dedicated mutex/condition-variable pair to ensure the
///   thread is fully initialized and running before `CreateThread()` returns.
/// * **Start Gate:** Optional `SetStartGate(StartGate*)`, called before `CreateThread()`,
///   holds the thread ready but processing no messages, at any priority, until
///   `StartGate::Open()` releases every thread sharing the gate at once.

#include "delegate-mq/delegate/IThread.h"
#include "delegate-mq/delegate/UnicastDelegate.h"
#include "delegate-mq/port/os/common/ThreadMsg.h"
#include "delegate-mq/port/os/common/StartGate.h"
#include "delegate-mq/port/os/common/ThreadPriority.h"
#include "delegate-mq/port/os/common/DesktopPriorityState.h"
#include "delegate-mq/port/os/common/ThreadWatchdog.h"
#include <pthread.h>
#include <deque>
#include <future>
#include <atomic>
#include <optional>
#include <string>

namespace dmq::os {

/// @brief Policy applied when the thread message queue is full. See dmq::FullPolicy
/// in DelegateOpt.h for the canonical definition, shared by every dmq::os::Thread port.
using FullPolicy = dmq::FullPolicy;

/// @brief What ExitThread() does with queued messages. See dmq::ExitPolicy in DelegateOpt.h.
using ExitPolicy = dmq::ExitPolicy;

/// @brief Raw POSIX (pthreads) thread for Linux and other POSIX systems.
/// @details The PosixThread class creates a worker thread capable of dispatching and
/// invoking asynchronous delegates.
class PosixThread : public dmq::IThread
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

    /// Constructor
    /// @param threadName The name of the thread for debugging.
    /// @param maxQueueSize The maximum number of messages allowed in the queue.
    ///                     0 falls back to dmq::THREAD_DESKTOP_QUEUE_SIZE -- a high-water-mark
    ///                     safety net, not a throughput limiter, against unbounded growth if
    ///                     the destination thread is dead/stuck.
    /// @param fullPolicy When the queue is full: FAULT (default), DROP, or TIMEOUT.
    /// @param dispatchTimeout Duration to wait before giving up when policy is TIMEOUT.
    /// @param cpuName Optional CPU/Core name grouping for monitoring tools.
    PosixThread(const char* threadName, size_t maxQueueSize = 0, FullPolicy fullPolicy = FullPolicy::FAULT,
           dmq::Duration dispatchTimeout = dmq::DEFAULT_DISPATCH_TIMEOUT, const char* cpuName = "");
    PosixThread(const std::string& threadName, size_t maxQueueSize = 0, FullPolicy fullPolicy = FullPolicy::FAULT,
           dmq::Duration dispatchTimeout = dmq::DEFAULT_DISPATCH_TIMEOUT, const std::string& cpuName = "")
        : PosixThread(threadName.c_str(), maxQueueSize, fullPolicy, dispatchTimeout, cpuName.c_str()) {}

    /// Destructor
    virtual ~PosixThread();

    /// Called once to create the worker thread. If watchdogTimeout value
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
    bool IsThreadCreated() const { return m_threadCreated.load(); }

    /// Get the ID of this thread instance: a default (value-initialized) id
    /// when the thread isn't running
    pthread_t GetThreadId();

    /// Get the ID of the currently executing thread
    static pthread_t GetCurrentThreadId();

    /// Returns true if the calling thread is this thread
    virtual bool IsCurrentThread() override;

    /// Get thread name
    dmq::xstring GetThreadName() { return THREAD_NAME; }

    /// Get size of thread message queue.
    size_t GetQueueSize();

    /// Stack size and high-water mark: not tracked on the desktop ports, so
    /// always dmq::STACK_UNKNOWN. On an RTOS port they report the thread's
    /// stack size and the least free stack it has had, in bytes.
    uint32_t GetStackSize() const { return dmq::STACK_UNKNOWN; }
    uint32_t GetStackFreeMin() const { return dmq::STACK_UNKNOWN; }

    /// Sleep for a duration.
    /// @param[in] timeout - the duration to sleep.
    static void Sleep(dmq::Duration timeout);

    /// Dispatch and invoke a delegate target on the destination thread.
    /// @param[in] msg - Delegate message containing target function
    /// arguments.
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
    /// ... 0 (the default) = any core. Call before CreateThread(). The thread pins
    /// itself as it starts, before the start handler; a core that doesn't exist, or
    /// a platform without thread affinity (macOS), faults (DMQ_ASSERT) there.
    void SetCoreAffinity(uint32_t coreMask) { DMQ_ASSERT_TRUE(!m_threadCreated); m_coreMask = coreMask; }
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
    void SetStartHandler(const dmq::UnicastDelegate<void()>& handler) { DMQ_ASSERT_TRUE(!m_threadCreated); m_startHandler = handler; }
    void SetStartHandler(dmq::UnicastDelegate<void()>&& handler) { DMQ_ASSERT_TRUE(!m_threadCreated); m_startHandler = std::move(handler); }

    /// @brief Optional: hold this thread at `gate` once it is created, until
    /// `gate->Open()`. Pass nullptr (the default) to start at once.
    /// @details CreateThread() still runs the start handler and returns when the
    /// thread is ready; the thread then processes nothing, at any priority, until
    /// the gate opens. Use one gate for a group of threads so they all start
    /// together after setup. See port/os/common/StartGate.h. Must be called while
    /// the thread is not running; calling it on a running thread faults.
    void SetStartGate(StartGate* gate) { DMQ_ASSERT_TRUE(!m_threadCreated); m_startGate.Set(gate); }

    /// @brief Register a handler invoked on the worker thread after it processes
    /// its last message, as the thread exits. Use it to undo SetStartHandler() setup.
    /// @details Must be called while the thread is not running; calling it on a
    /// running thread faults. The handler is copied when the thread starts.
    /// ExitThread() from another thread returns after it completes. If the thread
    /// exits itself (ExitThread() from a handler on this thread), it runs after the
    /// owning PosixThread may already be destroyed, so it must not touch that object.
    void SetExitHandler(const dmq::UnicastDelegate<void()>& handler) { DMQ_ASSERT_TRUE(!m_threadCreated); m_exitHandler = handler; }
    void SetExitHandler(dmq::UnicastDelegate<void()>&& handler) { DMQ_ASSERT_TRUE(!m_threadCreated); m_exitHandler = std::move(handler); }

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
        DMQ_ASSERT_TRUE(!m_threadCreated);
        DMQ_ASSERT_TRUE(interval > dmq::Duration::zero());
        m_idleHandler = handler;
        m_idleInterval = interval;
    }
    void SetIdleHandler(dmq::UnicastDelegate<void()>&& handler, dmq::Duration interval = dmq::THREAD_IDLE_INTERVAL)
    {
        DMQ_ASSERT_TRUE(!m_threadCreated);
        DMQ_ASSERT_TRUE(interval > dmq::Duration::zero());
        m_idleHandler = std::move(handler);
        m_idleInterval = interval;
    }

    /// @brief Manually update the watchdog alive timestamp.
    /// @details The Process() loop refreshes the timestamp before each message and idle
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
    PosixThread(const PosixThread&) = delete;
    PosixThread& operator=(const PosixThread&) = delete;

    /// pthread entry point trampoline
    static void* ThreadEntry(void* arg);

    /// Entry point for the thread
    void Process();

    /// Stop watchdog checks of this thread (exit, failed create).
    void DisarmWatchdog();

    /// Get registry head using the "Immortal" Pattern
    static PosixThread*& GetWatchdogHead();

    /// Get registry lock using the "Immortal" Pattern
    static dmq::RecursiveMutex& GetWatchdogLock();

    /// Compute an absolute CLOCK_MONOTONIC deadline `timeout` from now, for pthread_cond_timedwait().
    static void MakeAbsTimeout(dmq::Duration timeout, struct timespec& ts);

    pthread_t m_thread{};
    // m_thread while the thread runs, for IsCurrentThread() on any thread:
    // CreateThread() writes m_thread itself (pthread_create()) (#61)
    std::atomic<pthread_t> m_currentId{};
    std::atomic<bool> m_hasCurrentId{false};

    // Set when Process() returns, on every path (self-exits included): the
    // joining ExitThread() waits on it, bounded (HangGuard.h), before
    // pthread_join(). Process() moves the promise to a local, so setting it
    // never touches 'this'.
    std::optional<std::promise<void>> m_loopDonePromise;
    std::optional<std::future<void>> m_loopDoneFuture;

    // Messages finished: progress for the bounded waits (HangGuard.h), which
    // restart their limit while it moves. Written only by the thread itself.
    std::atomic<uint32_t> m_progress{ 0 };
    // Atomic: DispatchDelegate() reads it on other threads, without m_mutex
    std::atomic<bool> m_threadCreated{false};

    // Startup synchronization: CreateThread() blocks here until Process() signals it has started.
    pthread_mutex_t m_startMutex;
    pthread_cond_t m_startCv;
    bool m_started = false;

    pthread_mutex_t m_mutex;

    // Condition variable to wake up consumers when a message is enqueued
    pthread_cond_t m_cvNotEmpty;

    // Condition variable to wake up blocked producers when space is available
    pthread_cond_t m_cvNotFull;

    // ExitThread() in progress (under m_mutex): only one call joins the
    // thread; another waits on m_cvExitDone until it is finished
    bool m_exitClaimed = false;
    pthread_cond_t m_cvExitDone;

#ifdef DMQ_ALLOCATOR
    std::deque<std::shared_ptr<ThreadMsg>, stl_allocator<std::shared_ptr<ThreadMsg>>> m_highQueue;
    std::deque<std::shared_ptr<ThreadMsg>, stl_allocator<std::shared_ptr<ThreadMsg>>> m_normalQueue;
#else
    std::deque<std::shared_ptr<ThreadMsg>> m_highQueue;
    std::deque<std::shared_ptr<ThreadMsg>> m_normalQueue;
#endif

    const dmq::xstring THREAD_NAME;
    const dmq::xstring CPU_NAME;

    // Max queue size, both priority lanes together (0 at construction:
    // dmq::THREAD_DESKTOP_QUEUE_SIZE)
    const size_t MAX_QUEUE_SIZE;

    // Policy applied when the thread message queue is full.
    const FullPolicy FULL_POLICY;

    // Timeout duration for TIMEOUT policy
    const dmq::Duration m_dispatchTimeout;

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

    std::atomic<bool> m_exit;

    // Timeout and heartbeat (port/os/common/ThreadWatchdog.h)
    detail::ThreadWatchdog m_watchdog;
    PosixThread* m_watchdogNext = nullptr;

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
/// keeps compiling unchanged against the posix port.
using Thread = PosixThread;

} // namespace dmq::os

#endif
