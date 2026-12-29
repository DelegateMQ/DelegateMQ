// Compiles to nothing unless DMQ_THREAD_ZEPHYR is selected, so every DelegateMQ source
// file can be added to a build (see src/DelegateMQ.cpp).
#include "delegate-mq/delegate/DelegateSelect.h"
#if defined(DMQ_THREAD_ZEPHYR)

#include "delegate-mq/DelegateMQ.h"
#include "ZephyrThread.h"
#include "ZephyrTicks.h"
#include "delegate-mq/port/os/common/ThreadMsg.h"
#include "delegate-mq/port/os/common/ThreadHooks.h"
#include "delegate-mq/extras/util/Fault.h"
#include "delegate-mq/port/os/common/HangGuard.h"
#include <cerrno>
#include <cstdio>
#include <stdexcept>
#include <new>
#include <cstring> // for memset

namespace dmq::os {

using namespace dmq::util;

// Runs f under the watchdog list lock, or without it before the kernel runs
// (a thread created from a SYS_INIT hook): nothing else runs then, and a
// k_mutex must not be waited on there
template <class F>
static void WithWatchdogLock(dmq::RecursiveMutex& lock, F&& f)
{
    if (k_is_pre_kernel()) {
        f();
    } else {
        const dmq::LockGuard<dmq::RecursiveMutex> guard(lock);
        f();
    }
}

// One step of a bounded wait (HangGuard.h): at most HANG_WAIT_STEP
static k_timeout_t HangStepTimeout()
{
    return ZephyrToTimeout(dmq::detail::HangStep());
}

// Takes a semaphore, bounded: faults (what, naming the thread) after
// dmq::HANG_TIMEOUT without the semaphore or, with progress, without the
// thread finishing a message. Any result but a timeout is misuse (an ISR).
static void TakeBounded(struct k_sem* sem, const char* name, dmq::HangWait what,
                        const std::atomic<uint32_t>* progress)
{
    auto now = [progress]() { return progress ? progress->load() : 0u; };
    dmq::detail::HangDeadline deadline(now());
    for (;;) {
        const int st = k_sem_take(sem, HangStepTimeout());
        if (st == 0)
            return;
        DMQ_ASSERT_TRUE(st == -EAGAIN);   // a timeout
        if (deadline.Expired(now()))
            DMQ_HUNG_WAIT(name, what);
    }
}

//----------------------------------------------------------------------------
// Thread Constructor
//----------------------------------------------------------------------------
ZephyrThread::ZephyrThread(const char* threadName, size_t maxQueueSize, FullPolicy fullPolicy, dmq::Duration dispatchTimeout, const char* cpuName)
    : THREAD_NAME(threadName)
    , CPU_NAME(cpuName)
    , m_queueSize((maxQueueSize == 0) ? DEFAULT_QUEUE_SIZE : maxQueueSize)
    , FULL_POLICY(fullPolicy)
    , m_dispatchTimeout(dispatchTimeout)
    , m_exit(false)
{
    m_priority = K_PRIO_PREEMPT(dmq::ZEPHYR_THREAD_PRIORITY); // Default priority, DMQ_ZEPHYR_THREAD_PRIORITY

    // Initialize objects to zero (m_queue zeroes its own control blocks in
    // ZephyrDelegateQueue's constructor)
    memset(&m_thread, 0, sizeof(m_thread));

    // Initialize exit semaphore (Initial count 0, Limit 1)
    const int errExit = k_sem_init(&m_exitSem, 0, 1);
    DMQ_ASSERT_TRUE(errExit == 0);
    const int errStart = k_sem_init(&m_startSem, 0, 1);
    DMQ_ASSERT_TRUE(errStart == 0);
    (void)errExit; (void)errStart;

#if defined(DMQ_DATABUS_TOOLS)
    const int errStat = k_mutex_init(&m_statMutex);
    DMQ_ASSERT_TRUE(errStat == 0);
    (void)errStat;
#endif
}

//----------------------------------------------------------------------------
// Thread Destructor
//----------------------------------------------------------------------------
ZephyrThread::~ZephyrThread()
{
    // First: ThreadMonitor (DMQ_DATABUS_TOOLS) stops polling this thread
    NotifyThreadDestroyed(this);

    // Deleting a ZephyrThread from one of its own callbacks is not supported: the
    // destructor would free the stack and control block the thread is still
    // running on, and ThreadX/Zephyr (unlike FreeRTOS, whose idle task frees a
    // self-deleted task's stack) have no way to free them afterwards. Fault
    // immediately instead of corrupting memory. To stop a thread from inside
    // its own callback, call ExitThread() and delete the object from another
    // thread.
    if (m_stackBase != nullptr && k_current_get() == &m_thread)
        DMQ_ASSERT();

    ExitThread();

    WithWatchdogLock(GetWatchdogLock(), [this] {
        ZephyrThread** pp = &GetWatchdogHead();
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
    });
}

//----------------------------------------------------------------------------
// CreateThread
//----------------------------------------------------------------------------
bool ZephyrThread::CreateThread(std::optional<dmq::Duration> watchdogTimeout)
{
    // A thread that exited itself still has its stack and queue (it couldn't
    // free what it was running on): finish that exit first, as ExitThread()
    // from another thread does. Not from the thread itself.
    if (m_selfExited.load()) {
        DMQ_ASSERT_TRUE(k_current_get() != &m_thread);
        ExitThread();
    }

    // Check if thread is already created
    if (m_stackBase == nullptr)
    {
        // SetStackMem(): the application's stack, nothing allocated. Otherwise:
        // CRITICAL: Stacks must be aligned to Z_KERNEL_STACK_OBJ_ALIGN for MPU/Arch reasons.
        // We use k_aligned_alloc instead of new char[].
        // K_THREAD_STACK_LEN calculates the correct size including guard pages/metadata.
        // Allocated first, so a failure (BAD_ALLOC() may throw) leaves nothing
        // half set up.
        char* stackBuf = nullptr;
        size_t stackSize = m_stackMemSize;
        if (m_stackMem == nullptr) {
            const size_t stackBytes = K_THREAD_STACK_LEN(STACK_SIZE);
            stackBuf = static_cast<char*>(k_aligned_alloc(Z_KERNEL_STACK_OBJ_ALIGN, stackBytes));
            if (!stackBuf)
                BAD_ALLOC();
            stackSize = STACK_SIZE;
        }

        // Reset from a previous ExitThread(), so the thread can be created again
        m_exit.store(false);
        // Held from creation, so the watchdog never sees a gated thread as hung
        // before it reaches the gate (e.g. created before the scheduler runs)
        m_startGate.OnCreate();
        // Set before the thread exists: its loop reads the timeout before its
        // first queue wait. Faults on a bad timeout (negative, too long, or under
        // DIVISOR + 2 ticks); watched once its loop starts.
        const uint32_t watchdogMs = detail::WatchdogTimeoutMs(watchdogTimeout,
            std::chrono::microseconds((1000000u + CONFIG_SYS_CLOCK_TICKS_PER_SEC - 1u) / CONFIG_SYS_CLOCK_TICKS_PER_SEC));
        WithWatchdogLock(GetWatchdogLock(), [this, watchdogMs] { m_watchdog.Arm(watchdogMs); });
        m_discard.store(false);
        m_discardedAtExit = 0;

        // 1. Create Message Queues
        if (!m_queue.Create(m_queueSize)) {
            DMQ_LOG_ERR("Thread", "\'%s\' failed to create its queue", THREAD_NAME.c_str());
            k_free(stackBuf);   // null with SetStackMem(): nothing
            DisarmWatchdog();
            m_startGate.OnCreateFailed();
            return false;
        }

        // 2. Create Thread
        m_stackMemory.reset(stackBuf); // Ownership passed to unique_ptr (null with SetStackMem())
        k_thread_stack_t* const stackBase = (stackBuf != nullptr) ? reinterpret_cast<k_thread_stack_t*>(stackBuf) : m_stackMem;
        m_stackBytes.store(static_cast<uint32_t>(stackSize));

        // Called from a thread, CreateThread() waits for the start handler.
        // Pre-kernel or from an ISR it cannot block; the start handler then runs
        // when the thread is first scheduled, still before any message.
        m_startSync = !k_is_pre_kernel() && !k_is_in_isr();

        // The CPUs set by SetCoreAffinity(): with CONFIG_SCHED_CPU_MASK the thread
        // is given its mask below, before it starts
#if defined(CONFIG_SCHED_CPU_MASK)
        const bool pinned = (m_coreMask != 0);
#else
        DMQ_ASSERT_TRUE(m_coreMask == 0 || (m_coreMask & 1u) != 0);
#endif

        // Created unstarted (K_FOREVER), as ThreadX's TX_DONT_START: the stack
        // watermark, name and CPU mask are set before the thread can run, so
        // its start handler (which may exit it, or query GetStackFreeMin()) sees
        // them, and nothing here touches a thread that already ended
        k_tid_t tid = k_thread_create(&m_thread,
                                      stackBase,
                                      stackSize,
                                      &ZephyrThread::Process,
                                      this, NULL, NULL,
                                      m_priority,
                                      0,
                                      K_FOREVER);

        DMQ_ASSERT_TRUE(tid != nullptr);
        // Created (not started): the "created" sentinel, set only now so a
        // fault above (thrown without DMQ_ASSERTS) doesn't leave a thread that
        // looks created (ExitThread() would wait on it forever)
        m_stackBase = stackBase;
        m_stackWatermark.Start();   // GetStackFreeMin() may query the thread now

        // Optional: Set thread name for debug
        k_thread_name_set(tid, THREAD_NAME.c_str());

#if defined(CONFIG_SCHED_CPU_MASK)
        if (pinned) {
            DMQ_ASSERT_TRUE((m_coreMask >> CONFIG_MP_MAX_NUM_CPUS) == 0);
            DMQ_ASSERT_TRUE(k_thread_cpu_mask_clear(tid) == 0);
            for (unsigned cpu = 0; cpu < CONFIG_MP_MAX_NUM_CPUS; cpu++) {
                if (m_coreMask & (1u << cpu))
                    DMQ_ASSERT_TRUE(k_thread_cpu_mask_enable(tid, static_cast<int>(cpu)) == 0);
            }
        }
#endif

        // Posts are accepted from here on: before the start handler, which may
        // post to this thread
        m_gate.Open();
        // SetThreadPriority() may change the thread's priority from here on
        m_priorityGate.Open();

        k_thread_start(tid);

        // Wait for the start handler to complete
        if (m_startSync) {
            // Returning early would let the start handler run after
            // CreateThread() returned. Bounded: a start handler that never
            // returns faults, naming the thread.
            TakeBounded(&m_startSem, THREAD_NAME.c_str(), dmq::HangWait::START, nullptr);
        }

        if (watchdogMs != 0)
        {
            WithWatchdogLock(GetWatchdogLock(), [this] {
                // Add to watchdog registry if not already present
                bool found = false;
                ZephyrThread* p = GetWatchdogHead();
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
            });
        }
    }
    return true;
}

//----------------------------------------------------------------------------
// ExitThread
//----------------------------------------------------------------------------
void ZephyrThread::ExitThread(ExitPolicy policy)
{
    // It blocks (the exit message, the join) and frees the stack: never from an ISR
    DMQ_ASSERT_TRUE(!k_is_in_isr());

    if (m_stackBase != nullptr)
    {
        // No new posts: DispatchDelegate() reports NOT_RUNNING from here on
        m_gate.Close();

        // No more priority changes, and none in progress once the thread can
        // end (SetThreadPriority() never blocks, so this is short)
        m_priorityGate.Close();
        m_priorityGate.WaitIdle([] { k_sleep(K_MSEC(1)); }, DMQ_HANG_SITE(THREAD_NAME.c_str()));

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
        // blocked here, inside ExitThread(). A blocking k_msgq_put() would
        // deadlock forever if the queue happened to be full. No message needs
        // to be queued in that case: Run()'s dispatch loop already checks
        // m_selfExitPtr immediately after the current callback invoke
        // returns, and unwinds without touching 'this' again.
        //
        // Crucially, a self-exiting thread must NOT destroy m_queue or free
        // m_stackMemory here: it is still physically executing on
        // m_stackMemory (unwinding back through Invoke()/Run()), and it
        // cannot k_thread_join() itself. It cancels the queued messages (the
        // queue stays), sets the flag and returns;
        // the actual cleanup (queue drain/destroy, k_thread_join, stack free)
        // is deferred to a later ExitThread() call made from a different
        // thread context -- typically ~ZephyrThread(), which must itself run on
        // another thread (it faults if run on this one) -- once m_selfExited
        // tells that call it's safe to skip the message/semaphore handshake
        // below (the thread already returned/is returning on its own) and go
        // straight to the join+free.
        if (k_current_get() == &m_thread) {
            m_selfExited.store(true);
            if (m_selfExitPtr) { *m_selfExitPtr = true; m_selfExitPtr = nullptr; }
            m_startGate.Leave();     // exited from its start handler: never reaches the gate
            // Self-exit: this thread runs no more messages, and the object may be
            // destroyed once this handler returns. Stop watchdog checks now.
            DisarmWatchdog();
            // The messages already queued will never run: cancel them now, so
            // a sender waiting on one (async-wait) isn't left waiting until the
            // deferred cleanup, which may never come. The queue itself stays.
            ReportDiscarded(m_discardedAtExit + m_gate.DrainIdle(m_queue, [] { k_sleep(K_MSEC(1)); }, DMQ_HANG_SITE(THREAD_NAME.c_str())),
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
                dmq::detail::HangDeadline deadline(m_progress.load());
                while (!m_queue.Send(msg, /*highPriority=*/false, HangStepTimeout())) {
                    if (deadline.Expired(m_progress.load()))
                        DMQ_HUNG_WAIT(THREAD_NAME.c_str(), dmq::HangWait::EXIT_SEND);
                }
            }

            // Wait for thread to actually finish to avoid use-after-free of the stack:
            // returning early would free the stack of a thread still running.
            // Bounded: a handler that never returns faults naming the thread;
            // a finished message (ExitPolicy::DRAIN) restarts the limit.
            TakeBounded(&m_exitSem, THREAD_NAME.c_str(), dmq::HangWait::EXIT_SIGNAL, &m_progress);
        }

        // k_sem_give() in Run() fires just before it returns -- taking the
        // semaphore only proves Run() is about to return, not that the
        // kernel has finished tearing the thread down (unlinking it from
        // scheduler structures) after the entry function exits. Freeing
        // m_thread's memory (this object may be stack-allocated) or
        // m_stackMemory below before that teardown completes leaves the
        // kernel with a dangling reference into memory about to be reused
        // -- observed as a newly created thread at the same address never
        // getting scheduled. k_thread_join() blocks until the kernel
        // itself has marked the thread fully dead, which is the
        // documented, race-free way to wait for this. It is also the right
        // call in the deferred self-exit case: the thread has already
        // returned or is in the process of returning on its own, so this
        // either returns immediately or waits only as long as that natural
        // teardown takes -- there is no risk of deadlock.
        {
            // Fails only on misuse (a join from the thread itself, ruled out
            // above): the stack is freed below. Bounded (HangWait::EXIT_JOIN):
            // the thread has signaled its exit, or self-exited and may still be
            // in its exit handler, which advanced m_progress as it started (a
            // full limit of its own); its teardown after that is short.
            dmq::detail::HangDeadline deadline(m_progress.load());
            for (;;) {
                const int joined = k_thread_join(&m_thread, HangStepTimeout());
                if (joined == 0)
                    break;
                DMQ_ASSERT_TRUE(joined == -EAGAIN || joined == -EBUSY);   // a timeout
                if (deadline.Expired(m_progress.load()))
                    DMQ_HUNG_WAIT(THREAD_NAME.c_str(), dmq::HangWait::EXIT_JOIN);
            }
        }

        // The thread is done: its last stack reading, before the stack is freed below
        m_stackWatermark.Finish(MeasureStackFree(), [] { k_sleep(K_MSEC(1)); }, DMQ_HANG_SITE(THREAD_NAME.c_str()));

        // The thread has finished (or, on a self-exit, is in its last handler):
        // stop watchdog checks. Not earlier, so a thread that hangs while
        // ExitThread() waits for it is still reported.
        DisarmWatchdog();

        // A post that got in before the gate closed may still be inside its
        // send: drain, wait for it, drain again, so nothing is written to the queue's buffers once freed
        // (see DispatchGate::DrainIdle())
        ReportDiscarded(m_discardedAtExit + m_gate.DrainIdle(m_queue, [] { k_sleep(K_MSEC(1)); }, DMQ_HANG_SITE(THREAD_NAME.c_str())),
            THREAD_NAME.c_str());
        m_discardedAtExit = 0;
        m_queue.Destroy();

        // Reset buffer to mark as exited. This prevents a double-entry deadlock:
        // ~Thread() calls ExitThread() unconditionally, so if ExitThread() was already
        // called explicitly, the second call must be a no-op (m_stackBase is null).
        m_stackMemory.reset();
        m_stackBase = nullptr;

        // Allow this object to be reused for a fresh CreateThread()/Run() cycle.
        m_selfExited.store(false);

        // Note: k_thread_abort is not needed because the thread will
        // return from Run() and terminate naturally.
    }
}

//----------------------------------------------------------------------------
// SetThreadPriority
//----------------------------------------------------------------------------
bool ZephyrThread::SetThreadPriority(int priority)
{
    // k_thread_priority_set() returns nothing and only __ASSERTs (often compiled
    // out) on a bad value, so the range is checked here, as on FreeRTOS
    if (priority < K_HIGHEST_APPLICATION_THREAD_PRIO || priority > K_LOWEST_APPLICATION_THREAD_PRIO) {
        DMQ_LOG_WRN("ZephyrThread", "%s: priority %d out of range %d-%d",
            THREAD_NAME.c_str(), priority, static_cast<int>(K_HIGHEST_APPLICATION_THREAD_PRIO),
            static_cast<int>(K_LOWEST_APPLICATION_THREAD_PRIO));
        return false;
    }
    // The running thread too, inside the priority gate: ExitThread() closes it
    // and waits for this before the thread can end
    if (m_priorityGate.Enter()) {
        k_thread_priority_set(&m_thread, priority);
        m_priorityGate.Leave();
    }
    m_priority = priority;
    return true;
}

//----------------------------------------------------------------------------
// SetPriority
//----------------------------------------------------------------------------
bool ZephyrThread::SetPriority(ThreadPriority band, int step)
{
    // Lower is more urgent: the bands span the preemptible priorities, IDLE at
    // the lowest application priority, TIME_CRITICAL at K_PRIO_PREEMPT(0). A
    // step above TIME_CRITICAL, or the config, may reach the cooperative ones.
    // With no preemptible priorities (CONFIG_NUM_PREEMPT_PRIORITIES 0), the
    // bands span the cooperative ones instead.
    const int least = K_LOWEST_APPLICATION_THREAD_PRIO;
    const int top = least >= 0 ? K_PRIO_PREEMPT(0) : K_HIGHEST_APPLICATION_THREAD_PRIO;
    auto bands = detail::SpreadPriorityBands(least, (least + top) / 2, top);
    bands.most = K_HIGHEST_APPLICATION_THREAD_PRIO;
    return SetThreadPriority(detail::PriorityToNative(bands, band, step));
}

//----------------------------------------------------------------------------
// GetThreadId
//----------------------------------------------------------------------------
k_tid_t ZephyrThread::GetThreadId()
{
    return &m_thread;
}

//----------------------------------------------------------------------------
// GetCurrentThreadId
//----------------------------------------------------------------------------
k_tid_t ZephyrThread::GetCurrentThreadId()
{
    return k_current_get();
}

//----------------------------------------------------------------------------
// IsCurrentThread
//----------------------------------------------------------------------------
bool ZephyrThread::IsCurrentThread()
{
    // Never from an interrupt: k_current_get() returns the thread it
    // interrupted there. Only the address of m_thread, not m_stackBase: a
    // thread that isn't created is never the current one, and another
    // thread's ExitThread() clears m_stackBase while this runs (#61).
    if (k_is_in_isr())
        return false;
    return GetCurrentThreadId() == &m_thread;
}

//----------------------------------------------------------------------------
// Stack high-water mark
//----------------------------------------------------------------------------
uint32_t ZephyrThread::MeasureStackFree()
{
#if defined(CONFIG_INIT_STACKS) && defined(CONFIG_THREAD_STACK_INFO)
    size_t unused = 0;
    if (k_thread_stack_space_get(&m_thread, &unused) == 0)
        return static_cast<uint32_t>(unused);
#endif
    return dmq::STACK_UNKNOWN;
}

uint32_t ZephyrThread::GetStackFreeMin()
{
    return m_stackWatermark.Get([this] { return MeasureStackFree(); });
}

//----------------------------------------------------------------------------
// GetQueueSize
//----------------------------------------------------------------------------
size_t ZephyrThread::GetQueueSize()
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
void ZephyrThread::SetStackMem(k_thread_stack_t* stack, size_t stackSizeBytes)
{
    // A thread that exited itself still runs on the current stack until a
    // later ExitThread() joins it: finish that first, so the application can
    // reuse the old stack once this returns. Not from the thread itself.
    if (m_selfExited.load()) {
        DMQ_ASSERT_TRUE(k_current_get() != &m_thread);
        ExitThread();
    }
    // Not created, nor exited itself since the check above
    DMQ_ASSERT_TRUE(m_stackBase == nullptr);
    DMQ_ASSERT_TRUE(stack == nullptr || stackSizeBytes > 0);
    // k_thread_create() checks this only with __ASSERT (often compiled out)
    DMQ_ASSERT_TRUE(reinterpret_cast<uintptr_t>(stack) % Z_KERNEL_STACK_OBJ_ALIGN == 0);
    m_stackMem = stack;
    m_stackMemSize = (stack != nullptr) ? stackSizeBytes : 0;
    m_stackBytes.store(static_cast<uint32_t>((stack != nullptr) ? stackSizeBytes : STACK_SIZE));
}

//----------------------------------------------------------------------------
// SetQueueMem
//----------------------------------------------------------------------------
void ZephyrThread::SetQueueMem(void* queueBuffer, size_t bytes)
{
    // As SetStackMem(): finish a self-exit, which still owns the queue
    if (m_selfExited.load()) {
        DMQ_ASSERT_TRUE(k_current_get() != &m_thread);
        ExitThread();
    }
    // Not created, nor exited itself since the check above
    DMQ_ASSERT_TRUE(m_stackBase == nullptr);
    // Checked against the queue size here too, not only in CreateThread(),
    // so a wrong size faults where it was given
    DMQ_ASSERT_TRUE(queueBuffer == nullptr || bytes >= QueueMemSize(m_queueSize));
    m_queue.SetStorage(queueBuffer, bytes);
}

//----------------------------------------------------------------------------
// Sleep
//----------------------------------------------------------------------------
void ZephyrThread::Sleep(dmq::Duration timeout) {
    dmq::ThisThread::sleep_for(timeout);
}

//----------------------------------------------------------------------------
// DispatchDelegate
//----------------------------------------------------------------------------
bool ZephyrThread::DispatchDelegate(std::shared_ptr<dmq::DelegateMsg> msg)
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
    k_timeout_t timeout;
    if (FULL_POLICY == FullPolicy::TIMEOUT)
        timeout = ZephyrToTimeout(m_dispatchTimeout);   // rounded up; saturates with 32-bit timeouts
    else
        timeout = K_NO_WAIT;  // DROP and FAULT: non-blocking

    // URGENT routes to the queue Receive() always drains first.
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
        { const int st = k_mutex_lock(&m_statMutex, K_FOREVER); DMQ_ASSERT_TRUE(st == 0); (void)st; }  // Fails only on misuse (an ISR)
        if (depth > m_queueDepthMaxWindow) m_queueDepthMaxWindow = depth;
        if (depth > m_queueDepthMaxAll) m_queueDepthMaxAll = depth;
        k_mutex_unlock(&m_statMutex);
    }
#endif

    return true;
}

//----------------------------------------------------------------------------
// Process (Static Entry Point)
//----------------------------------------------------------------------------
void ZephyrThread::Process(void* p1, void* p2, void* p3)
{
    ZephyrThread* thread = static_cast<ZephyrThread*>(p1);
    if (thread)
    {
        thread->Run();
    }
    // Returning from entry point automatically terminates the thread in Zephyr
}

//----------------------------------------------------------------------------
// Run (Member Function Loop)
//----------------------------------------------------------------------------
//----------------------------------------------------------------------------
// DisarmWatchdog
//----------------------------------------------------------------------------
void ZephyrThread::DisarmWatchdog()
{
    // Under the lock, so a WatchdogCheckAll() in progress never pairs the old
    // heartbeat with a new timeout (a thread created again)
    WithWatchdogLock(GetWatchdogLock(), [this] { m_watchdog.Disarm(); });
}

//----------------------------------------------------------------------------
// WatchdogCheckAll
//----------------------------------------------------------------------------
void ZephyrThread::WatchdogCheckAll()
{
    // Report every expired thread to the watchdog hook under the lock, then
    // fault once after releasing it (WatchdogHandler() logs)
    dmq::os::detail::WatchdogReport report;
    {
        const dmq::LockGuard<dmq::RecursiveMutex> lock(GetWatchdogLock());
        ZephyrThread* p = GetWatchdogHead();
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
ZephyrThread*& ZephyrThread::GetWatchdogHead()
{
    static ZephyrThread* head = nullptr;
    return head;
}

//----------------------------------------------------------------------------
// GetWatchdogLock
//----------------------------------------------------------------------------
dmq::RecursiveMutex& ZephyrThread::GetWatchdogLock()
{
    static dmq::detail::Immortal<dmq::RecursiveMutex> s_lock;
    return s_lock.Get();
}

//----------------------------------------------------------------------------
// Run (Member Function Loop)
//----------------------------------------------------------------------------
void ZephyrThread::Run()
{
    bool selfExit = false;
    m_selfExitPtr = &selfExit;

    // Exit and idle handlers are copied onto this stack frame so they work on
    // every return path, including a self-exit where 'this' may already be freed.
    // The exit handler gets a full hang limit of its own. Always: deleting
    // the Thread from its own callback faults on this port, so it is alive.
    ThreadExitGuard exitGuard(m_exitHandler, &m_progress);
    ThreadIdleTimer idle(m_idleHandler, m_idleInterval);

    // dmq::ThisThread::GetCurrent() returns this thread from here on. Reset
    // before the exit handler runs (and destroyed before exitGuard on a
    // self-exit), so the exit handler sees nullptr.
    std::optional<dmq::CurrentThreadScope> currentScope;
    currentScope.emplace(this);

    if (m_startHandler)
        m_startHandler();

    // A start handler that exited this thread (ExitThread() on itself) leaves
    // right after the signal below: once CreateThread() returns, the Thread may
    // be destroyed, so nothing after the signal may touch 'this'.
    const bool exitedInStart = selfExit;

    if (m_startSync)
        k_sem_give(&m_startSem);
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
        // Otherwise block forever to save power. In microseconds (a 3 ms
        // watchdog's heartbeat isn't 0), rounded up and saturated.
        const auto wait = idle.WaitTimeUs(m_watchdog.HeartbeatWait());
        const k_timeout_t waitOption = (wait < std::chrono::microseconds::zero())
            ? K_FOREVER : ZephyrToTimeout(wait);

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
                    { const int st = k_mutex_lock(&m_statMutex, K_FOREVER); DMQ_ASSERT_TRUE(st == 0); (void)st; }  // Fails only on misuse (an ISR)
                    m_latencyTotalWindow += latency;
                    m_latencyCountWindow++;
                    if (latency > m_latencyMaxWindow) m_latencyMaxWindow = latency;
                    if (latency > m_latencyMaxAll) m_latencyMaxAll = latency;
                    m_dispatchCountAll++;
                    k_mutex_unlock(&m_statMutex);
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
                    { const int st = k_mutex_lock(&m_statMutex, K_FOREVER); DMQ_ASSERT_TRUE(st == 0); (void)st; }  // Fails only on misuse (an ISR)
                    m_invokeTotalWindow += invokeTime;
                    m_invokeCountWindow++;
                    if (invokeTime > m_invokeMaxWindow) m_invokeMaxWindow = invokeTime;
                    if (invokeTime > m_invokeMaxAll) m_invokeMaxAll = invokeTime;
                    k_mutex_unlock(&m_statMutex);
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

    // Clear before signalling: once ExitThread() returns, 'this' may be destroyed
    m_selfExitPtr = nullptr;
    // Signal that we are about to exit
    k_sem_give(&m_exitSem);
}

#if defined(DMQ_DATABUS_TOOLS)
//----------------------------------------------------------------------------
// SnapshotStats
//----------------------------------------------------------------------------
ZephyrThread::ThreadStats ZephyrThread::SnapshotStats()
{
    { const int st = k_mutex_lock(&m_statMutex, K_FOREVER); DMQ_ASSERT_TRUE(st == 0); (void)st; }  // Fails only on misuse (an ISR)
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

    k_mutex_unlock(&m_statMutex);
    return stats;
}
#endif

} // namespace dmq::os

#endif // DMQ_THREAD_ZEPHYR
