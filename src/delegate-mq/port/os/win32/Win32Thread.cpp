// Compiles to nothing unless DMQ_THREAD_WIN32 is selected, so every DelegateMQ source
// file can be added to a build (see src/DelegateMQ.cpp).
#include "delegate-mq/delegate/DelegateSelect.h"
#if defined(DMQ_THREAD_WIN32) && !defined(_WIN32)
#error "DMQ_THREAD_WIN32 is Windows-only. Select another DMQ_THREAD_* port for this target."
#endif
#if defined(DMQ_THREAD_WIN32)

#include "delegate-mq/DelegateMQ.h"
#include "Win32Thread.h"
#include <cstdio>
#include <stdexcept>
#include "delegate-mq/port/os/common/ThreadHooks.h"
#include "delegate-mq/port/os/common/CoreAffinity.h"
#include "delegate-mq/port/os/common/DesktopPriority.h"
#include "delegate-mq/extras/util/Fault.h"
#include <new>

namespace dmq::os {

using namespace dmq::util;

// Thread-local pointer into Process()'s stack frame. Set non-null only while
// Process() is running on a given thread. ExitThread() writes true through it
// when the thread destroys its own owning object so Process() can exit without
// touching freed members.
static thread_local bool* t_self_exit = nullptr;

//----------------------------------------------------------------------------
// Thread
//----------------------------------------------------------------------------
Win32Thread::Win32Thread(const char* threadName, size_t maxQueueSize, FullPolicy fullPolicy, dmq::Duration dispatchTimeout, const char* cpuName)
    : THREAD_NAME(threadName)
    , CPU_NAME(cpuName)
    , MAX_QUEUE_SIZE(maxQueueSize == 0 ? dmq::THREAD_DESKTOP_QUEUE_SIZE : maxQueueSize)
    , FULL_POLICY(fullPolicy)
    , m_dispatchTimeout(dispatchTimeout)
    , m_exit(false)
{
    InitializeCriticalSection(&m_cs);
    InitializeConditionVariable(&m_cvNotEmpty);
    InitializeConditionVariable(&m_cvNotFull);
}

//----------------------------------------------------------------------------
// ~Thread
//----------------------------------------------------------------------------
Win32Thread::~Win32Thread()
{
    // First: ThreadMonitor (DMQ_DATABUS_TOOLS) stops polling this thread
    NotifyThreadDestroyed(this);

    ExitThread();

    const std::lock_guard<dmq::RecursiveMutex> lock(GetWatchdogLock());
    Win32Thread** pp = &GetWatchdogHead();
    while (*pp != nullptr)
    {
        if (*pp == this)
        {
            *pp = this->m_watchdogNext;
            this->m_watchdogNext = nullptr;
            break;
        }
        pp = &((*pp)->m_watchdogNext);
    }

    DeleteCriticalSection(&m_cs);
}

//----------------------------------------------------------------------------
// CreateThread
//----------------------------------------------------------------------------
bool Win32Thread::CreateThread(std::optional<dmq::Duration> watchdogTimeout)
{
    if (m_hThread == NULL)
    {
        m_exit = false;
        // Held from creation, so the watchdog never sees a gated thread as hung
        // before it reaches the gate (e.g. created before the scheduler runs)
        m_startGate.OnCreate();
        // Set before the thread exists: its loop reads the timeout before its
        // first queue wait. Faults on a bad timeout (negative, too long, or under
        // DIVISOR + 2 desktop ticks, 96 ms); watched once its loop starts.
        const uint32_t watchdogMs = detail::WatchdogTimeoutMs(watchdogTimeout, dmq::WATCHDOG_DESKTOP_TICK);
        {
            dmq::LockGuard<dmq::RecursiveMutex> lock(GetWatchdogLock());
            m_watchdog.Arm(watchdogMs);
        }

        // Manual-reset event for startup synchronization
        m_hStartEvent = CreateEvent(NULL, TRUE, FALSE, NULL);

        // Created suspended so m_hThread/m_threadId are stored before the thread
        // runs: the start handler may call IsCurrentThread() or dispatch to it.
        DWORD threadId = 0;
        m_hThread = ::CreateThread(NULL, 0, ThreadProc, this, CREATE_SUSPENDED, &threadId);
        if (m_hThread == NULL) {
            DisarmWatchdog();  // no thread to refresh the heartbeat
            m_startGate.OnCreateFailed();
            CloseHandle(m_hStartEvent);
            m_hStartEvent = NULL;
            return false;
        }

        m_threadId.store(threadId);
        m_created.store(true);

        // Set the thread name so it shows in the Visual Studio Debug Location toolbar
        std::wstring wname(THREAD_NAME.begin(), THREAD_NAME.end());
        SetThreadDescription(m_hThread, wname.c_str());

        ResumeThread(m_hThread);

        // Wait for the thread to enter the Process method
        WaitForSingleObject(m_hStartEvent, INFINITE);
        CloseHandle(m_hStartEvent);
        m_hStartEvent = NULL;

        // Caller wants a watchdog timer?
        if (watchdogMs != 0)
        {

            // Add to watchdog registry if not already present
            {
                dmq::LockGuard<dmq::RecursiveMutex> lock(GetWatchdogLock());
                bool found = false;
                Win32Thread* p = GetWatchdogHead();
                while (p != nullptr)
                {
                    if (p == this)
                    {
                        found = true;
                        break;
                    }
                    p = p->m_watchdogNext;
                }
                if (!found)
                {
                    m_watchdogNext = GetWatchdogHead();
                    GetWatchdogHead() = this;
                }
            }
        }
    }
    return true;
}

//----------------------------------------------------------------------------
// ThreadProc
//----------------------------------------------------------------------------
DWORD WINAPI Win32Thread::ThreadProc(LPVOID lpParam)
{
    static_cast<Win32Thread*>(lpParam)->Process();
    return 0;
}

//----------------------------------------------------------------------------
// DispatchDelegate
//----------------------------------------------------------------------------
bool Win32Thread::DispatchDelegate(std::shared_ptr<dmq::DelegateMsg> msg)
{
    if (m_exit.load() || !m_created.load()) {
        ReportNotRunning(THREAD_NAME.c_str());
        return false;
    }

    EnterCriticalSection(&m_cs);

    // [BACK PRESSURE / DROP / FAULT / TIMEOUT LOGIC]
    if (MAX_QUEUE_SIZE > 0 && (m_highQueue.size() + m_normalQueue.size()) >= MAX_QUEUE_SIZE)
    {
        if (FULL_POLICY == FullPolicy::DROP)
        {
            size_t depth = m_highQueue.size() + m_normalQueue.size();
            LeaveCriticalSection(&m_cs);
            dmq::ReportError(dmq::ErrorSource::THREAD, static_cast<int>(dmq::ThreadError::QUEUE_DROPPED), static_cast<int>(depth), 0, 0, THREAD_NAME.c_str());
            if (m_droppedHandler)
                m_droppedHandler(depth);
            return false; // reported above
        }

        if (FULL_POLICY == FullPolicy::FAULT)
        {
            LeaveCriticalSection(&m_cs);
            printf("[Thread] CRITICAL: Queue full on thread '%s'! TRIGGERING FAULT.\n", THREAD_NAME.c_str());
            DMQ_ASSERT_TRUE(false);
            return false;
        }

        if (FULL_POLICY == FullPolicy::TIMEOUT)
        {
            DWORD dwTimeout = static_cast<DWORD>(
                std::chrono::duration_cast<std::chrono::milliseconds>(m_dispatchTimeout).count());
            while ((m_highQueue.size() + m_normalQueue.size()) >= MAX_QUEUE_SIZE && !m_exit.load())
            {
                if (!SleepConditionVariableCS(&m_cvNotFull, &m_cs, dwTimeout))
                {
                    size_t depth = m_highQueue.size() + m_normalQueue.size();
                    LeaveCriticalSection(&m_cs);
                    DMQ_LOG_WRN("Thread", "queue post timed out on \'%s\' (possible deadlock): message dropped", THREAD_NAME.c_str());
                    dmq::ReportError(dmq::ErrorSource::THREAD, static_cast<int>(dmq::ThreadError::QUEUE_TIMEOUT), static_cast<int>(depth), 0, 0, THREAD_NAME.c_str());
                    if (m_droppedHandler)
                        m_droppedHandler(depth);
                    return false;
                }
            }
        }
    }

    // If using XALLOCATOR explicit operator new required. See xallocator.h.
    auto threadMsg = xmake_shared<ThreadMsg>(ThreadMsg::DISPATCH_DELEGATE, msg);
    #if defined(DMQ_DATABUS_TOOLS)
    threadMsg->SetEnqueueTime(dmq::HighResClock::now());
    #endif

    // If we woke up because of exit (or exit happened while waiting), abort
    if (!m_exit.load())
    {
        if (threadMsg->GetPriority() == dmq::Priority::URGENT)
            m_highQueue.push_back(threadMsg);
        else
            m_normalQueue.push_back(threadMsg);

    #if defined(DMQ_DATABUS_TOOLS)
        // Update monitoring stats
        size_t currentDepth = (m_highQueue.size() + m_normalQueue.size());
        if (currentDepth > m_queueDepthMaxWindow) m_queueDepthMaxWindow = currentDepth;
        if (currentDepth > m_queueDepthMaxAll) m_queueDepthMaxAll = currentDepth;
    #endif

        WakeConditionVariable(&m_cvNotEmpty);
    }
    else
    {
        LeaveCriticalSection(&m_cs);
        ReportNotRunning(THREAD_NAME.c_str());
        return false;
    }

    LeaveCriticalSection(&m_cs);
    return true;
}

//----------------------------------------------------------------------------
// Process
//----------------------------------------------------------------------------
void Win32Thread::Process()
{
    // selfExit is set by ExitThread() when the thread destroys its own owner.
    // It lives on this stack frame so it remains valid even after 'this' is freed.
    bool selfExit = false;
    t_self_exit = &selfExit;

    // Exit and idle handlers are copied onto this stack frame so they work on
    // every return path, including a self-exit where 'this' may already be freed.
    ThreadExitGuard exitGuard(m_exitHandler);
    ThreadIdleTimer idle(m_idleHandler, m_idleInterval);

    // dmq::ThisThread::GetCurrent() returns this thread from here on. Declared
    // after exitGuard, so it is cleared again before the exit handler runs.
    dmq::CurrentThreadScope currentScope(this);

    // Pin to the cores set by SetCoreAffinity(), before any user code runs here
    DMQ_ASSERT_TRUE(dmq::os::detail::SetCurrentThreadCoreAffinity(m_coreMask));

    // Record the OS id for SetPriority(), and apply a band set before CreateThread()
    dmq::os::detail::StartDesktopPriority(m_nativeThreadId, m_priorityBand, m_priorityBandSet);

    if (m_startHandler)
        m_startHandler();

    // A start handler that exited this thread (ExitThread() on itself) leaves
    // right after the signal below: once CreateThread() returns, the Thread may
    // be destroyed, so nothing after the signal may touch 'this'.
    const bool exitedInStart = selfExit;

    // Signal that the thread has started processing to notify CreateThread
    SetEvent(m_hStartEvent);
    if (exitedInStart) { t_self_exit = nullptr; return; }

    // Optional start gate: wait here, ready but processing nothing, until it opens
    if (m_startGate.Enabled())
    {
        const bool opened = m_startGate.Wait(m_exit);
        m_startGate.Passed();
        if (!opened)
        {
            // ExitThread() while held: leave without running any message.
            // ExitThread() cancels what is still queued once this thread ends.
            t_self_exit = nullptr;
            return;
        }
    }

    // The idle countdown and the watchdog start now: the start handler and the
    // gate weren't quiet time, and aren't watched
    idle.Reset();
    m_watchdog.LoopStarted();

    while (!selfExit)
    {
        m_watchdog.Beat();

        std::shared_ptr<ThreadMsg> msg;

        EnterCriticalSection(&m_cs);

        // Wait for message to be added to the queue.
        // If watchdog active, use a finite timeout so we can periodically refresh
        // the watchdog heartbeat while idle. If an idle handler is set, wake no later
        // than when it is due. Otherwise, block forever.
        // Milliseconds rounded up, saturated below INFINITE
        DWORD dwTimeout = INFINITE;
        const auto waitTime = idle.WaitTimeUs(m_watchdog.HeartbeatWait());
        if (waitTime >= std::chrono::microseconds::zero())
        {
            const long long ms = std::chrono::ceil<std::chrono::milliseconds>(waitTime).count();
            dwTimeout = (ms >= static_cast<long long>(INFINITE)) ? INFINITE - 1 : static_cast<DWORD>(ms);
        }

        // Against a deadline: a spurious wakeup with the queue still empty waits
        // only the time left, not dwTimeout again (the heartbeat would go stale)
        // (dmq::Clock, not GetTickCount64(), which steps every 10-16 ms)
        const auto start = dmq::Clock::now();
        while ((m_highQueue.empty() && m_normalQueue.empty()) && !m_exit.load())
        {
            DWORD remaining = dwTimeout;
            if (dwTimeout != INFINITE)
            {
                const long long elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                    dmq::Clock::now() - start).count();
                if (elapsed >= static_cast<long long>(dwTimeout))
                    break;
                remaining = static_cast<DWORD>(static_cast<long long>(dwTimeout) - elapsed);
            }
            if (!SleepConditionVariableCS(&m_cvNotEmpty, &m_cs, remaining))
            {
                if (GetLastError() == ERROR_TIMEOUT)
                    break; // Timeout reached: loop again to stamp the heartbeat
            }
        }

        // Whatever runs next (a message, the idle handler, the exit handler)
        // gets the full timeout
        m_watchdog.Beat();

        // If empty and exit is true, we should exit.
        if ((m_highQueue.empty() && m_normalQueue.empty()) && m_exit.load())
        {
            LeaveCriticalSection(&m_cs);
            break;
        }

        // If queue still empty, it means we timed out. Run the idle handler if it is
        // due, then loop again to refresh the heartbeat.
        if ((m_highQueue.empty() && m_normalQueue.empty()))
        {
            LeaveCriticalSection(&m_cs);
            if (idle.IsDue())
                idle.Run();
            continue;
        }

        // Get highest priority message within queue
        if (!m_highQueue.empty()) {
            msg = m_highQueue.front();
            m_highQueue.pop_front();
        } else {
            msg = m_normalQueue.front();
            m_normalQueue.pop_front();
        }

        // Unblock producers now that space is available
        if (MAX_QUEUE_SIZE > 0)
            WakeConditionVariable(&m_cvNotFull);

        LeaveCriticalSection(&m_cs);

        switch (msg->GetId())
        {
            case ThreadMsg::DISPATCH_DELEGATE:
            {
#if defined(DMQ_DATABUS_TOOLS)
                // Update latency stats before invoking
                const dmq::HighResClock::duration latency = dmq::HighResClock::now() - msg->GetEnqueueTime();
                {
                    EnterCriticalSection(&m_cs);
                    m_latencyTotalWindow += latency;
                    m_latencyCountWindow++;
                    if (latency > m_latencyMaxWindow) m_latencyMaxWindow = latency;
                    if (latency > m_latencyMaxAll) m_latencyMaxAll = latency;
                    m_dispatchCountAll++;
                    LeaveCriticalSection(&m_cs);
                }
#endif

                auto delegateMsg = msg->GetData();
                DMQ_ASSERT_TRUE(delegateMsg);
                auto invoker = delegateMsg->GetInvoker();
                DMQ_ASSERT_TRUE(invoker);

#if defined(DMQ_DATABUS_TOOLS)
                const dmq::HighResClock::time_point start = dmq::HighResClock::now();
#endif
#if defined(__cpp_exceptions) && !defined(DMQ_ASSERTS)
                try {
                    bool success = invoker->Invoke(delegateMsg);
                    if (!selfExit) DMQ_ASSERT_TRUE(success);
                }
                catch (const std::bad_alloc& e) {
                    fprintf(stderr, "[Thread:%s] Unhandled bad_alloc in delegate callback: %s\n", THREAD_NAME.c_str(), e.what());
                    DMQ_ASSERT();
                }
                catch (const std::invalid_argument& e) {
                    fprintf(stderr, "[Thread:%s] Unhandled invalid_argument in delegate callback: %s\n", THREAD_NAME.c_str(), e.what());
                    DMQ_ASSERT();
                }
                catch (const std::runtime_error& e) {
                    fprintf(stderr, "[Thread:%s] Unhandled runtime_error in delegate callback: %s\n", THREAD_NAME.c_str(), e.what());
                    DMQ_ASSERT();
                }
                catch (const std::exception& e) {
                    fprintf(stderr, "[Thread:%s] Unhandled exception in delegate callback: %s\n", THREAD_NAME.c_str(), e.what());
                    DMQ_ASSERT();
                }
                catch (...) {
                    fprintf(stderr, "[Thread:%s] Unhandled unknown exception in delegate callback.\n", THREAD_NAME.c_str());
                    DMQ_ASSERT();
                }
#else
                bool success = invoker->Invoke(delegateMsg);
                if (!selfExit) DMQ_ASSERT_TRUE(success);
#endif
                if (selfExit) {
                    t_self_exit = nullptr;
                    return;
                }
#if defined(DMQ_DATABUS_TOOLS)
                const dmq::HighResClock::duration invokeTime = dmq::HighResClock::now() - start;
                if (!selfExit) {
                    EnterCriticalSection(&m_cs);
                    m_invokeTotalWindow += invokeTime;
                    m_invokeCountWindow++;
                    if (invokeTime > m_invokeMaxWindow) m_invokeMaxWindow = invokeTime;
                    if (invokeTime > m_invokeMaxAll) m_invokeMaxAll = invokeTime;
                    LeaveCriticalSection(&m_cs);
                }
#endif
                break;
            }

            case ThreadMsg::EXIT_THREAD:
            {
                t_self_exit = nullptr;
                m_watchdog.Beat();   // the exit handler (exitGuard) gets the full timeout
                return;
            }

            default:
            {
                break;
            }
        }

        // Any message restarts the idle countdown
        idle.Restart();
        // The idle handler, if starved, gets the full timeout too. Without one
        // the loop's top stamps next, before the wait: don't read the clock twice
        if (idle.Enabled())
            m_watchdog.Beat();
        // A queue that never empties mustn't starve the idle handler (a
        // self-exit from it ends the loop at while (!selfExit))
        if (!m_exit.load())
            (void)idle.RunIfStarved();   // result: only for a self-exit, checked by while()
    }
    t_self_exit = nullptr;
}

//----------------------------------------------------------------------------
// SetPriority
//----------------------------------------------------------------------------
bool Win32Thread::SetPriority(ThreadPriority band, int /*step*/)
{
    return dmq::os::detail::SetDesktopPriority(m_nativeThreadId, m_priorityBand, m_priorityBandSet, band);
}

//----------------------------------------------------------------------------
// ExitThread
//----------------------------------------------------------------------------
void Win32Thread::ExitThread(ExitPolicy policy)
{
    // Stop SetPriority() from reaching this thread's OS id first, while the
    // thread still holds it: once it ends, the OS may reuse the id
    m_nativeThreadId.store(0);

    if (m_hThread == NULL) return;

    // Messages taken off the queues without being invoked; canceled outside the lock
    decltype(m_highQueue) discardedHigh;
    decltype(m_normalQueue) discardedNormal;

    EnterCriticalSection(&m_cs);

    // Set exit flag INSIDE lock before notifying.
    // This ensures that when a blocked producer wakes up, it sees m_exit == true immediately.
    m_exit.store(true);

    // DISCARD: empty the queues so the exit message is the next one processed
    if (policy == ExitPolicy::DISCARD)
    {
        discardedHigh.swap(m_highQueue);
        discardedNormal.swap(m_normalQueue);
    }

    // Explicitly allow Exit message to bypass the MAX_QUEUE_SIZE limit.
    // We do not wait on m_cvNotFull here to prevent deadlock during shutdown.
    // Queued last, so DRAIN invokes every message already queued first.
    m_normalQueue.push_back(xmake_shared<ThreadMsg>(ThreadMsg::EXIT_THREAD, nullptr));

    // Wake up consumers
    WakeConditionVariable(&m_cvNotEmpty);

    // Wake up blocked producers (DispatchDelegate)
    WakeAllConditionVariable(&m_cvNotFull);

    LeaveCriticalSection(&m_cs);

    size_t discarded = CancelAll(discardedHigh) + CancelAll(discardedNormal);

    // A thread held at its start gate isn't waiting on its queue: wake it so it
    // sees the exit flag (set above) and leaves. Never touches the gate itself,
    // which may be destroyed once the thread is released.
    m_startGate.Wake();

    // Prevent deadlock if ExitThread is called from within the thread itself
    if (::GetCurrentThreadId() != m_threadId.load())
    {
        WaitForSingleObject(m_hThread, INFINITE);
        // At once, so no thread created from here on can reuse the id
        m_threadId.store(0);
    }
    else
    {
        // Self-exit: from here on IsCurrentThread() is false, as on the other
        // desktop ports, and a reused id can never match
        m_threadId.store(0);
        if (t_self_exit) *t_self_exit = true;
        m_startGate.Leave();     // exited from its start handler: never reaches the gate
    }

    // Normally empty. After a self-exit the loop returns without draining,
    // so anything still queued is discarded here.
    EnterCriticalSection(&m_cs);
    discardedHigh.swap(m_highQueue);
    discardedNormal.swap(m_normalQueue);
    LeaveCriticalSection(&m_cs);
    discarded += CancelAll(discardedHigh) + CancelAll(discardedNormal);
    ReportDiscarded(discarded, THREAD_NAME.c_str());

    // The thread has finished (or, on a self-exit, is in its last handler):
    // stop watchdog checks. Not earlier, so a thread that hangs while
    // ExitThread() waits for it is still reported.
    DisarmWatchdog();

    m_created.store(false);
    CloseHandle(m_hThread);
    m_hThread = NULL;
}

//----------------------------------------------------------------------------
// GetThreadId
//----------------------------------------------------------------------------
DWORD Win32Thread::GetThreadId() { return m_threadId.load(); }

//----------------------------------------------------------------------------
// GetCurrentThreadId
//----------------------------------------------------------------------------
DWORD Win32Thread::GetCurrentThreadId() { return ::GetCurrentThreadId(); }

//----------------------------------------------------------------------------
// IsCurrentThread
//----------------------------------------------------------------------------
bool Win32Thread::IsCurrentThread()
{
    const DWORD id = m_threadId.load();
    return id != 0 && id == GetCurrentThreadId();
}

//----------------------------------------------------------------------------
// GetQueueSize
//----------------------------------------------------------------------------
size_t Win32Thread::GetQueueSize()
{
    EnterCriticalSection(&m_cs);
    size_t size = (m_highQueue.size() + m_normalQueue.size());
    LeaveCriticalSection(&m_cs);
    return size;
}

void Win32Thread::Sleep(dmq::Duration timeout) {
    dmq::ThisThread::sleep_for(timeout);
}

//----------------------------------------------------------------------------
// WatchdogCheckAll
//----------------------------------------------------------------------------
void Win32Thread::WatchdogCheckAll()
{
    // Report every expired thread to the watchdog hook under the lock, then
    // fault once after releasing it (WatchdogHandler() logs)
    dmq::os::detail::WatchdogReport report;
    {
        const dmq::LockGuard<dmq::RecursiveMutex> lock(GetWatchdogLock());
        Win32Thread* p = GetWatchdogHead();
        while (p != nullptr)
        {
            dmq::Duration stalledFor{};
            if (p->m_watchdog.Expired(stalledFor))
                report.Expired(*p, p->THREAD_NAME.c_str(), stalledFor);
            p = p->m_watchdogNext;
        }
    }
    report.Finish();
}

//----------------------------------------------------------------------------
// DisarmWatchdog
//----------------------------------------------------------------------------
void Win32Thread::DisarmWatchdog()
{
    // Under the lock, so a WatchdogCheckAll() in progress never pairs the old
    // heartbeat with a new timeout (a thread created again)
    const dmq::LockGuard<dmq::RecursiveMutex> lock(GetWatchdogLock());
    m_watchdog.Disarm();
}

//----------------------------------------------------------------------------
// GetWatchdogHead
//----------------------------------------------------------------------------
Win32Thread*& Win32Thread::GetWatchdogHead()
{
    static Win32Thread* head = nullptr;
    return head;
}

//----------------------------------------------------------------------------
// GetWatchdogLock
//----------------------------------------------------------------------------
dmq::RecursiveMutex& Win32Thread::GetWatchdogLock()
{
    static dmq::detail::Immortal<dmq::RecursiveMutex> s_lock;
    return s_lock.Get();
}

#if defined(DMQ_DATABUS_TOOLS)
//----------------------------------------------------------------------------
// SnapshotStats
//----------------------------------------------------------------------------
Win32Thread::ThreadStats Win32Thread::SnapshotStats()
{
    EnterCriticalSection(&m_cs);
    ThreadStats stats;
    stats.cpu_name = CPU_NAME;
    stats.thread_name = THREAD_NAME;
    stats.queue_depth = (m_highQueue.size() + m_normalQueue.size());
    stats.queue_depth_max_window = m_queueDepthMaxWindow;
    stats.queue_depth_max_all = m_queueDepthMaxAll;
    stats.queue_size_limit = MAX_QUEUE_SIZE;
    
    if (m_latencyCountWindow > 0) {
        stats.latency_avg_ms = static_cast<float>(std::chrono::duration_cast<std::chrono::microseconds>(m_latencyTotalWindow).count()) / (static_cast<float>(m_latencyCountWindow) * 1000.0f);
    } else {
        stats.latency_avg_ms = 0.0f;
    }

    stats.latency_max_window_ms = static_cast<float>(std::chrono::duration_cast<std::chrono::microseconds>(m_latencyMaxWindow).count()) / 1000.0f;
    stats.latency_max_all_ms = static_cast<float>(std::chrono::duration_cast<std::chrono::microseconds>(m_latencyMaxAll).count()) / 1000.0f;

    if (m_invokeCountWindow > 0) {
        stats.invoke_avg_ms = static_cast<float>(std::chrono::duration_cast<std::chrono::microseconds>(m_invokeTotalWindow).count()) / (static_cast<float>(m_invokeCountWindow) * 1000.0f);
    } else {
        stats.invoke_avg_ms = 0.0f;
    }

    stats.invoke_max_window_ms = static_cast<float>(std::chrono::duration_cast<std::chrono::microseconds>(m_invokeMaxWindow).count()) / 1000.0f;
    stats.invoke_max_all_ms = static_cast<float>(std::chrono::duration_cast<std::chrono::microseconds>(m_invokeMaxAll).count()) / 1000.0f;

    stats.dispatch_count = m_dispatchCountAll;
    stats.stack_size = GetStackSize();
    stats.stack_free_min = GetStackFreeMin();

    // Reset windowed stats
    m_queueDepthMaxWindow = 0;
    m_latencyTotalWindow = dmq::HighResClock::duration::zero();
    m_latencyCountWindow = 0;
    m_latencyMaxWindow = dmq::HighResClock::duration::zero();

    m_invokeTotalWindow = dmq::HighResClock::duration::zero();
    m_invokeCountWindow = 0;
    m_invokeMaxWindow = dmq::HighResClock::duration::zero();

    LeaveCriticalSection(&m_cs);
    return stats;
}
#endif

} // namespace dmq::os

#endif // DMQ_THREAD_WIN32
