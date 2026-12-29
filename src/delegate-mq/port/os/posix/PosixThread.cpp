// Compiles to nothing unless DMQ_THREAD_POSIX is selected, so every DelegateMQ source
// file can be added to a build (see src/DelegateMQ.cpp).
#include "delegate-mq/delegate/DelegateSelect.h"
#if defined(DMQ_THREAD_POSIX)

#include "delegate-mq/DelegateMQ.h"
#include "PosixThread.h"
#include <cstdio>
#include <stdexcept>
#include "delegate-mq/port/os/common/ThreadHooks.h"
#include "delegate-mq/port/os/common/CoreAffinity.h"
#include "delegate-mq/port/os/common/DesktopPriority.h"
#include "delegate-mq/extras/util/Fault.h"
#include "delegate-mq/port/os/common/HangGuard.h"
#include <new>
#include <cerrno>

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

namespace {
// Wait-forever lock and wait: they fail only on misuse (a destroyed or
// uninitialized mutex), and carrying on would run the section unlocked
void LockMutex(pthread_mutex_t* mutex)
{
    const int err = pthread_mutex_lock(mutex);
    DMQ_ASSERT_TRUE(err == 0);
    (void)err;
}

void WaitCond(pthread_cond_t* cond, pthread_mutex_t* mutex)
{
    const int err = pthread_cond_wait(cond, mutex);
    DMQ_ASSERT_TRUE(err == 0);
    (void)err;
}

// Holds a mutex for a scope, so an exception (a bad_alloc from a queue push
// or a string copy) never leaves it held. Unlock() releases it early.
class MutexLock
{
public:
    explicit MutexLock(pthread_mutex_t* mutex) : m_mutex(mutex) { LockMutex(mutex); }
    ~MutexLock() { if (m_mutex) pthread_mutex_unlock(m_mutex); }
    void Unlock() { pthread_mutex_unlock(m_mutex); m_mutex = nullptr; }
    MutexLock(const MutexLock&) = delete;
    MutexLock& operator=(const MutexLock&) = delete;
private:
    pthread_mutex_t* m_mutex;
};
} // namespace

//----------------------------------------------------------------------------
// MakeAbsTimeout
//----------------------------------------------------------------------------
void PosixThread::MakeAbsTimeout(dmq::Duration timeout, struct timespec& ts)
{
    clock_gettime(CLOCK_MONOTONIC, &ts);
    // Saturated (10 years is "forever" here): a longer timeout would overflow
    // the nanosecond count or tv_sec, and pthread_cond_timedwait() would fail
    // at once with EINVAL, turning the wait into a spin
    constexpr std::chrono::hours MAX_WAIT{24 * 365 * 10};
    if (timeout > std::chrono::duration_cast<dmq::Duration>(MAX_WAIT))
        timeout = std::chrono::duration_cast<dmq::Duration>(MAX_WAIT);
    if (timeout < dmq::Duration::zero())
        timeout = dmq::Duration::zero();
    long long ns = std::chrono::duration_cast<std::chrono::nanoseconds>(timeout).count();
    ts.tv_sec += static_cast<time_t>(ns / 1000000000LL);
    ts.tv_nsec += static_cast<long>(ns % 1000000000LL);
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_nsec -= 1000000000L;
        ts.tv_sec += 1;
    }
}

//----------------------------------------------------------------------------
// Thread
//----------------------------------------------------------------------------
PosixThread::PosixThread(const char* threadName, size_t maxQueueSize, FullPolicy fullPolicy, dmq::Duration dispatchTimeout, const char* cpuName)
    : THREAD_NAME(threadName)
    , CPU_NAME(cpuName)
    , MAX_QUEUE_SIZE(maxQueueSize == 0 ? dmq::THREAD_DESKTOP_QUEUE_SIZE : maxQueueSize)
    , FULL_POLICY(fullPolicy)
    , m_dispatchTimeout(dispatchTimeout)
    , m_exit(false)
{
    DMQ_ASSERT_TRUE(pthread_mutex_init(&m_startMutex, nullptr) == 0);
    DMQ_ASSERT_TRUE(pthread_mutex_init(&m_mutex, nullptr) == 0);

    // Every condition variable uses CLOCK_MONOTONIC (not the default CLOCK_REALTIME)
    // so pthread_cond_timedwait() deadlines are immune to wall-clock jumps (NTP
    // steps, manual clock changes) -- consistent with dmq::Clock (std::chrono::
    // steady_clock) being what dmq::Duration/dmq::TimePoint are measured against.
    pthread_condattr_t attr;
    DMQ_ASSERT_TRUE(pthread_condattr_init(&attr) == 0);
    DMQ_ASSERT_TRUE(pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) == 0);
    DMQ_ASSERT_TRUE(pthread_cond_init(&m_cvNotEmpty, &attr) == 0);
    DMQ_ASSERT_TRUE(pthread_cond_init(&m_cvNotFull, &attr) == 0);
    DMQ_ASSERT_TRUE(pthread_cond_init(&m_cvExitDone, &attr) == 0);
    // The start wait is timed too (HangGuard.h): a CLOCK_REALTIME condition
    // with MakeAbsTimeout()'s monotonic deadline would time out at once
    DMQ_ASSERT_TRUE(pthread_cond_init(&m_startCv, &attr) == 0);
    pthread_condattr_destroy(&attr);
}

//----------------------------------------------------------------------------
// ~Thread
//----------------------------------------------------------------------------
PosixThread::~PosixThread()
{
    // First: ThreadMonitor (DMQ_DATABUS_TOOLS) stops polling this thread
    NotifyThreadDestroyed(this);

    ExitThread();

    {
        const std::lock_guard<dmq::RecursiveMutex> lock(GetWatchdogLock());
        PosixThread** pp = &GetWatchdogHead();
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

    pthread_cond_destroy(&m_cvExitDone);
    pthread_cond_destroy(&m_cvNotFull);
    pthread_cond_destroy(&m_cvNotEmpty);
    pthread_mutex_destroy(&m_mutex);
    pthread_cond_destroy(&m_startCv);
    pthread_mutex_destroy(&m_startMutex);
}

//----------------------------------------------------------------------------
// CreateThread
//----------------------------------------------------------------------------
bool PosixThread::CreateThread(std::optional<dmq::Duration> watchdogTimeout)
{
    if (!m_threadCreated)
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
        m_started = false;
        m_loopDonePromise.emplace();
        m_loopDoneFuture.emplace(m_loopDonePromise->get_future());

#if defined(__linux__)
        // Built before the lock: copying a string may throw
        const dmq::xstring shortName = THREAD_NAME.substr(0, 15);
#endif
        // Held until m_thread is stored and named. Process() takes this lock
        // before running the start handler, which may call IsCurrentThread() or
        // dispatch to this thread (both read m_thread).
        LockMutex(&m_mutex);
        int rc = pthread_create(&m_thread, nullptr, &PosixThread::ThreadEntry, this);
        if (rc != 0) {
            pthread_mutex_unlock(&m_mutex);
            DisarmWatchdog();  // no thread to refresh the heartbeat
            m_startGate.OnCreateFailed();
            DMQ_LOG_ERR("Thread", "'%s' create failed: pthread_create error %d", THREAD_NAME.c_str(), rc);
            return false;
        }
        m_threadCreated = true;
        m_currentId.store(m_thread);
        m_hasCurrentId.store(true);

        // Set the thread name for debugging (glibc extension, name truncated to
        // 15 chars + NUL -- Linux's TASK_COMM_LEN limit). Not part of the POSIX
        // standard, so this is opportunistic and guarded rather than depended on.
#if defined(__linux__)
        // Result ignored: the name is only for tools, the thread works without it
        (void)pthread_setname_np(m_thread, shortName.c_str());
#endif
        pthread_mutex_unlock(&m_mutex);

        // Wait for the thread to enter the Process method, bounded: a start
        // handler that never returns faults, naming the thread
        LockMutex(&m_startMutex);
        {
            dmq::detail::HangDeadline deadline;
            while (!m_started) {
                struct timespec ts;
                MakeAbsTimeout(std::chrono::duration_cast<dmq::Duration>(dmq::detail::HangStep()), ts);
                const int err = pthread_cond_timedwait(&m_startCv, &m_startMutex, &ts);
                DMQ_ASSERT_TRUE(err == 0 || err == ETIMEDOUT);
                if (!m_started && deadline.Expired()) {
                    pthread_mutex_unlock(&m_startMutex);   // the error and log handlers may lock
                    DMQ_HUNG_WAIT(THREAD_NAME.c_str(), dmq::HangWait::START);
                }
            }
        }
        pthread_mutex_unlock(&m_startMutex);

        // Caller wants a watchdog timer?
        if (watchdogMs != 0)
        {

            // Add to watchdog registry if not already present
            {
                dmq::LockGuard<dmq::RecursiveMutex> lock(GetWatchdogLock());
                bool found = false;
                PosixThread* p = GetWatchdogHead();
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
// ThreadEntry
//----------------------------------------------------------------------------
void* PosixThread::ThreadEntry(void* arg)
{
    static_cast<PosixThread*>(arg)->Process();
    return nullptr;
}

//----------------------------------------------------------------------------
// GetThreadId
//----------------------------------------------------------------------------
pthread_t PosixThread::GetThreadId()
{
    // The atomic copy, not m_thread: CreateThread() writes m_thread while
    // another thread may be asking. A value-initialized id when not running.
    return m_hasCurrentId.load() ? m_currentId.load() : pthread_t{};
}

//----------------------------------------------------------------------------
// GetCurrentThreadId
//----------------------------------------------------------------------------
pthread_t PosixThread::GetCurrentThreadId()
{
    return pthread_self();
}

//----------------------------------------------------------------------------
// IsCurrentThread
//----------------------------------------------------------------------------
bool PosixThread::IsCurrentThread()
{
    // The atomic copy, not m_thread: the next CreateThread() writes m_thread
    // while another thread may be asking (#61)
    if (!m_hasCurrentId.load())
        return false;
    return pthread_equal(pthread_self(), m_currentId.load()) != 0;
}

//----------------------------------------------------------------------------
// GetQueueSize
//----------------------------------------------------------------------------
size_t PosixThread::GetQueueSize()
{
    LockMutex(&m_mutex);
    size_t size = (m_highQueue.size() + m_normalQueue.size());
    pthread_mutex_unlock(&m_mutex);
    return size;
}

void PosixThread::Sleep(dmq::Duration timeout) {
    dmq::ThisThread::sleep_for(timeout);
}

//----------------------------------------------------------------------------
// SetPriority
//----------------------------------------------------------------------------
bool PosixThread::SetPriority(ThreadPriority band, int /*step*/)
{
    return dmq::os::detail::SetDesktopPriority(m_priority, band);
}

//----------------------------------------------------------------------------
// ExitThread
//----------------------------------------------------------------------------
void PosixThread::ExitThread(ExitPolicy policy)
{
    // Messages taken off the queues without being invoked; canceled outside the
    // lock. Created only once this call owns the exit: a std::deque may
    // allocate as it is constructed, and ExitThread() on a thread that isn't
    // running (the destructor after an exit, a static Thread) allocates nothing.
    std::optional<decltype(m_highQueue)> discardedHigh;
    std::optional<decltype(m_normalQueue)> discardedNormal;

    MutexLock lock(&m_mutex);   // emplace() below may throw

    if (!m_threadCreated) {
        lock.Unlock();
        return;
    }

    // Another ExitThread() is already shutting this thread down: only one call
    // may join (or detach) it
    if (m_exitClaimed)
    {
        // The atomic id: the claiming call joins m_thread outside the lock,
        // and the OS may reuse an ended thread's pthread_t
        if (IsCurrentThread())
        {
            // On the thread itself (a handler run by an ExitPolicy::DRAIN exit):
            // end the loop after this handler. The other call joins, and
            // cancels and reports what is still queued.
            lock.Unlock();
            if (t_self_exit) *t_self_exit = true;
            return;
        }
        // From another thread: return once that exit is finished. Bounded:
        // the other call is waiting for this thread to end.
        dmq::detail::HangDeadline deadline(m_progress.load());
        while (m_exitClaimed) {
            struct timespec ts;
            MakeAbsTimeout(std::chrono::duration_cast<dmq::Duration>(dmq::detail::HangStep()), ts);
            const int err = pthread_cond_timedwait(&m_cvExitDone, &m_mutex, &ts);
            DMQ_ASSERT_TRUE(err == 0 || err == ETIMEDOUT);
            if (m_exitClaimed && deadline.Expired(m_progress.load())) {
                dmq::ErrorName hung;
                hung.Set(THREAD_NAME.c_str());
                lock.Unlock();   // the error and log handlers may lock
                DMQ_HUNG_WAIT(hung.Get(), dmq::HangWait::EXIT_OTHER);
            }
        }
        lock.Unlock();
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

    // DISCARD: empty the queues, so the loop ends after the message it is running
    if (policy == ExitPolicy::DISCARD)
    {
        discardedHigh->swap(m_highQueue);
        discardedNormal->swap(m_normalQueue);
    }

    // No exit message: the loop ends on m_exit once the queues are empty
    // (DRAIN runs what is queued first)

    // Wake up consumers
    pthread_cond_signal(&m_cvNotEmpty);
    // Wake up blocked producers (DispatchDelegate)
    pthread_cond_broadcast(&m_cvNotFull);

    lock.Unlock();

    size_t discarded = CancelAll(*discardedHigh) + CancelAll(*discardedNormal);

    // A thread held at its start gate isn't waiting on its queue: wake it so it
    // sees the exit flag (set above) and leaves. Never touches the gate itself,
    // which may be destroyed once the thread is released.
    m_startGate.Wake();

    // Prevent deadlock if ExitThread is called from within the thread itself
    if (!pthread_equal(pthread_self(), m_thread))
    {
        // Wait for the loop to end before pthread_join(), bounded: a handler
        // that never returns, or one deadlocked with this caller, faults naming
        // the thread. A finished message restarts the limit, so an
        // ExitPolicy::DRAIN of slow handlers never faults.
        dmq::detail::HangDeadline deadline(m_progress.load());
        while (m_loopDoneFuture->wait_for(dmq::detail::HangStep()) != std::future_status::ready) {
            if (deadline.Expired(m_progress.load()))
                DMQ_HUNG_WAIT(THREAD_NAME.c_str(), dmq::HangWait::EXIT_SIGNAL);
        }
        // Fails only on misuse (a thread already joined or detached), which
        // the claim above rules out
        const int joined = pthread_join(m_thread, nullptr);
        DMQ_ASSERT_TRUE(joined == 0);
        (void)joined;
        // At once, so no thread created from here on can reuse the id
        m_hasCurrentId.store(false);
    }
    else
    {
        // We are killing ourselves. Detach so the OS cleans up the thread naturally.
        (void)pthread_detach(m_thread);   // a joinable thread, detached once: can't fail
        m_hasCurrentId.store(false);
        // Signal Process() (running on this thread) to exit without touching
        // 'this' again — the owning object is about to be freed.
        if (t_self_exit) *t_self_exit = true;
        if (t_detached) *t_detached = true;
        m_startGate.Leave();     // exited from its start handler: never reaches the gate
    }

    // The thread has finished (or, on a self-exit, is in its last handler):
    // stop watchdog checks. Not earlier, so a thread that hangs while
    // ExitThread() waits for it is still reported.
    DisarmWatchdog();

    LockMutex(&m_mutex);
    m_threadCreated = false;
    // Normally empty. After a self-exit the loop returns without draining,
    // so anything still queued is discarded here.
    discardedHigh->swap(m_highQueue);
    discardedNormal->swap(m_normalQueue);
    // Final cleanup notification
    pthread_cond_broadcast(&m_cvNotFull);
    // The exit is finished: a concurrent ExitThread() returns, and the next
    // CreateThread() may start the thread again. From here on nothing touches
    // a member: that caller (the destructor) may free this object, so the
    // report uses a copy of the name.
    dmq::ErrorName name;
    name.Set(THREAD_NAME.c_str());
    m_exitClaimed = false;
    pthread_cond_broadcast(&m_cvExitDone);
    pthread_mutex_unlock(&m_mutex);

    discarded += CancelAll(*discardedHigh) + CancelAll(*discardedNormal);
    ReportDiscarded(discarded, name.Get());
}

//----------------------------------------------------------------------------
// DispatchDelegate
//----------------------------------------------------------------------------
bool PosixThread::DispatchDelegate(std::shared_ptr<dmq::DelegateMsg> msg)
{
    // A delegate always posts a message: null is a library bug
    DMQ_ASSERT_TRUE(msg != nullptr);

    if (m_exit.load() || !m_threadCreated) {
        ReportNotRunning(THREAD_NAME.c_str());
        return false;
    }

    // Allocated before the lock: a bad_alloc (fixed-block pool empty) must not
    // leave m_mutex held. If using XALLOCATOR explicit operator new required.
    // See xallocator.h.
    auto threadMsg = xmake_shared<ThreadMsg>(ThreadMsg::DISPATCH_DELEGATE, msg);

    MutexLock lock(&m_mutex);

    // Re-checked under the lock, before the full-queue policy (an exiting
    // thread isn't full): ExitThread() sets m_exit, and clears
    // m_threadCreated, under m_mutex
    if (m_exit.load() || !m_threadCreated) {
        lock.Unlock();
        ReportNotRunning(THREAD_NAME.c_str());
        return false;
    }

    // [BACK PRESSURE / DROP / FAULT / TIMEOUT LOGIC]
    if (MAX_QUEUE_SIZE > 0 && (m_highQueue.size() + m_normalQueue.size()) >= MAX_QUEUE_SIZE)
    {
        if (FULL_POLICY == FullPolicy::DROP)
        {
            size_t depth = m_highQueue.size() + m_normalQueue.size();
            lock.Unlock();
            dmq::ReportError(dmq::ErrorSource::THREAD, static_cast<int>(dmq::ThreadError::QUEUE_DROPPED), static_cast<int>(depth), 0, 0, THREAD_NAME.c_str());
            if (m_droppedHandler)
                m_droppedHandler(depth);
            return false; // reported above
        }

        if (FULL_POLICY == FullPolicy::FAULT)
        {
            lock.Unlock();
            printf("[Thread] CRITICAL: Queue full on thread '%s'! TRIGGERING FAULT.\n", THREAD_NAME.c_str());
            DMQ_ASSERT_TRUE(false);
            return false;
        }

        if (FULL_POLICY == FullPolicy::TIMEOUT)
        {
            struct timespec ts;
            MakeAbsTimeout(m_dispatchTimeout, ts);
            bool hasSpace = false;
            while (true)
            {
                if ((m_highQueue.size() + m_normalQueue.size()) < MAX_QUEUE_SIZE || m_exit.load())
                {
                    hasSpace = true;
                    break;
                }
                int rc = pthread_cond_timedwait(&m_cvNotFull, &m_mutex, &ts);
                if (rc == ETIMEDOUT)
                {
                    hasSpace = false;
                    break;
                }
            }
            if (!hasSpace)
            {
                size_t depth = m_highQueue.size() + m_normalQueue.size();
                lock.Unlock();
                DMQ_LOG_WRN("Thread", "queue post timed out on \'%s\' (possible deadlock): message dropped", THREAD_NAME.c_str());
                dmq::ReportError(dmq::ErrorSource::THREAD, static_cast<int>(dmq::ThreadError::QUEUE_TIMEOUT), static_cast<int>(depth), 0, 0, THREAD_NAME.c_str());
                if (m_droppedHandler)
                    m_droppedHandler(depth);
                return false;
            }
            // space found (or exit signaled) — fall through to push/abort check below
        }
    }

    // Exit started, or the thread ended (and a CreateThread() may have failed),
    // while a TIMEOUT wait had the lock released: abort
    if (m_exit.load() || !m_threadCreated)
    {
        lock.Unlock();
        ReportNotRunning(THREAD_NAME.c_str());
        return false;
    }

#if defined(DMQ_DATABUS_TOOLS)
    // Stamped once queued: a TIMEOUT wait isn't queue latency
    threadMsg->SetEnqueueTime(dmq::HighResClock::now());
#endif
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

    pthread_cond_signal(&m_cvNotEmpty);
    lock.Unlock();

    return true;
}

//----------------------------------------------------------------------------
// Process
//----------------------------------------------------------------------------
void PosixThread::Process()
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

    // Wait for CreateThread() to finish storing m_thread
    LockMutex(&m_mutex);
    pthread_mutex_unlock(&m_mutex);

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

    // Signal that the thread has started processing to notify CreateThread
    LockMutex(&m_startMutex);
    m_started = true;
    pthread_cond_signal(&m_startCv);
    pthread_mutex_unlock(&m_startMutex);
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

        LockMutex(&m_mutex);

        auto queueReady = [this]() { return !(m_highQueue.empty() && m_normalQueue.empty()) || m_exit.load(); };

        // Wait for message to be added to the queue.
        // If watchdog active, use a finite timeout so we can periodically refresh
        // the watchdog heartbeat while idle. If an idle handler is set, wake no later
        // than when it is due. Otherwise, block forever (negative wait time).
        const auto waitTime = idle.WaitTimeUs(m_watchdog.HeartbeatWait());
        if (waitTime >= std::chrono::microseconds::zero())
        {
            struct timespec ts;
            MakeAbsTimeout(std::chrono::duration_cast<dmq::Duration>(waitTime), ts);
            while (!queueReady())
            {
                int rc = pthread_cond_timedwait(&m_cvNotEmpty, &m_mutex, &ts);
                if (rc == ETIMEDOUT)
                    break; // Timeout reached, loop again to refresh the heartbeat
            }
        }
        else
        {
            while (!queueReady())
                WaitCond(&m_cvNotEmpty, &m_mutex);
        }

        // Whatever runs next (a message, the idle handler) gets the full timeout
        m_watchdog.Beat();

        // If queue still empty, either exit (if requested), run the idle handler
        // if it is due, or loop again (timeout).
        if (m_highQueue.empty() && m_normalQueue.empty())
        {
            bool doExit = m_exit.load();
            pthread_mutex_unlock(&m_mutex);
            if (doExit) { t_self_exit = nullptr; t_detached = nullptr; return; }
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
            pthread_cond_signal(&m_cvNotFull);

        pthread_mutex_unlock(&m_mutex);

        switch (msg->GetId())
        {
            case ThreadMsg::DISPATCH_DELEGATE:
            {
#if defined(DMQ_DATABUS_TOOLS)
                // Update latency stats before invoking
                const dmq::HighResClock::duration latency = dmq::HighResClock::now() - msg->GetEnqueueTime();
                {
                    LockMutex(&m_mutex);
                    m_latencyTotalWindow += latency;
                    m_latencyCountWindow++;
                    if (latency > m_latencyMaxWindow) m_latencyMaxWindow = latency;
                    if (latency > m_latencyMaxAll) m_latencyMaxAll = latency;
                    m_dispatchCountAll++;
                    pthread_mutex_unlock(&m_mutex);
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
                    t_self_exit = nullptr; t_detached = nullptr;
                    return;
                }
                // Progress for ExitThread()'s bounded wait (single writer)
                m_progress.store(m_progress.load() + 1u);
#if defined(DMQ_DATABUS_TOOLS)
                const dmq::HighResClock::duration invokeTime = dmq::HighResClock::now() - start;
                {
                    LockMutex(&m_mutex);
                    m_invokeTotalWindow += invokeTime;
                    m_invokeCountWindow++;
                    if (invokeTime > m_invokeMaxWindow) m_invokeMaxWindow = invokeTime;
                    if (invokeTime > m_invokeMaxAll) m_invokeMaxAll = invokeTime;
                    pthread_mutex_unlock(&m_mutex);
                }
#endif
                break;
            }

            default:
            {
                DMQ_ASSERT();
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

        // msg goes out of scope here — may trigger self-destruction of 'this'.
        // After this point do not access any member; check selfExit in while().
    }
    t_self_exit = nullptr; t_detached = nullptr;
}

//----------------------------------------------------------------------------
// WatchdogCheckAll
//----------------------------------------------------------------------------
void PosixThread::WatchdogCheckAll()
{
    // Report every expired thread to the watchdog hook under the lock, then
    // fault once after releasing it (WatchdogHandler() logs)
    dmq::os::detail::WatchdogReport report;
    {
        const dmq::LockGuard<dmq::RecursiveMutex> lock(GetWatchdogLock());
        PosixThread* p = GetWatchdogHead();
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
void PosixThread::DisarmWatchdog()
{
    // Under the lock, so a WatchdogCheckAll() in progress never pairs the old
    // heartbeat with a new timeout (a thread created again)
    dmq::LockGuard<dmq::RecursiveMutex> lock(GetWatchdogLock());
    m_watchdog.Disarm();
}

//----------------------------------------------------------------------------
// GetWatchdogHead
//----------------------------------------------------------------------------
PosixThread*& PosixThread::GetWatchdogHead()
{
    static PosixThread* head = nullptr;
    return head;
}

//----------------------------------------------------------------------------
// GetWatchdogLock
//----------------------------------------------------------------------------
dmq::RecursiveMutex& PosixThread::GetWatchdogLock()
{
    static dmq::detail::Immortal<dmq::RecursiveMutex> s_lock;
    return s_lock.Get();
}

#if defined(DMQ_DATABUS_TOOLS)
//----------------------------------------------------------------------------
// SnapshotStats
//----------------------------------------------------------------------------
PosixThread::ThreadStats PosixThread::SnapshotStats()
{
    MutexLock lock(&m_mutex);   // the stats copy strings: may throw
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

    return stats;
}
#endif

} // namespace dmq::os

#endif // DMQ_THREAD_POSIX
