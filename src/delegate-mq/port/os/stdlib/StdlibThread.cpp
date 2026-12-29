// Compiles to nothing unless DMQ_THREAD_STDLIB is selected, so every DelegateMQ source
// file can be added to a build (see src/DelegateMQ.cpp).
#include "delegate-mq/delegate/DelegateSelect.h"
#if defined(DMQ_THREAD_STDLIB)

#include "delegate-mq/DelegateMQ.h"
#include "StdlibThread.h"
#include <cstdio>
#include <stdexcept>
#include <system_error>
#include "delegate-mq/port/os/common/ThreadHooks.h"
#include "delegate-mq/port/os/common/CoreAffinity.h"
#include "delegate-mq/port/os/common/DesktopPriority.h"
#include "delegate-mq/extras/util/Fault.h"
#include "delegate-mq/port/os/common/HangGuard.h"
#include <new>

#ifdef _WIN32
#include <Windows.h>
#endif
#ifdef __linux__
#include <pthread.h>
#endif

// Thread-local pointer into Process()'s stack frame. Set non-null only while
// Process() is running on a given thread. ExitThread() writes true through it
// when the thread destroys its own owning object so Process() can exit without
// touching freed members.
static thread_local bool* t_self_exit = nullptr;
// Set with it only when the thread detached from its owner (which may then be
// freed at once), not when another ExitThread() still owns and waits for it
// (a handler run by an ExitPolicy::DRAIN exit): ThreadExitGuard then still
// advances m_progress, giving the exit handler a full hang limit of its own.
static thread_local bool* t_detached = nullptr;

namespace dmq::os {

using namespace dmq::util;

//----------------------------------------------------------------------------
// Thread
//----------------------------------------------------------------------------
StdlibThread::StdlibThread(const char* threadName, size_t maxQueueSize, FullPolicy fullPolicy, dmq::Duration dispatchTimeout, const char* cpuName)
    : m_thread(std::nullopt)
    , m_exit(false)
    , THREAD_NAME(threadName)
    , CPU_NAME(cpuName)
    , MAX_QUEUE_SIZE(maxQueueSize == 0 ? dmq::THREAD_DESKTOP_QUEUE_SIZE : maxQueueSize)
    , FULL_POLICY(fullPolicy)
    , m_dispatchTimeout(dispatchTimeout)
{
}

//----------------------------------------------------------------------------
// ~Thread
//----------------------------------------------------------------------------
StdlibThread::~StdlibThread()
{
    // First: ThreadMonitor (DMQ_DATABUS_TOOLS) stops polling this thread
    NotifyThreadDestroyed(this);

    ExitThread();

    const std::lock_guard<dmq::RecursiveMutex> lock(GetWatchdogLock());
    StdlibThread** pp = &GetWatchdogHead();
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
}

//----------------------------------------------------------------------------
// CreateThread
//----------------------------------------------------------------------------
bool StdlibThread::CreateThread(std::optional<dmq::Duration> watchdogTimeout)
{
    if (!m_thread)
    {
        m_threadStartPromise.emplace();
        m_threadStartFuture.emplace(m_threadStartPromise->get_future());
        m_loopDonePromise.emplace();
        m_loopDoneFuture.emplace(m_loopDonePromise->get_future());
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

        // If std::thread's constructor fails (no thread created), leave the
        // Thread as before: no watchdog, the start gate released
        struct CreateUndo
        {
            StdlibThread& self;
            bool done = false;
            ~CreateUndo()
            {
                if (!done)
                {
                    self.DisarmWatchdog();
                    self.m_startGate.OnCreateFailed();
                }
            }
        } undo{ *this };

        int createError = 0;   // std::system_error code, when the thread wasn't created
        bool created = false;  // read under m_mutex: once it is released, a start
                               // handler that exits the thread resets m_thread
        {
            // Held until m_thread is fully constructed and named, and its id
            // stored. Process() takes this lock before running the start
            // handler, which may call IsCurrentThread() (reads m_threadId) or
            // dispatch to this thread (reads m_thread).
            std::lock_guard<std::mutex> lock(m_mutex);
#if defined(__cpp_exceptions) && !defined(DMQ_ASSERTS)
            // The OS refused the thread (out of resources): std::thread throws
            // std::system_error, and CreateThread() returns false. Without
            // exceptions the standard library terminates the program instead,
            // and with DMQ_ASSERTS (exceptions on) the error propagates to the
            // caller: the library catches only in the exceptions branch.
            try {
                m_thread.emplace(&StdlibThread::Process, this);
            }
            catch (const std::system_error& e) {
                createError = e.code().value();
            }
#else
            m_thread.emplace(&StdlibThread::Process, this);
#endif
            created = m_thread.has_value();
            if (created)
            {
                m_threadId.store(m_thread->get_id());
                SetThreadName(m_thread->native_handle(), THREAD_NAME);
            }
        }
        if (!created)
        {
            // undo disarms the watchdog and releases the start gate. Logged
            // here, with m_mutex released.
            DMQ_LOG_ERR("Thread", "'%s' create failed: std::thread error %d", THREAD_NAME.c_str(), createError);
            return false;
        }
        undo.done = true;

        // Wait for the thread to run the start handler and enter its loop.
        // Bounded: a start handler that never returns faults, naming the thread.
        {
            dmq::detail::HangDeadline deadline;
            while (m_threadStartFuture->wait_for(dmq::detail::HangStep()) != std::future_status::ready) {
                if (deadline.Expired())
                    DMQ_HUNG_WAIT(THREAD_NAME.c_str(), dmq::HangWait::START);
            }
            m_threadStartFuture->get();
        }

        // Caller wants a watchdog timer?
        if (watchdogMs != 0)
        {

            // Add to watchdog registry if not already present
            {
                dmq::LockGuard<dmq::RecursiveMutex> lock(GetWatchdogLock());
                bool found = false;
                StdlibThread* p = GetWatchdogHead();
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
// GetThreadId
//----------------------------------------------------------------------------
std::thread::id StdlibThread::GetThreadId()
{
    // The atomic id, not m_thread: CreateThread() and ExitThread() change
    // m_thread under m_mutex. A default id when the thread isn't running.
    return m_threadId.load();
}

//----------------------------------------------------------------------------
// GetCurrentThreadId
//----------------------------------------------------------------------------
std::thread::id StdlibThread::GetCurrentThreadId()
{
    return std::this_thread::get_id();
}

//----------------------------------------------------------------------------
// IsCurrentThread
//----------------------------------------------------------------------------
bool StdlibThread::IsCurrentThread()
{
    // The atomic id, not m_thread: another thread's ExitThread() may be
    // resetting m_thread meanwhile (#61)
    const std::thread::id id = m_threadId.load();
    return id != std::thread::id() && id == GetCurrentThreadId();
}

//----------------------------------------------------------------------------
// GetQueueSize
//----------------------------------------------------------------------------
size_t StdlibThread::GetQueueSize()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return (m_highQueue.size() + m_normalQueue.size());
}

void StdlibThread::Sleep(dmq::Duration timeout) {
    dmq::ThisThread::sleep_for(timeout);
}

//----------------------------------------------------------------------------
// SetThreadName
//----------------------------------------------------------------------------
void StdlibThread::SetThreadName(std::thread::native_handle_type handle, const dmq::xstring& name)
{
    (void)handle;
    (void)name;
#ifdef _WIN32
    // Set the thread name so it shows in the Visual Studio Debug Location toolbar
    // Result ignored: the name is only for debuggers, the thread works without it
    std::wstring wstr(name.begin(), name.end());
    (void)SetThreadDescription(handle, wstr.c_str());
#elif defined(__linux__)
    // Shown by top -H, ps -L, gdb and perf. Linux limits names to 15 characters.
    // Result ignored: the name is only for tools, the thread works without it.
    (void)pthread_setname_np(handle, name.substr(0, 15).c_str());
#endif
}

//----------------------------------------------------------------------------
// SetPriority
//----------------------------------------------------------------------------
bool StdlibThread::SetPriority(ThreadPriority band, int /*step*/)
{
    return dmq::os::detail::SetDesktopPriority(m_priority, band);
}

//----------------------------------------------------------------------------
// ExitThread
//----------------------------------------------------------------------------
void StdlibThread::ExitThread(ExitPolicy policy)
{
    // Messages taken off the queues without being invoked; canceled outside the
    // lock. Created only once this call owns the exit: a std::deque may
    // allocate as it is constructed, and ExitThread() on a thread that isn't
    // running (the destructor after an exit, a static Thread) allocates nothing.
    std::optional<decltype(m_highQueue)> discardedHigh;
    std::optional<decltype(m_normalQueue)> discardedNormal;
    dmq::ErrorName name;   // for the report, once this object may be gone

    {
        std::unique_lock<std::mutex> lock(m_mutex);

        if (!m_thread)
            return;

        // Another ExitThread() is already shutting this thread down: only one
        // call may join (or detach) it
        if (m_exitClaimed)
        {
            // The atomic id: the claiming call joins m_thread outside the lock
            if (IsCurrentThread())
            {
                // On the thread itself (a handler run by an ExitPolicy::DRAIN
                // exit): end the loop after this handler. The other call
                // joins, and cancels and reports what is still queued.
                lock.unlock();
                if (t_self_exit) *t_self_exit = true;
                return;
            }
            // From another thread: return once that exit is finished. Bounded:
            // the other call is waiting for this thread to end.
            dmq::detail::HangDeadline deadline(m_progress.load());
            while (!m_cvExitDone.wait_for(lock, dmq::detail::HangStep(), [this]() { return !m_exitClaimed; })) {
                if (deadline.Expired(m_progress.load())) {
                    dmq::ErrorName hung;
                    hung.Set(THREAD_NAME.c_str());
                    lock.unlock();   // the error and log handlers may lock
                    DMQ_HUNG_WAIT(hung.Get(), dmq::HangWait::EXIT_OTHER);
                }
            }
            return;
        }
        // May throw (bad_alloc): before the claim, so the Thread is unchanged
        discardedHigh.emplace();
        discardedNormal.emplace();
        m_exitClaimed = true;

        // Stop SetPriority() from reaching this thread's OS id before the exit
        // flag is set: once set, the thread may end at once, and the OS may reuse
        // its id (Linux frees a tid as the thread exits). Waits for a SetPriority()
        // in progress. Its lock is a leaf: nothing is locked while it is held.
        dmq::os::detail::StopDesktopPriority(m_priority);

        // Set exit flag INSIDE lock before notifying.
        // This ensures that when a blocked producer wakes up, it sees m_exit == true immediately.
        m_exit.store(true);

        // DISCARD: empty the queues, so the loop ends after the message it is
        // running. DRAIN: it runs what is queued first. Either way it ends on
        // the exit flag with the queues empty: no exit message to allocate.
        if (policy == ExitPolicy::DISCARD)
        {
            discardedHigh->swap(m_highQueue);
            discardedNormal->swap(m_normalQueue);
        }

        // Wake up consumers
        m_cv.notify_one();
        // Wake up blocked producers (DispatchDelegate)
        m_cvNotFull.notify_all();
    }

    size_t discarded = CancelAll(*discardedHigh) + CancelAll(*discardedNormal);

    // A thread held at its start gate isn't waiting on its queue: wake it so it
    // sees the exit flag (set above) and leaves. Never touches the gate itself,
    // which may be destroyed once the thread is released.
    m_startGate.Wake();

    // Prevent deadlock if ExitThread is called from within the thread itself
    if (m_thread->joinable())
    {
        if (std::this_thread::get_id() != m_thread->get_id())
        {
            // Wait for the loop to end before join(), bounded: a handler that
            // never returns, or one deadlocked with this caller, faults naming
            // the thread instead of hanging here. A finished message restarts
            // the limit, so an ExitPolicy::DRAIN of slow handlers never faults.
            dmq::detail::HangDeadline deadline(m_progress.load());
            while (m_loopDoneFuture->wait_for(dmq::detail::HangStep()) != std::future_status::ready) {
                if (deadline.Expired(m_progress.load()))
                    DMQ_HUNG_WAIT(THREAD_NAME.c_str(), dmq::HangWait::EXIT_SIGNAL);
            }
            m_thread->join();
            // At once, so no thread created from here on can reuse the id
            m_threadId.store(std::thread::id());
        }
        else
        {
            // We are killing ourselves. Detach so the thread object cleans up naturally.
            m_thread->detach();
            m_threadId.store(std::thread::id());
            // Signal Process() (running on this thread) to exit without touching
            // 'this' again — the owning object is about to be freed.
            if (t_self_exit) *t_self_exit = true;
            if (t_detached) *t_detached = true;
            m_startGate.Leave();     // exited from its start handler: never reaches the gate
        }
    }

    // The thread has finished (or, on a self-exit, is in its last handler):
    // stop watchdog checks. Not earlier, so a thread that hangs while
    // ExitThread() waits for it is still reported.
    DisarmWatchdog();

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_threadId.store(std::thread::id());
        m_thread.reset();

        // Normally empty. After a self-exit the loop returns without draining,
        // so anything still queued is discarded here.
        discardedHigh->swap(m_highQueue);
        discardedNormal->swap(m_normalQueue);

        // Final cleanup notification
        m_cvNotFull.notify_all();

        // The exit is finished: a concurrent ExitThread() returns, and the
        // next CreateThread() may start the thread again. From
        // here on nothing touches a member: that caller (the destructor) may
        // free this object, so the report uses a copy of the name.
        name.Set(THREAD_NAME.c_str());
        m_exitClaimed = false;
        m_cvExitDone.notify_all();
    }

    discarded += CancelAll(*discardedHigh) + CancelAll(*discardedNormal);
    ReportDiscarded(discarded, name.Get());
}

//----------------------------------------------------------------------------
// DispatchDelegate
//----------------------------------------------------------------------------
bool StdlibThread::DispatchDelegate(std::shared_ptr<dmq::DelegateMsg> msg)
{
    // A delegate always posts a message: null is a library bug
    DMQ_ASSERT_TRUE(msg != nullptr);

    // Early check, though we re-check inside lock for safety
    if (m_exit.load()) {
        ReportNotRunning(THREAD_NAME.c_str());
        return false;
    }

    std::unique_lock<std::mutex> lk(m_mutex);

    // Under m_mutex: CreateThread() and ExitThread() set m_thread and m_exit
    // under it. Not created yet, or exiting: reported as on the other ports,
    // before the full-queue policy (an exiting thread isn't full).
    if (!m_thread.has_value() || m_exit.load()) {
        lk.unlock();
        ReportNotRunning(THREAD_NAME.c_str());
        return false;
    }

    // [BACK PRESSURE / DROP / FAULT / TIMEOUT LOGIC]
    if (MAX_QUEUE_SIZE > 0 && (m_highQueue.size() + m_normalQueue.size()) >= MAX_QUEUE_SIZE)
    {
        if (FULL_POLICY == FullPolicy::DROP)
        {
            size_t depth = m_highQueue.size() + m_normalQueue.size();
            lk.unlock();
            dmq::ReportError(dmq::ErrorSource::THREAD, static_cast<int>(dmq::ThreadError::QUEUE_DROPPED), static_cast<int>(depth), 0, 0, THREAD_NAME.c_str());
            if (m_droppedHandler)
                m_droppedHandler(depth);
            return false;  // reported above; caller is not stalled, no allocation wasted
        }

        if (FULL_POLICY == FullPolicy::FAULT)
        {
            // Released first: the fault handler may log, and a log handler may
            // post to this thread
            lk.unlock();
            printf("[Thread] CRITICAL: Queue full on thread '%s'! TRIGGERING FAULT.\n", THREAD_NAME.c_str());
            DMQ_ASSERT_TRUE(false);
            return false;
        }

        if (FULL_POLICY == FullPolicy::TIMEOUT)
        {
            bool hasSpace = m_cvNotFull.wait_for(lk, m_dispatchTimeout, [this]() {
                return (m_highQueue.size() + m_normalQueue.size()) < MAX_QUEUE_SIZE || m_exit.load();
            });
            if (!hasSpace) {
                size_t depth = m_highQueue.size() + m_normalQueue.size();
                lk.unlock();
                DMQ_LOG_WRN("Thread", "queue post timed out on \'%s\' (possible deadlock): message dropped", THREAD_NAME.c_str());
                dmq::ReportError(dmq::ErrorSource::THREAD, static_cast<int>(dmq::ThreadError::QUEUE_TIMEOUT), static_cast<int>(depth), 0, 0, THREAD_NAME.c_str());
                if (m_droppedHandler)
                    m_droppedHandler(depth);
                return false;
            }
            // space found — fall through to push
        }

    }

    // If using XALLOCATOR explicit operator new required. See xallocator.h.
    auto threadMsg = xmake_shared<ThreadMsg>(ThreadMsg::DISPATCH_DELEGATE, msg);
#if defined(DMQ_DATABUS_TOOLS)
    threadMsg->SetEnqueueTime(dmq::HighResClock::now());
#endif

    // Exit started, or the thread ended (and a CreateThread() may have failed),
    // while a TIMEOUT wait had the lock released: abort
    if (m_exit.load() || !m_thread.has_value()) {
        lk.unlock();
        ReportNotRunning(THREAD_NAME.c_str());
        return false;
    }

    if (threadMsg->GetPriority() == dmq::Priority::URGENT)
        m_highQueue.push_back(threadMsg);
    else
        m_normalQueue.push_back(threadMsg);

#if defined(DMQ_DATABUS_TOOLS)
    // Snapshot size while holding m_mutex
    size_t currentDepth = (m_highQueue.size() + m_normalQueue.size());
#endif

    m_cv.notify_one();
    lk.unlock(); // Release producer-blocking lock early

#if defined(DMQ_DATABUS_TOOLS)
    // Update monitoring stats under the separate stats mutex
    {
        std::lock_guard<std::mutex> lock(m_statsMutex);
        if (currentDepth > m_queueDepthMaxWindow) m_queueDepthMaxWindow = currentDepth;
        if (currentDepth > m_queueDepthMaxAll) m_queueDepthMaxAll = currentDepth;
    }
#endif

    return true;
}

//----------------------------------------------------------------------------
// WatchdogCheckAll
//----------------------------------------------------------------------------
void StdlibThread::WatchdogCheckAll()
{
    // Report every expired thread to the watchdog hook under the lock, then
    // fault once after releasing it (WatchdogHandler() logs)
    dmq::os::detail::WatchdogReport report;
    {
        const std::lock_guard<dmq::RecursiveMutex> lock(GetWatchdogLock());
        StdlibThread* p = GetWatchdogHead();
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
void StdlibThread::DisarmWatchdog()
{
    // Under the lock, so a WatchdogCheckAll() in progress never pairs the old
    // heartbeat with a new timeout (a thread created again)
    const std::lock_guard<dmq::RecursiveMutex> lock(GetWatchdogLock());
    m_watchdog.Disarm();
}

//----------------------------------------------------------------------------
// GetWatchdogHead
//----------------------------------------------------------------------------
StdlibThread*& StdlibThread::GetWatchdogHead()
{
    static StdlibThread* head = nullptr;
    return head;
}

//----------------------------------------------------------------------------
// GetWatchdogLock
//----------------------------------------------------------------------------
dmq::RecursiveMutex& StdlibThread::GetWatchdogLock()
{
    static dmq::detail::Immortal<dmq::RecursiveMutex> s_lock;
    return s_lock.Get();
}

//----------------------------------------------------------------------------
// Process
//----------------------------------------------------------------------------
void StdlibThread::Process()
{
    // selfExit is set by ExitThread() when the thread destroys its own owner.
    // It lives on this stack frame so it remains valid even after 'this' is freed.
    bool selfExit = false;
    t_self_exit = &selfExit;
    bool detached = false;
    t_detached = &detached;

    // Signals the joining ExitThread() as Process() returns, on every path.
    // Declared first, so it runs last (after the exit handler), and holds the
    // promise itself: setting it never touches 'this', which a self-exit may
    // have freed.
    struct LoopDone
    {
        std::promise<void> promise;
        ~LoopDone() { promise.set_value(); }
    } loopDone{ std::move(*m_loopDonePromise) };

    // Exit and idle handlers are copied onto this stack frame so they work on
    // every return path, including a self-exit where 'this' may already be freed.
    // The exit handler gets a full hang limit of its own (not after a detach:
    // the Thread may be gone, and nothing waits for it)
    ThreadExitGuard exitGuard(m_exitHandler, &m_progress, &detached);
    ThreadIdleTimer idle(m_idleHandler, m_idleInterval);

    // Wait for CreateThread() to finish constructing m_thread
    { std::lock_guard<std::mutex> lock(m_mutex); }

    // dmq::ThisThread::GetCurrent() returns this thread from here on. Declared
    // after exitGuard, so it is cleared again before the exit handler runs.
    dmq::CurrentThreadScope currentScope(this);

    // Pin to the cores set by SetCoreAffinity(), before any user code runs here
    const bool pinned = dmq::os::detail::SetCurrentThreadCoreAffinity(m_coreMask);
    DMQ_ASSERT_TRUE(pinned);
    (void)pinned;

    // Record the OS id for SetPriority(), and apply a band set before CreateThread()
    dmq::os::detail::StartDesktopPriority(m_priority, THREAD_NAME.c_str());

    if (m_startHandler)
        m_startHandler();

    // A start handler that exited this thread (ExitThread() on itself) leaves
    // right after the signal below: once CreateThread() returns, the Thread may
    // be destroyed, so nothing after the signal may touch 'this'.
    const bool exitedInStart = selfExit;

    // Signal that the thread has started processing to notify CreateThread.
    // From a local: the caller may destroy this object once it is signaled.
    std::promise<void> startPromise = std::move(*m_threadStartPromise);
    startPromise.set_value();
    if (exitedInStart) { t_self_exit = nullptr; t_detached = nullptr; return; }

    // Optional start gate: wait here, ready but processing nothing, until it opens
    if (m_startGate.Enabled())
    {
        const bool opened = m_startGate.Wait(m_exit);
        m_startGate.Passed();
        if (!opened)
        {
            // ExitThread() while held: leave without running any message.
            // ExitThread() cancels what is still queued once this thread ends.
            t_self_exit = nullptr; t_detached = nullptr;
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
        {
            std::unique_lock<std::mutex> lk(m_mutex);

            // Wait for message to be added to the queue.
            // If watchdog active, use a finite timeout so we can periodically refresh
            // the watchdog heartbeat while idle. If an idle handler is set, wake no later
            // than when it is due. Otherwise, block forever.
            auto predicate = [this]() { return !(m_highQueue.empty() && m_normalQueue.empty()) || m_exit.load(); };
            // Wake up frequently to ensure heartbeat is updated while idle (negative = forever)
            const auto waitTime = idle.WaitTimeUs(m_watchdog.HeartbeatWait());
            if (waitTime >= std::chrono::microseconds::zero())
                m_cv.wait_for(lk, waitTime, predicate);
            else
                m_cv.wait(lk, predicate);

            // Whatever runs next (a message, the idle handler) gets the full timeout
            m_watchdog.Beat();

            // If empty and exit is true, we should exit.
            if ((m_highQueue.empty() && m_normalQueue.empty()))
            {
                if (m_exit.load()) { t_self_exit = nullptr; t_detached = nullptr; return; }
                if (!idle.IsDue())
                    continue;
                // Idle handler is due: fall through with no message
            }
            else
            {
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
                {
                    m_cvNotFull.notify_one();
                }
            }
        }

        if (!msg)
        {
            idle.Run();
            continue;
        }

        switch (msg->GetId())
        {
            case ThreadMsg::DISPATCH_DELEGATE:
            {
#if defined(DMQ_DATABUS_TOOLS)
                // Update latency stats before invoking
                const dmq::HighResClock::duration latency = dmq::HighResClock::now() - msg->GetEnqueueTime();
                {
                    std::lock_guard<std::mutex> lock(m_statsMutex);
                    m_latencyTotalWindow += latency;
                    m_latencyCountWindow++;
                    if (latency > m_latencyMaxWindow) m_latencyMaxWindow = latency;
                    if (latency > m_latencyMaxAll) m_latencyMaxAll = latency;
                    m_dispatchCountAll++;
                }
#endif

                auto delegateMsg = msg->GetData();
                DMQ_ASSERT_TRUE(delegateMsg != nullptr);   // DispatchDelegate() checks it
                {
                    auto invoker = delegateMsg->GetInvoker();
                    DMQ_ASSERT_TRUE(invoker != nullptr);        // every DelegateMsg has one
                    {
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
                            t_self_exit = nullptr; t_detached = nullptr;
                            return;
                        }
                        // Progress for ExitThread()'s bounded wait (single writer)
                        m_progress.store(m_progress.load() + 1u);
#if defined(DMQ_DATABUS_TOOLS)
                        const dmq::HighResClock::duration invokeTime = dmq::HighResClock::now() - start;
                        {
                            std::lock_guard<std::mutex> lock(m_statsMutex);
                            m_invokeTotalWindow += invokeTime;
                            m_invokeCountWindow++;
                            if (invokeTime > m_invokeMaxWindow) m_invokeMaxWindow = invokeTime;
                            if (invokeTime > m_invokeMaxAll) m_invokeMaxAll = invokeTime;
                        }
#endif
                    }
                }
                break;
            }

            default:
                DMQ_ASSERT();
                break;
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

        // msg goes out of scope here — may trigger self-destruction of 'this'.
        // After this point do not access any member; check selfExit in while().
    }
    t_self_exit = nullptr; t_detached = nullptr;
}

#if defined(DMQ_DATABUS_TOOLS)
//----------------------------------------------------------------------------
// SnapshotStats
//----------------------------------------------------------------------------
StdlibThread::ThreadStats StdlibThread::SnapshotStats()
{
    // Need m_mutex only for (m_highQueue.size() + m_normalQueue.size())
    size_t currentDepth = GetQueueSize();

    std::lock_guard<std::mutex> lock(m_statsMutex);
    ThreadStats stats;
    stats.cpu_name = CPU_NAME;
    stats.thread_name = THREAD_NAME;
    stats.queue_depth = currentDepth;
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

    return stats;
}
#endif

} // namespace dmq::os

#endif // DMQ_THREAD_STDLIB
