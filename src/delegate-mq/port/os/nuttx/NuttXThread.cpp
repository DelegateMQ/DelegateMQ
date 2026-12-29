// Compiles to nothing unless DMQ_THREAD_NUTTX is selected, so every DelegateMQ source
// file can be added to a build (see src/DelegateMQ.cpp).
#include "delegate-mq/delegate/DelegateSelect.h"
#if defined(DMQ_THREAD_NUTTX)

#include "delegate-mq/DelegateMQ.h"
#include "NuttXThread.h"
#include "delegate-mq/port/os/common/ThreadMsg.h"
#include "delegate-mq/port/os/common/ThreadHooks.h"
#include "delegate-mq/extras/util/Fault.h"
#include "delegate-mq/port/os/common/HangGuard.h"
#include <cerrno>
#include <cstdio>
#include <stdexcept>
#include <cstring> // for memset
#include <limits.h> // PTHREAD_STACK_MIN
#include <sched.h>  // sched_getparam()
#include <cstddef>  // std::max_align_t
#include <cstdint>
#include <nuttx/arch.h>  // up_interrupt_context()
#include <new>

namespace dmq::os {

using namespace dmq::util;

// Waits on a semaphore, bounded: faults (what, naming the thread) after
// dmq::HANG_TIMEOUT without the semaphore or, with progress, without the
// thread finishing a message. Resumes after a signal (EINTR); any result but a
// timeout is misuse and faults.
static void WaitBounded(sem_t* sem, const char* name, dmq::HangWait what,
                        const std::atomic<uint32_t>* progress)
{
    auto now = [progress]() { return progress ? progress->load() : 0u; };
    dmq::detail::HangDeadline deadline(now());
    for (;;) {
        const int r = detail::NuttXSemWaitFor(sem, dmq::detail::HangStep());
        if (r == 0)
            return;
        DMQ_ASSERT_TRUE(r == ETIMEDOUT);
        if (deadline.Expired(now()))
            DMQ_HUNG_WAIT(name, what);
    }
}

// The system tick, for the shortest watchdog timeout (CONFIG_USEC_PER_TICK,
// 10 ms by default)
#if defined(CONFIG_USEC_PER_TICK)
static constexpr std::chrono::microseconds NUTTX_TICK{CONFIG_USEC_PER_TICK};
#else
static constexpr std::chrono::microseconds NUTTX_TICK{10000};
#endif

//----------------------------------------------------------------------------
// Thread Constructor
//----------------------------------------------------------------------------
NuttXThread::NuttXThread(const char* threadName, size_t maxQueueSize, FullPolicy fullPolicy, dmq::Duration dispatchTimeout, const char* cpuName)
    : THREAD_NAME(threadName)
    , CPU_NAME(cpuName)
    , m_queueSize((maxQueueSize == 0) ? DEFAULT_QUEUE_SIZE : maxQueueSize)
    , FULL_POLICY(fullPolicy)
    , m_dispatchTimeout(dispatchTimeout)
    , m_exit(false)
{
    m_priority = dmq::NUTTX_THREAD_PRIORITY; // Default SCHED_FIFO priority (typically 1-255), DMQ_NUTTX_THREAD_PRIORITY

    const int errExit = sem_init(&m_exitSem, 0, 0);
    DMQ_ASSERT_TRUE(errExit == 0);
    const int errGo = sem_init(&m_goSem, 0, 0);
    DMQ_ASSERT_TRUE(errGo == 0);
    const int errStart = sem_init(&m_startSem, 0, 0);
    DMQ_ASSERT_TRUE(errStart == 0);
    (void)errExit; (void)errGo; (void)errStart;
#if defined(CONFIG_PRIORITY_INHERITANCE)
    // Signaling semaphores: no priority inheritance (NuttX 12's default
    // already; older releases defaulted to inheritance)
    sem_setprotocol(&m_exitSem, SEM_PRIO_NONE);
    sem_setprotocol(&m_goSem, SEM_PRIO_NONE);
    sem_setprotocol(&m_startSem, SEM_PRIO_NONE);
#endif

#if defined(DMQ_DATABUS_TOOLS)
    const int errStat = pthread_mutex_init(&m_statMutex, nullptr);
    DMQ_ASSERT_TRUE(errStat == 0);
    (void)errStat;
#endif
}

//----------------------------------------------------------------------------
// Thread Destructor
//----------------------------------------------------------------------------
NuttXThread::~NuttXThread()
{
    // First: ThreadMonitor (DMQ_DATABUS_TOOLS) stops polling this thread
    NotifyThreadDestroyed(this);

    // Deleting a NuttXThread from one of its own callbacks is not supported,
    // as on ThreadX and Zephyr: the thread couldn't be joined, so its queue and
    // the messages in it would never be cleaned up. Fault instead. To stop a
    // thread from inside its own callback, call ExitThread() and delete the
    // object from another thread.
    if (m_created.load() && pthread_equal(pthread_self(), m_thread))
        DMQ_ASSERT();

    ExitThread();

    sem_destroy(&m_exitSem);
    sem_destroy(&m_goSem);
    sem_destroy(&m_startSem);

#if defined(DMQ_DATABUS_TOOLS)
    pthread_mutex_destroy(&m_statMutex);
#endif

    const dmq::LockGuard<dmq::RecursiveMutex> lock(GetWatchdogLock());
    NuttXThread** pp = &GetWatchdogHead();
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
bool NuttXThread::CreateThread(std::optional<dmq::Duration> watchdogTimeout)
{
    // A thread that exited itself is still joinable and has its queue: finish
    // that exit first, as ExitThread() from another thread does. Not from the
    // thread itself (it can't join itself).
    if (m_selfExited.load()) {
        DMQ_ASSERT_TRUE(!pthread_equal(pthread_self(), m_thread));
        ExitThread();
    }

    if (!m_created.load())
    {
        // Reset from a previous ExitThread(), so the thread can be created again
        m_exit.store(false);
        // Held from creation, so the watchdog never sees a gated thread as hung
        // before it reaches the gate (e.g. created before the scheduler runs)
        m_startGate.OnCreate();
        // Set before the thread exists: its loop reads the timeout before its
        // first queue wait. Faults on a bad timeout (negative, too long, or under
        // DIVISOR + 2 ticks); watched once its loop starts.
        const uint32_t watchdogMs = detail::WatchdogTimeoutMs(watchdogTimeout, NUTTX_TICK);
        {
            const dmq::LockGuard<dmq::RecursiveMutex> lock(GetWatchdogLock());
            m_watchdog.Arm(watchdogMs);
        }
        m_discard.store(false);
        m_discardedAtExit = 0;

        // 1. Create the message queue
        if (!m_queue.Create(m_queueSize)) {
            DMQ_LOG_ERR("Thread", "\'%s\' failed to create its queue", THREAD_NAME.c_str());
            DisarmWatchdog();
            m_startGate.OnCreateFailed();
            return false;
        }

        // 2. Create the pthread
        pthread_attr_t attr;
        DMQ_ASSERT_TRUE(pthread_attr_init(&attr) == 0);
        if (m_stackMem != nullptr) {
            // SetStackMem(): the application's stack. EINVAL: smaller than
            // PTHREAD_STACK_MIN
            const int err = pthread_attr_setstack(&attr, m_stackMem, m_stackMemSize);
            DMQ_ASSERT_TRUE(err == 0);
            (void)err;
        } else {
            // EINVAL: STACK_SIZE below PTHREAD_STACK_MIN (the thread would get
            // the default stack instead of the one asked for)
            DMQ_ASSERT_TRUE(pthread_attr_setstacksize(&attr, STACK_SIZE) == 0);
        }

        struct sched_param sp;
        sp.sched_priority = m_priority;
        DMQ_ASSERT_TRUE(pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED) == 0);
        DMQ_ASSERT_TRUE(pthread_attr_setschedpolicy(&attr, SCHED_FIFO) == 0);
        // EINVAL: m_priority outside SCHED_FIFO's range
        DMQ_ASSERT_TRUE(pthread_attr_setschedparam(&attr, &sp) == 0);

        // The cores set by SetCoreAffinity()
#if defined(CONFIG_SMP)
        if (m_coreMask != 0) {
            DMQ_ASSERT_TRUE((m_coreMask >> CONFIG_SMP_NCPUS) == 0);
            cpu_set_t cpus = static_cast<cpu_set_t>(m_coreMask);
            DMQ_ASSERT_TRUE(pthread_attr_setaffinity_np(&attr, sizeof(cpus), &cpus) == 0);
        }
#else
        DMQ_ASSERT_TRUE(m_coreMask == 0 || (m_coreMask & 1u) != 0);
#endif

        int rc = pthread_create(&m_thread, &attr, NuttXThread::Process, this);
        pthread_attr_destroy(&attr);
        if (rc != 0) {
            // Undo the above, so the Thread is as before and ExitThread() has
            // nothing to do (the gate is still closed: nothing was posted)
            DMQ_LOG_ERR("Thread", "failed to create thread \'%s\' (error %d)", THREAD_NAME.c_str(), rc);
            DisarmWatchdog();
            m_queue.Destroy();
            m_startGate.OnCreateFailed();
            return false;
        }

#if defined(PTHREAD_NAME_MAX) || defined(CONFIG_TASK_NAME_SIZE)
        // NuttX supports naming a pthread for debugging (non-portable POSIX
        // extension); harmless no-op if unsupported on a given configuration.
        pthread_setname_np(m_thread, THREAD_NAME.c_str());
#endif

        // Created from here on, before the start handler runs: it may exit this
        // thread, post to it or ask IsCurrentThread(), as on the other ports
        m_currentId.store(m_thread);
        m_hasCurrentId.store(true);
        m_created.store(true);
        // Posts are accepted from here on
        m_gate.Open();
        // SetThreadPriority() may change the thread's priority from here on
        m_priorityGate.Open();

        // pthread_create() stores m_thread only after the (SCHED_FIFO, possibly
        // higher priority) thread may already be running: release Run() to the
        // start handler now, then wait for it to complete.
        sem_post(&m_goSem);
        // Returning early would let the start handler run after CreateThread()
        // returned. Bounded: a start handler that never returns faults,
        // naming the thread.
        WaitBounded(&m_startSem, THREAD_NAME.c_str(), dmq::HangWait::START, nullptr);

        if (watchdogMs != 0)
        {

            const dmq::LockGuard<dmq::RecursiveMutex> lock(GetWatchdogLock());

            // Add to watchdog registry if not already present
            bool found = false;
            NuttXThread* p = GetWatchdogHead();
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
    return true;
}

//----------------------------------------------------------------------------
// ExitThread
//----------------------------------------------------------------------------
void NuttXThread::ExitThread(ExitPolicy policy)
{
    // It blocks (the exit message, the join): never from an ISR
    DMQ_ASSERT_TRUE(!up_interrupt_context());

    if (m_created.load())
    {
        // No new posts: DispatchDelegate() reports NOT_RUNNING from here on
        m_gate.Close();

        // No more priority changes, and none in progress once the thread can
        // end (SetThreadPriority() never blocks, so this is short)
        m_priorityGate.Close();
        m_priorityGate.WaitIdle([] { dmq::ThisThread::sleep_for(std::chrono::milliseconds(1)); }, DMQ_HANG_SITE(THREAD_NAME.c_str()));

        // Set before m_exit: Run() reads it for every message ahead of the exit message
        m_discard.store(policy == ExitPolicy::DISCARD);
        m_exit.store(true);

        // A thread held at its start gate isn't waiting on its queue: wake it so it
        // sees the exit flag (set above) and leaves. Never touches the gate itself,
        // which may be destroyed once the thread is released.
        m_startGate.Wake();

        // Check self-exit BEFORE attempting to enqueue the exit message. If
        // this thread is destroying itself from within its own dispatched
        // callback, it is not consuming its own queue right now -- it is
        // blocked here, inside ExitThread(). A blocking mq_send() would
        // deadlock forever if the queue happened to be full. No message
        // needs to be queued in that case: Run()'s dispatch loop already
        // checks m_selfExitPtr immediately after the current callback
        // invoke returns, and unwinds without touching 'this' again.
        //
        // Crucially, a self-exiting thread must NOT destroy m_queue here: it
        // is still physically executing on its own stack (unwinding back
        // through Invoke()/Run()), and it cannot pthread_join() itself. It
        // cancels the queued messages (the queue stays), sets the flag and
        // returns; the actual cleanup (queue
        // drain/destroy, pthread_join) is deferred to a later ExitThread()
        // call made from a different thread context -- typically
        // ~NuttXThread() -- once m_selfExited tells that call it's safe to
        // skip the message/semaphore handshake below (the thread already
        // returned/is returning on its own) and go straight to the join.
        if (pthread_equal(pthread_self(), m_thread)) {
            m_selfExited.store(true);
            if (m_selfExitPtr) { *m_selfExitPtr = true; m_selfExitPtr = nullptr; }
            m_startGate.Leave();     // exited from its start handler: never reaches the gate
            // Self-exit: this thread runs no more messages, and the object may be
            // destroyed once this handler returns. Stop watchdog checks now.
            DisarmWatchdog();
            // The messages already queued will never run: cancel them now, so
            // a sender waiting on one (async-wait) isn't left waiting until the
            // deferred cleanup, which may never come. The queue itself stays.
            ReportDiscarded(m_discardedAtExit + m_gate.DrainIdle(m_queue, [] { dmq::ThisThread::sleep_for(std::chrono::milliseconds(1)); }, DMQ_HANG_SITE(THREAD_NAME.c_str())),
                THREAD_NAME.c_str());
            m_discardedAtExit = 0;
            return;
        }

        if (!m_selfExited.load())
        {
            // Send exit message
            ThreadMsg* msg = new (std::nothrow) ThreadMsg(ThreadMsg::EXIT_THREAD);
            if (!msg)
                BAD_ALLOC();   // never skip the exit message: ExitThread() would wait forever
            if (msg)
            {
                // Wait until the message is sent, so the thread WILL receive it:
                // never dropped. Bounded: a full queue that the thread stops
                // draining (a handler that never returns, or one deadlocked with
                // this caller) faults naming the thread (HangWait::EXIT_SEND),
                // rather than waiting again at the semaphore below. A finished
                // message restarts the limit.
                // One step can run long if the wall clock is set back meanwhile:
                // the queue's finite send is mq_timedsend(), on CLOCK_REALTIME.
                // The limit itself is monotonic, checked between steps.
                const dmq::Duration step = std::chrono::duration_cast<dmq::Duration>(dmq::detail::HangStep());
                dmq::detail::HangDeadline deadline(m_progress.load());
                while (!m_queue.Send(msg, /*highPriority=*/false, step)) {
                    if (deadline.Expired(m_progress.load()))
                        DMQ_HUNG_WAIT(THREAD_NAME.c_str(), dmq::HangWait::EXIT_SEND);
                }
            }

            // Wait for thread to actually finish before joining. Bounded: a
            // handler that never returns faults naming the thread; a finished
            // message (ExitPolicy::DRAIN) restarts the limit.
            WaitBounded(&m_exitSem, THREAD_NAME.c_str(), dmq::HangWait::EXIT_SIGNAL, &m_progress);
        }
        else
        {
            // A self-exit: Run() signals as it returns, after the exit handler,
            // which advanced m_progress as it started (a full limit of its
            // own). Waited for here, bounded, so pthread_join() below (which
            // has no timeout) returns at once.
            WaitBounded(&m_exitSem, THREAD_NAME.c_str(), dmq::HangWait::EXIT_JOIN, &m_progress);
        }

        // pthread_join() waits for the thread to leave Run() -- sem_wait()
        // above only proves Run() is about to return. It is also the right call
        // in the deferred self-exit case: the thread has already returned or
        // is in the process of returning on its own, so this either returns
        // immediately or waits only as long as that natural teardown takes.
        // Fails only on misuse (a bad handle, or a join from the thread
        // itself, which the self-exit path rules out): the queue below must
        // not go while the thread may still use it
        const int joined = pthread_join(m_thread, nullptr);
        DMQ_ASSERT_TRUE(joined == 0);
        (void)joined;
        // At once, so no thread created from here on can reuse the id
        m_hasCurrentId.store(false);

        // NuttX wakes the joiner before the thread has finished exiting:
        // nx_pthread_exit() completes the join, then runs nxtask_exithook()
        // and up_exit() on the thread's own stack. A kernel stack is freed
        // only after that, but SetStackMem()'s may be reused as soon as this
        // returns: wait until the kernel has released the thread (its pid,
        // released in up_exit() just before the last context switch). The
        // thread has already returned and only runs the kernel's exit path,
        // which doesn't block, so the pid always goes (NuttX hands out pids in
        // increasing order: one is reused only after a wrap). Bounded all the
        // same (HangWait::EXIT_REAP), as the other ports' reaps.
        if (m_stackMem != nullptr) {
            dmq::detail::HangDeadline deadline;
            struct sched_param param;
            while (sched_getparam(static_cast<pid_t>(m_thread), &param) == 0) {
                if (deadline.Expired())
                    DMQ_HUNG_WAIT(THREAD_NAME.c_str(), dmq::HangWait::EXIT_REAP);
                dmq::ThisThread::sleep_for(std::chrono::milliseconds(1));
            }
        }

        // The thread has finished (or, on a self-exit, is in its last handler):
        // stop watchdog checks. Not earlier, so a thread that hangs while
        // ExitThread() waits for it is still reported.
        DisarmWatchdog();

        // A post that got in before the gate closed may still be inside its
        // send: drain, wait for it, drain again, so nothing is sent to the queue once it's closed
        // (see DispatchGate::DrainIdle())
        ReportDiscarded(m_discardedAtExit + m_gate.DrainIdle(m_queue, [] { dmq::ThisThread::sleep_for(std::chrono::milliseconds(1)); }, DMQ_HANG_SITE(THREAD_NAME.c_str())),
            THREAD_NAME.c_str());
        m_discardedAtExit = 0;
        m_queue.Destroy();

        // Reset flag to mark as exited. This prevents a double-entry deadlock:
        // ~NuttXThread() calls ExitThread() unconditionally, so if ExitThread()
        // was already called explicitly, the second call must be a no-op.
        m_created.store(false);

        // Allow this object to be reused for a fresh CreateThread()/Run() cycle.
        m_selfExited.store(false);
    }
}

//----------------------------------------------------------------------------
// SetThreadPriority
//----------------------------------------------------------------------------
bool NuttXThread::SetThreadPriority(int priority)
{
    // Checked here, not only by the kernel: before CreateThread() a bad value
    // would be stored and fault there instead
    if (priority < sched_get_priority_min(SCHED_FIFO) || priority > sched_get_priority_max(SCHED_FIFO)) {
        DMQ_LOG_WRN("NuttXThread", "%s: priority %d out of range %d-%d", THREAD_NAME.c_str(),
            priority, sched_get_priority_min(SCHED_FIFO), sched_get_priority_max(SCHED_FIFO));
        return false;
    }
    // The running thread too, inside the priority gate: ExitThread() closes
    // it and waits for this before the thread is joined (its id may be
    // reused after). m_priority changes only once the kernel accepts the
    // value: GetThreadPriority() and a later CreateThread() must not see a
    // rejected one.
    if (m_priorityGate.Enter()) {
        struct sched_param sp;
        sp.sched_priority = priority;
        const int err = pthread_setschedparam(m_thread, SCHED_FIFO, &sp);
        m_priorityGate.Leave();
        if (err != 0) {
            DMQ_LOG_WRN("NuttXThread", "%s: priority %d rejected (error %d)",
                THREAD_NAME.c_str(), priority, err);
            return false;
        }
    }
    m_priority = priority;
    return true;
}

//----------------------------------------------------------------------------
// SetPriority
//----------------------------------------------------------------------------
bool NuttXThread::SetPriority(ThreadPriority band, int step)
{
    // SCHED_FIFO, higher is more urgent: NORMAL at NuttX's default priority
    const int least = sched_get_priority_min(SCHED_FIFO);
    const int most = sched_get_priority_max(SCHED_FIFO);
#ifdef SCHED_PRIORITY_DEFAULT
    const int normal = SCHED_PRIORITY_DEFAULT;
#else
    const int normal = (least + most) / 2;
#endif
    return SetThreadPriority(detail::PriorityToNative(detail::SpreadPriorityBands(least, normal, most), band, step));
}

//----------------------------------------------------------------------------
// GetThreadId
//----------------------------------------------------------------------------
pthread_t NuttXThread::GetThreadId()
{
    return m_thread;
}

//----------------------------------------------------------------------------
// GetCurrentThreadId
//----------------------------------------------------------------------------
pthread_t NuttXThread::GetCurrentThreadId()
{
    return pthread_self();
}

//----------------------------------------------------------------------------
// IsCurrentThread
//----------------------------------------------------------------------------
bool NuttXThread::IsCurrentThread()
{
    // Never from an interrupt: pthread_self() there is the task it
    // interrupted. The atomic copy, not m_thread: the next CreateThread()
    // writes m_thread while another thread may be asking (#61).
    if (up_interrupt_context() || !m_hasCurrentId.load())
        return false;
    return pthread_equal(m_currentId.load(), GetCurrentThreadId()) != 0;
}

//----------------------------------------------------------------------------
// GetQueueSize
//----------------------------------------------------------------------------
size_t NuttXThread::GetQueueSize()
{
    // Inside the gate, so ExitThread() can't delete the queue meanwhile (a
    // monitor may ask at any time). 0 while the thread isn't running.
    if (!m_gate.Enter())
        return 0;
    const size_t depth = m_queue.Size();
    m_gate.Leave();
    return depth;
}

//----------------------------------------------------------------------------
// SetStackMem
//----------------------------------------------------------------------------
void NuttXThread::SetStackMem(void* stack, size_t stackSizeBytes)
{
    // A thread that exited itself still runs on the current stack until a
    // later ExitThread() joins it: finish that first, so the application can
    // reuse the old stack once this returns. Not from the thread itself.
    if (m_selfExited.load()) {
        DMQ_ASSERT_TRUE(!pthread_equal(pthread_self(), m_thread));
        ExitThread();
    }
    // Not created, nor exited itself since the check above
    DMQ_ASSERT_TRUE(!m_created.load());
    DMQ_ASSERT_TRUE(stack == nullptr || stackSizeBytes >= static_cast<size_t>(PTHREAD_STACK_MIN));
    // up_use_stack() would otherwise trim the misaligned ends off silently
    DMQ_ASSERT_TRUE(reinterpret_cast<uintptr_t>(stack) % alignof(std::max_align_t) == 0);
    m_stackMem = stack;
    m_stackMemSize = (stack != nullptr) ? stackSizeBytes : 0;
    m_stackBytes.store(static_cast<uint32_t>((stack != nullptr) ? stackSizeBytes : STACK_SIZE));
}

//----------------------------------------------------------------------------
// Sleep
//----------------------------------------------------------------------------
void NuttXThread::Sleep(dmq::Duration timeout) {
    dmq::ThisThread::sleep_for(timeout);
}

//----------------------------------------------------------------------------
// DispatchDelegate
//----------------------------------------------------------------------------
bool NuttXThread::DispatchDelegate(std::shared_ptr<dmq::DelegateMsg> msg)
{
    // Not running: refuse before allocating (checked again, under the gate's
    // lock, once the message exists)
    if (!m_gate.IsOpen()) {
        ReportNotRunning(THREAD_NAME.c_str());
        return false;
    }

    // 1. Allocate message container
    ThreadMsg* threadMsg = new (std::nothrow) ThreadMsg(ThreadMsg::DISPATCH_DELEGATE, msg);
    if (!threadMsg)
        BAD_ALLOC();
#if defined(DMQ_DATABUS_TOOLS)
    threadMsg->SetEnqueueTime(dmq::HighResClock::now());
#endif

    // Not created yet, exiting or exited (a self-exit too): the queue may be
    // gone, or never read again. Reported, not logged.
    if (!m_gate.Enter()) {
        delete threadMsg;
        ReportNotRunning(THREAD_NAME.c_str());
        return false;
    }

    // 2. Send pointer to queue
    dmq::Duration timeout;
    if (FULL_POLICY == FullPolicy::TIMEOUT)
        timeout = m_dispatchTimeout;
    else
        timeout = dmq::Duration::zero();  // DROP and FAULT: non-blocking

    // URGENT routes through mq_send()'s native msg_prio argument.
    const bool sent = m_queue.Send(threadMsg, msg->GetPriority() == dmq::Priority::URGENT, timeout);
    // Read while the queue surely exists (inside the gate)
    const size_t depth = m_queue.Size();
    m_gate.Leave();

    if (!sent)
    {
        if (FULL_POLICY == FullPolicy::FAULT) {
            printf("[Thread] CRITICAL: Queue full on thread '%s'! TRIGGERING FAULT.\n", THREAD_NAME.c_str());
            DMQ_ASSERT_TRUE(sent);
        } else if (FULL_POLICY == FullPolicy::TIMEOUT) {
            DMQ_LOG_WRN("Thread", "queue post timed out on \'%s\' (possible deadlock): message dropped", THREAD_NAME.c_str());
            dmq::ReportError(dmq::ErrorSource::THREAD, static_cast<int>(dmq::ThreadError::QUEUE_TIMEOUT), static_cast<int>(depth), 0, 0, THREAD_NAME.c_str());
            if (m_droppedHandler)
                m_droppedHandler(depth);
        } else { // DROP
            dmq::ReportError(dmq::ErrorSource::THREAD, static_cast<int>(dmq::ThreadError::QUEUE_DROPPED), static_cast<int>(depth), 0, 0, THREAD_NAME.c_str());
            if (m_droppedHandler)
                m_droppedHandler(depth);
        }
        // Failed to enqueue (queue full or timed out)
        delete threadMsg;
        return false;
    }

#if defined(DMQ_DATABUS_TOOLS)
    // Update monitoring stats
    {
        { const int st = pthread_mutex_lock(&m_statMutex); DMQ_ASSERT_TRUE(st == 0); (void)st; }  // Fails only on misuse
        if (depth > m_queueDepthMaxWindow) m_queueDepthMaxWindow = depth;
        if (depth > m_queueDepthMaxAll) m_queueDepthMaxAll = depth;
        pthread_mutex_unlock(&m_statMutex);
    }
#endif

    return true;
}

//----------------------------------------------------------------------------
// Process (Static Entry Point)
//----------------------------------------------------------------------------
void* NuttXThread::Process(void* arg)
{
    NuttXThread* thread = static_cast<NuttXThread*>(arg);
    if (thread)
    {
        thread->Run();
    }
    return nullptr;
}

//----------------------------------------------------------------------------
// DisarmWatchdog
//----------------------------------------------------------------------------
void NuttXThread::DisarmWatchdog()
{
    // Under the lock, so a WatchdogCheckAll() in progress never pairs the old
    // heartbeat with a new timeout (a thread created again)
    const dmq::LockGuard<dmq::RecursiveMutex> lock(GetWatchdogLock());
    m_watchdog.Disarm();
}

//----------------------------------------------------------------------------
// WatchdogCheckAll
//----------------------------------------------------------------------------
void NuttXThread::WatchdogCheckAll()
{
    // Report every expired thread to the watchdog hook under the lock, then
    // fault once after releasing it (WatchdogHandler() logs)
    dmq::os::detail::WatchdogReport report;
    {
        const dmq::LockGuard<dmq::RecursiveMutex> lock(GetWatchdogLock());
        NuttXThread* p = GetWatchdogHead();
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
// GetWatchdogHead
//----------------------------------------------------------------------------
NuttXThread*& NuttXThread::GetWatchdogHead()
{
    static NuttXThread* head = nullptr;
    return head;
}

//----------------------------------------------------------------------------
// GetWatchdogLock
//----------------------------------------------------------------------------
dmq::RecursiveMutex& NuttXThread::GetWatchdogLock()
{
    static dmq::detail::Immortal<dmq::RecursiveMutex> s_lock;
    return s_lock.Get();
}

//----------------------------------------------------------------------------
// Run (Member Function Loop)
//----------------------------------------------------------------------------
void NuttXThread::Run()
{
    bool selfExit = false;
    m_selfExitPtr = &selfExit;

    // Signals ExitThread() as Run() returns, on every path (a self-exit
    // included), after the exit handler: declared before exitGuard, so it runs
    // after it. 'this' is still alive on a self-exit (deleting the Thread from
    // its own callback faults on this port), and ExitThread() waits for it
    // before pthread_join(), bounded.
    struct ExitSignal
    {
        sem_t* sem;
        ~ExitSignal() { sem_post(sem); }
    } exitSignal{ &m_exitSem };

    // Exit and idle handlers are copied onto this stack frame so they work on
    // every return path, including a self-exit where 'this' may already be freed.
    // The exit handler gets a full hang limit of its own. Always: deleting
    // the Thread from its own callback faults on this port, so it is alive.
    ThreadExitGuard exitGuard(m_exitHandler, &m_progress);
    ThreadIdleTimer idle(m_idleHandler, m_idleInterval);

    // Wait for CreateThread() to store m_thread (see CreateThread()). Bounded
    // (HangWait::START_HANDSHAKE): it posts right after storing it.
    WaitBounded(&m_goSem, THREAD_NAME.c_str(), dmq::HangWait::START_HANDSHAKE, nullptr);

    // dmq::ThisThread::GetCurrent() returns this thread from here on. Reset
    // before the exit handler runs (and destroyed before exitGuard on a
    // self-exit), so the exit handler sees nullptr.
    std::optional<dmq::CurrentThreadScope> currentScope;
    currentScope.emplace(this);

    if (m_startHandler)
        m_startHandler();

    // A start handler that exited this thread (ExitThread() on itself) leaves
    // right after the signal below. Only exitGuard (m_progress) and exitSignal
    // (m_exitSem) touch 'this' after it: safe, as the Thread can only go away
    // through ExitThread(), which waits for exitSignal first (m_selfExited).
    const bool exitedInStart = selfExit;

    sem_post(&m_startSem);
    if (exitedInStart)
        return;

    // Optional start gate: wait here, ready but processing nothing, until it opens
    if (m_startGate.Enabled())
    {
        const bool opened = m_startGate.Wait(m_exit);
        m_startGate.Passed();
        // ExitThread() while held: run nothing. Cancel each queued message
        // (DISCARD) until the exit message. Consuming them also keeps
        // ExitThread()'s blocking send of the exit message from waiting on a
        // full queue.
        if (!opened)
            m_discard.store(true);
    }

    // The idle countdown and the watchdog start now: the start handler and the
    // gate weren't quiet time, and aren't watched
    idle.Reset();
    m_watchdog.LoopStarted();

    ThreadMsg* msg = nullptr;
    while (!selfExit)
    {
        m_watchdog.Beat();

        // With a watchdog, wait at most timeout / divisor so an idle thread
        // stamps its heartbeat; with an idle handler, no later than it is due.
        // Otherwise block forever to save power. dmq::Duration is nanoseconds
        // here, so the microsecond wait converts exactly.
        const auto wait = idle.WaitTimeUs(m_watchdog.HeartbeatWait());
        const dmq::Duration waitOption = (wait < std::chrono::microseconds::zero())
            ? NuttXDelegateQueue::WAIT_FOREVER : std::chrono::duration_cast<dmq::Duration>(wait);

        // Block for a message or timeout
        msg = m_queue.Receive(waitOption);
        // Whatever runs next (a message, the idle handler) gets the full timeout
        m_watchdog.Beat();
        if (msg == nullptr)
        {
            // Exit requested but no exit message arrived (e.g. it could not be allocated)
            if (m_exit.load())
                break;

            // Timed out with the queue empty: run the idle handler if it is due
            if (idle.IsDue())
            {
                idle.Run();
                // The idle handler exited this thread (and may have deleted it): leave
                // without touching 'this', as the message path does
                if (selfExit)
                    return;
            }
        }
        else
        {
            int msgId = msg->GetId();
            if (msgId == ThreadMsg::DISPATCH_DELEGATE && m_discard.load())
            {
                // ExitPolicy::DISCARD: skip messages queued ahead of the exit message
                CancelThreadMsg(*msg);
                m_discardedAtExit = m_discardedAtExit + 1;
            }
            else if (msgId == ThreadMsg::DISPATCH_DELEGATE)
            {
#if defined(DMQ_DATABUS_TOOLS)
                // Update latency stats before invoking
                const dmq::HighResClock::duration latency = dmq::HighResClock::now() - msg->GetEnqueueTime();
                {
                    { const int st = pthread_mutex_lock(&m_statMutex); DMQ_ASSERT_TRUE(st == 0); (void)st; }  // Fails only on misuse
                    m_latencyTotalWindow += latency;
                    m_latencyCountWindow++;
                    if (latency > m_latencyMaxWindow) m_latencyMaxWindow = latency;
                    if (latency > m_latencyMaxAll) m_latencyMaxAll = latency;
                    m_dispatchCountAll++;
                    pthread_mutex_unlock(&m_statMutex);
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
                bool success = false;
                try {
                    success = invoker->Invoke(delegateMsg);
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
                    printf("[Thread:%s] Unhandled exception in delegate callback: %s\n", THREAD_NAME.c_str(), e.what());
                    DMQ_ASSERT();
                }
                catch (...) {
                    printf("[Thread:%s] Unhandled unknown exception in delegate callback.\n", THREAD_NAME.c_str());
                    DMQ_ASSERT();
                }
#else
                bool success = invoker->Invoke(delegateMsg);
                if (!selfExit) DMQ_ASSERT_TRUE(success);
#endif
                if (selfExit) {
                    delete msg;
                    return;
                }
                // Progress for ExitThread()'s bounded waits (single writer)
                m_progress.store(m_progress.load() + 1u);

#if defined(DMQ_DATABUS_TOOLS)
                const dmq::HighResClock::duration invokeTime = dmq::HighResClock::now() - start;
                {
                    { const int st = pthread_mutex_lock(&m_statMutex); DMQ_ASSERT_TRUE(st == 0); (void)st; }  // Fails only on misuse
                    m_invokeTotalWindow += invokeTime;
                    m_invokeCountWindow++;
                    if (invokeTime > m_invokeMaxWindow) m_invokeMaxWindow = invokeTime;
                    if (invokeTime > m_invokeMaxAll) m_invokeMaxAll = invokeTime;
                    pthread_mutex_unlock(&m_statMutex);
                }
#endif
            }

            delete msg;

            if (msgId == ThreadMsg::EXIT_THREAD) {
                break;
            }

            // Any message restarts the idle countdown
            idle.Restart();
            // The idle handler, if starved, gets the full timeout too. Without one
            // the loop's top stamps next, before the wait: don't read the clock twice
            if (idle.Enabled())
                m_watchdog.Beat();
            // A queue that never empties mustn't starve the idle handler. It may
            // exit this thread: leave without touching 'this', as after Run()
            if (!m_exit.load() && idle.RunIfStarved() && selfExit)
                return;
        }
    }

    // Run the exit handler before signalling ExitThread(), so it returns only after it
    currentScope.reset();
    m_watchdog.Beat();   // the exit handler gets the full timeout
    exitGuard.Fire();

    // Clear before signalling: once ExitThread() returns, 'this' may be destroyed.
    // exitSignal signals ExitThread() as this returns.
    m_selfExitPtr = nullptr;
}

#if defined(DMQ_DATABUS_TOOLS)
//----------------------------------------------------------------------------
// SnapshotStats
//----------------------------------------------------------------------------
NuttXThread::ThreadStats NuttXThread::SnapshotStats()
{
    { const int st = pthread_mutex_lock(&m_statMutex); DMQ_ASSERT_TRUE(st == 0); (void)st; }  // Fails only on misuse
    ThreadStats stats;
    stats.cpu_name = CPU_NAME;
    stats.thread_name = THREAD_NAME;
    stats.queue_depth = GetQueueSize();
    stats.queue_depth_max_window = m_queueDepthMaxWindow;
    stats.queue_depth_max_all = m_queueDepthMaxAll;
    stats.queue_size_limit = m_queueSize;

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

    pthread_mutex_unlock(&m_statMutex);
    return stats;
}
#endif

} // namespace dmq::os

#endif // DMQ_THREAD_NUTTX
