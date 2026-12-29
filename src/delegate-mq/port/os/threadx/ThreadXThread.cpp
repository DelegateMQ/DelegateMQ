// Compiles to nothing unless DMQ_THREAD_THREADX is selected, so every DelegateMQ source
// file can be added to a build (see src/DelegateMQ.cpp).
#include "delegate-mq/delegate/DelegateSelect.h"
#if defined(DMQ_THREAD_THREADX)

#include "delegate-mq/DelegateMQ.h"
#include "ThreadXThread.h"
#include "ThreadXTicks.h"
#include "delegate-mq/port/os/common/ThreadMsg.h"
#include "delegate-mq/port/os/common/ThreadHooks.h"
#include "delegate-mq/extras/util/Fault.h"
#include "delegate-mq/port/os/common/HangGuard.h"
#include <cstdio>
#include <stdexcept>
#include <cstring> // for memset
#include <new> // for std::nothrow

namespace dmq::os {

using namespace dmq;
using namespace dmq::util;

// Runs f under lock, or without it from tx_application_define(): no thread runs
// yet then, and a TX_MUTEX can't be waited on there (tx_mutex_get() returns
// TX_WAIT_ERROR during initialization, and ThreadXMutex faults on that). From
// an ISR the lock faults, as it should: the callers aren't ISR-safe.
template <class F>
static void WithRegistryLock(dmq::RecursiveMutex& lock, F&& f)
{
    if (detail::IsThreadXInitializing()) {
        f();
    } else {
        const dmq::LockGuard<dmq::RecursiveMutex> guard(lock);
        f();
    }
}

// Waits until ThreadX marks `thread` finished: it returned from its entry
// function (TX_COMPLETED) or was terminated (TX_TERMINATED). TX_COMPLETED means
// it is off its core, on SMP too: _tx_thread_shell_entry() sets it under the SMP
// protection and keeps that (via _tx_thread_preempt_disable) until
// _tx_thread_system_return() has switched the core away from the thread, and
// tx_thread_info_get() takes the protection, so it can't see TX_COMPLETED any
// earlier. TX_TERMINATED carries no such guarantee on SMP (a terminate from
// another core returns before the thread's core switches away); it's accepted
// because this port never terminates a thread before this wait, only an
// application calling tx_thread_terminate() on it could.
//
// Bounded (HangWait::EXIT_REAP, naming the thread). It has left its loop, but
// after a self-exit it may still be in its exit handler, which advanced
// progress as it started: the handler gets a full limit of its own.
static void WaitUntilFinished(TX_THREAD* thread, const char* name,
                              const std::atomic<uint32_t>& progress)
{
    dmq::detail::HangDeadline deadline(progress.load());
    UINT state = TX_READY;
    while (tx_thread_info_get(thread, nullptr, &state, nullptr, nullptr, nullptr,
                              nullptr, nullptr, nullptr) == TX_SUCCESS
           && state != TX_COMPLETED && state != TX_TERMINATED) {
        if (deadline.Expired(progress.load()))
            DMQ_HUNG_WAIT(name, dmq::HangWait::EXIT_REAP);
        tx_thread_sleep(1);
    }
}

// One step of a bounded wait (HangGuard.h), in ticks: at most HANG_WAIT_STEP,
// below TX_WAIT_FOREVER
static ULONG HangStepTicks()
{
    return ThreadXToTicks(dmq::detail::HangStep());
}

// Gets a semaphore, bounded: faults (what, naming the thread) after
// dmq::HANG_TIMEOUT without the semaphore or, with progress, without the
// thread finishing a message. Any result but a timeout is misuse and faults.
static void GetBounded(TX_SEMAPHORE* sem, const char* name, dmq::HangWait what,
                       const std::atomic<uint32_t>* progress)
{
    auto now = [progress]() { return progress ? progress->load() : 0u; };
    dmq::detail::HangDeadline deadline(now());
    for (;;) {
        const UINT st = tx_semaphore_get(sem, HangStepTicks());
        if (st == TX_SUCCESS)
            return;
        DMQ_ASSERT_TRUE(st == TX_NO_INSTANCE);   // a timeout
        if (deadline.Expired(now()))
            DMQ_HUNG_WAIT(name, what);
    }
}

#if defined(DMQ_DATABUS_TOOLS)
// The stats lock, skipped in tx_application_define(): a post made there (to a
// thread created there) updates the stats, a TX_MUTEX can't be waited on then
// (TX_WAIT_ERROR), and no thread runs to race. A wait-forever get fails only
// on misuse (an ISR).
// @return whether it was taken, for StatUnlock()
static bool StatLock(TX_MUTEX& mutex)
{
    if (detail::IsThreadXInitializing())
        return false;
    const UINT st = tx_mutex_get(&mutex, TX_WAIT_FOREVER);
    DMQ_ASSERT_TRUE(st == TX_SUCCESS);
    (void)st;
    return true;
}

static void StatUnlock(TX_MUTEX& mutex, bool locked)
{
    if (locked)
        tx_mutex_put(&mutex);
}
#endif

//----------------------------------------------------------------------------
// Thread Constructor
//----------------------------------------------------------------------------
ThreadXThread::ThreadXThread(const char* threadName, size_t maxQueueSize, FullPolicy fullPolicy, dmq::Duration dispatchTimeout, const char* cpuName)
    : THREAD_NAME(threadName)
    , CPU_NAME(cpuName)
    , m_queueSize((maxQueueSize == 0) ? DEFAULT_QUEUE_SIZE : maxQueueSize)
    , FULL_POLICY(fullPolicy)
    , m_dispatchTimeout(dispatchTimeout)
    , m_exit(false)
{
    // Zero out control blocks for safety (m_queue zeroes its own control
    // block in ThreadXDelegateQueue's constructor)
    memset(&m_thread, 0, sizeof(m_thread));
    memset(&m_exitSem, 0, sizeof(m_exitSem));
    memset(&m_startSem, 0, sizeof(m_startSem));
    m_stackBytes.store(static_cast<uint32_t>((STACK_SIZE + sizeof(ULONG) - 1) / sizeof(ULONG) * sizeof(ULONG)));

#if defined(DMQ_DATABUS_TOOLS)
    const UINT statErr = tx_mutex_create(&m_statMutex, const_cast<CHAR*>("StatMutex"), TX_INHERIT);
    DMQ_ASSERT_TRUE(statErr == TX_SUCCESS);
    (void)statErr;
#endif

    // Default Priority
    m_priority = static_cast<UINT>(dmq::THREADX_THREAD_PRIORITY); // DMQ_THREADX_THREAD_PRIORITY
}

//----------------------------------------------------------------------------
// Thread Destructor
//----------------------------------------------------------------------------
ThreadXThread::~ThreadXThread()
{
    // First: ThreadMonitor (DMQ_DATABUS_TOOLS) stops polling this thread
    NotifyThreadDestroyed(this);

    // Deleting a ThreadXThread from one of its own callbacks is not supported: the
    // destructor would free the stack and control block the thread is still
    // running on, and ThreadX/Zephyr (unlike FreeRTOS, whose idle task frees a
    // self-deleted task's stack) have no way to free them afterwards. Fault
    // immediately instead of corrupting memory. To stop a thread from inside
    // its own callback, call ExitThread() and delete the object from another
    // thread.
    if (m_thread.tx_thread_id != 0 && tx_thread_identify() == &m_thread)
        DMQ_ASSERT();

    ExitThread();

    // As in CreateThread(): no lock in tx_application_define()
    WithRegistryLock(GetWatchdogLock(), [this] {
        ThreadXThread** pp = &GetWatchdogHead();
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

#if defined(DMQ_DATABUS_TOOLS)
    tx_mutex_delete(&m_statMutex);
#endif

    // Guard against deleting invalid semaphore
    if (m_exitSem.tx_semaphore_id != 0) {
        tx_semaphore_delete(&m_exitSem);
    }
    if (m_startSem.tx_semaphore_id != 0) {
        tx_semaphore_delete(&m_startSem);
    }
}

//----------------------------------------------------------------------------
// CreateThread
//----------------------------------------------------------------------------
bool ThreadXThread::CreateThread(std::optional<dmq::Duration> watchdogTimeout)
{
    // From a thread or tx_application_define(), never an ISR (it allocates
    // and creates kernel objects)
    DMQ_ASSERT_TRUE(!detail::IsInsideThreadXInterrupt());

    // A thread that exited itself still has its control block, stack and queue
    // (it couldn't delete what it was running on): finish that exit first, as
    // ExitThread() from another thread does. Not from the thread itself.
    if (m_selfExited.load()) {
        DMQ_ASSERT_TRUE(tx_thread_identify() != &m_thread);
        ExitThread();
    }

    // Check if thread is already created (tx_thread_id is non-zero if created)
    if (m_thread.tx_thread_id == 0)
    {
        // ThreadX requires the caller to supply the stack. Allocated first, so
        // a failure (BAD_ALLOC() may throw) leaves nothing half set up. With
        // new (std::nothrow) on purpose (the CLAUDE.md "no new" rule allows a
        // justified exception): the fixed-block allocator is sized for small
        // objects and has a limited number of size classes
        // (DMQ_XALLOCATOR_MAX_ALLOCATORS), so multi-KB buffers would exhaust it,
        // and a ThreadX byte pool would require the application to create one.
        // Freed by the next CreateThread() or SetStackMem(), or the destructor
        // (ExitThread() keeps it). Stack must be ULONG aligned.
        // SetStackMem(): the application's stack instead, nothing allocated.
        void* stackStart = m_stackMem;
        ULONG stackBytes = m_stackMemSize;
        if (stackStart == nullptr) {
            const ULONG stackSizeWords = (STACK_SIZE + sizeof(ULONG) - 1) / sizeof(ULONG);
            m_stackMemory.reset(new (std::nothrow) ULONG[stackSizeWords]);
            if (!m_stackMemory)
                BAD_ALLOC();
            stackStart = m_stackMemory.get();
            stackBytes = stackSizeWords * sizeof(ULONG);
        }
        m_stackBytes.store(static_cast<uint32_t>(stackBytes));

        // Reset from a previous ExitThread(), so the thread can be created again
        m_exit.store(false);
        // Held from creation, so the watchdog never sees a gated thread as hung
        // before it reaches the gate (e.g. created before the scheduler runs)
        m_startGate.OnCreate();
        // Set before the thread exists: its loop reads the timeout before its
        // first queue wait. Faults on a bad timeout (negative, too long, or under
        // DIVISOR + 2 ticks); watched once its loop starts.
        const uint32_t watchdogMs = detail::WatchdogTimeoutMs(watchdogTimeout,
            std::chrono::microseconds((1000000u + TX_TIMER_TICKS_PER_SECOND - 1u) / TX_TIMER_TICKS_PER_SECOND));
        WithRegistryLock(GetWatchdogLock(), [this, watchdogMs] { m_watchdog.Arm(watchdogMs); });
        m_discard.store(false);
        m_discardedAtExit = 0;

        // 0. Create Synchronization Semaphore (Critical for cleanup)
        if (m_exitSem.tx_semaphore_id == 0) {
            const UINT st = tx_semaphore_create(&m_exitSem, const_cast<CHAR*>("ExitSem"), 0);
            DMQ_ASSERT_TRUE(st == TX_SUCCESS);
            (void)st;
        }
        if (m_startSem.tx_semaphore_id == 0) {
            const UINT st = tx_semaphore_create(&m_startSem, const_cast<CHAR*>("StartSem"), 0);
            DMQ_ASSERT_TRUE(st == TX_SUCCESS);
            (void)st;
        }

        // Called from a thread, CreateThread() waits for the start handler. From
        // tx_application_define() (no current thread) it cannot block; the start
        // handler then runs when the kernel starts, still before any message.
        m_startSync = (tx_thread_identify() != TX_NULL);

        // --- 1. Create Queue ---
        if (!m_queue.Create(m_queueSize, THREAD_NAME.c_str())) {
            DMQ_LOG_ERR("Thread", "\'%s\' failed to create its queue", THREAD_NAME.c_str());
            DisarmWatchdog();
            m_stackMemory.reset();
            m_startGate.OnCreateFailed();
            return false;
        }

        // --- 2. Create Thread ---
        const UINT ret = tx_thread_create(&m_thread,
                               const_cast<CHAR*>(THREAD_NAME.c_str()),
                               &ThreadXThread::Process,
                               0, // Unused: see GetInstanceRegistry()
                               stackStart,
                               stackBytes,
                               m_priority,
                               m_priority,
                               TX_NO_TIME_SLICE,
                               TX_DONT_START);

        if (ret != TX_SUCCESS) {
            DMQ_LOG_ERR("Thread", "failed to create thread \'%s\' (status %u)",
                THREAD_NAME.c_str(), static_cast<unsigned>(ret));

            // In tx_application_define() the queue can't be deleted again
            // (TX_CALLER_ERROR during initialization): fault, as a thread that
            // can't be created at startup is a configuration error
            DMQ_ASSERT_TRUE(!detail::IsThreadXInitializing());

            // Undo the above, so the Thread is as before and ExitThread() has
            // nothing to do (the gate is still closed: nothing was posted)
            DisarmWatchdog();
            m_queue.Destroy();
            memset(&m_thread, 0, sizeof(m_thread));
            m_stackMemory.reset();
            m_startGate.OnCreateFailed();
            return false;
        }

        m_stackWatermark.Start();   // GetStackFreeMin() may scan the stack now

        // Register before resuming: the thread must never be able to run
        // (and call Process()) before its registry entry exists.
        WithRegistryLock(GetInstanceRegistryLock(), [this] { GetInstanceRegistry()[&m_thread] = this; });

        // The cores set by SetCoreAffinity(), before the thread first runs
#if defined(TX_THREAD_SMP_MAX_CORES)
        if (m_coreMask != 0) {
            const ULONG allCores = (1ul << TX_THREAD_SMP_MAX_CORES) - 1ul;
            DMQ_ASSERT_TRUE((m_coreMask & ~allCores) == 0);
            tx_thread_smp_core_exclude(&m_thread, allCores & ~static_cast<ULONG>(m_coreMask));
        }
#else
        DMQ_ASSERT_TRUE(m_coreMask == 0 || (m_coreMask & 1u) != 0);
#endif

        // Posts are accepted from here on: before the start handler, which may
        // post to this thread
        m_gate.Open();
        // SetThreadPriority() may change the thread's priority from here on
        m_priorityGate.Open();

        tx_thread_resume(&m_thread);

        // Wait for the start handler to complete
        // Bounded: a start handler that never returns faults, naming the thread
        if (m_startSync)
            GetBounded(&m_startSem, THREAD_NAME.c_str(), dmq::HangWait::START, nullptr);

        if (watchdogMs != 0)
        {
            // Add to watchdog registry if not already present
            WithRegistryLock(GetWatchdogLock(), [this] {
                bool found = false;
                ThreadXThread* p = GetWatchdogHead();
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
// SetThreadPriority
//----------------------------------------------------------------------------
bool ThreadXThread::SetThreadPriority(UINT priority)
{
    // Checked here, not only by the kernel: before CreateThread() a bad value
    // would be stored and fault there instead
    if (priority >= TX_MAX_PRIORITIES) {
        DMQ_LOG_WRN("ThreadXThread", "%s: priority %u out of range 0-%u",
            THREAD_NAME.c_str(), static_cast<unsigned>(priority), static_cast<unsigned>(TX_MAX_PRIORITIES) - 1u);
        return false;
    }
    // If the thread is running, update it live, inside the priority gate:
    // ExitThread() closes it and waits for this before deleting the control
    // block. m_priority changes only once the kernel accepts the value:
    // GetThreadPriority() and a later CreateThread() must not see a rejected one.
    if (m_priorityGate.Enter()) {
        UINT oldPriority;
        const UINT status = tx_thread_priority_change(&m_thread, priority, &oldPriority);
        m_priorityGate.Leave();
        if (status != TX_SUCCESS) {
            DMQ_LOG_WRN("ThreadXThread", "%s: priority %u rejected (status %u)",
                THREAD_NAME.c_str(), static_cast<unsigned>(priority), static_cast<unsigned>(status));
            return false;
        }
    }
    m_priority = priority;
    return true;
}

//----------------------------------------------------------------------------
// SetPriority
//----------------------------------------------------------------------------
bool ThreadXThread::SetPriority(ThreadPriority band, int step)
{
    // 0 is most urgent: IDLE at TX_MAX_PRIORITIES - 1, TIME_CRITICAL at 0
    const int least = static_cast<int>(TX_MAX_PRIORITIES) - 1;
    const auto bands = detail::SpreadPriorityBands(least, least / 2, 0);
    return SetThreadPriority(static_cast<UINT>(detail::PriorityToNative(bands, band, step)));
}

//----------------------------------------------------------------------------
// GetThreadPriority
//----------------------------------------------------------------------------
UINT ThreadXThread::GetThreadPriority()
{
    return m_priority;
}

//----------------------------------------------------------------------------
// ExitThread
//----------------------------------------------------------------------------
void ThreadXThread::ExitThread(ExitPolicy policy)
{
    // It blocks (the exit message, the wait for the thread) and deletes kernel
    // objects: never from an ISR (tx_thread_identify() would return the
    // interrupted thread there, not tell it apart)
    DMQ_ASSERT_TRUE(!detail::IsInsideThreadXInterrupt());

    if (m_queue.IsCreated())
    {
        // Not from tx_application_define(): ThreadX refuses to terminate or
        // delete a thread, queue or semaphore during initialization
        // (TX_CALLER_ERROR), so nothing created could be undone. Exit it once
        // the kernel runs.
        DMQ_ASSERT_TRUE(!detail::IsThreadXInitializing());

        // No new posts: DispatchDelegate() reports NOT_RUNNING from here on
        m_gate.Close();

        // No more priority changes, and none in progress once the control
        // block can be deleted (SetThreadPriority() never blocks, so this is short)
        m_priorityGate.Close();
        m_priorityGate.WaitIdle([] { tx_thread_sleep(1); }, DMQ_HANG_SITE(THREAD_NAME.c_str()));

        // Set before m_exit: Run() reads it for every message ahead of the exit message
        m_discard.store(policy == ExitPolicy::DISCARD);
        m_exit.store(true);

        // A thread held at its start gate isn't waiting on its queue: wake it so it
        // sees the exit flag (set above) and leaves. Never touches the gate itself,
        // which may be destroyed once the thread is released.
        m_startGate.Wake();

        // Determine self-exit BEFORE attempting to enqueue the exit message.
        // If this thread is destroying itself from within its own dispatched
        // callback, it is not consuming its own queue right now -- it is
        // blocked here, inside ExitThread(). A blocking tx_queue_send() would
        // deadlock forever if the queue happened to be full. No message needs
        // to be queued in that case: Run()'s dispatch loop already checks
        // m_selfExitPtr immediately after the current callback invoke
        // returns, and unwinds without touching 'this' again.
        //
        // A self-exiting thread must also NOT do the cleanup below: it is still
        // running on m_stackMemory with m_thread linked in the kernel, so
        // deleting the queue, wiping m_thread or freeing the stack here would
        // corrupt ThreadX state. It cancels the queued messages (the queue
        // stays), sets the flags and returns; the cleanup runs in a
        // later ExitThread() from another thread (typically ~ThreadXThread()),
        // which sees m_selfExited and waits for the thread to finish instead of
        // doing the exit-message handshake. Same approach as ZephyrThread.
        TX_THREAD* currentThread = tx_thread_identify();
        bool isSelfExit = (currentThread == &m_thread);

        if (isSelfExit) {
            m_selfExited.store(true);
            if (m_selfExitPtr) { *m_selfExitPtr = true; m_selfExitPtr = nullptr; }
            m_startGate.Leave();     // exited from its start handler: never reaches the gate
            // Self-exit: this thread runs no more messages, and the object may be
            // destroyed once this handler returns. Stop watchdog checks now.
            DisarmWatchdog();
            // The messages already queued will never run: cancel them now, so
            // a sender waiting on one (async-wait) isn't left waiting until the
            // deferred cleanup, which may never come. The queue itself stays.
            ReportDiscarded(m_discardedAtExit + m_gate.DrainIdle(m_queue, [] { tx_thread_sleep(1); }, DMQ_HANG_SITE(THREAD_NAME.c_str())),
                THREAD_NAME.c_str());
            m_discardedAtExit = 0;
            return;
        }

        if (m_selfExited.load()) {
            // The thread self-exited earlier and is returning (or has returned)
            // from Run() on its own, possibly still running its exit handler.
            // Wait until ThreadX marks it finished before terminating/deleting
            // it below
            WaitUntilFinished(&m_thread, THREAD_NAME.c_str(), m_progress);
        } else {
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
                while (!m_queue.Send(msg, /*highPriority=*/false, HangStepTicks())) {
                    if (deadline.Expired(m_progress.load()))
                        DMQ_HUNG_WAIT(THREAD_NAME.c_str(), dmq::HangWait::EXIT_SEND);
                }
            }

            // Wait for Run() to signal completion. Bounded: a handler that never
            // returns faults naming the thread; a finished message
            // (ExitPolicy::DRAIN) restarts the limit.
            GetBounded(&m_exitSem, THREAD_NAME.c_str(), dmq::HangWait::EXIT_SIGNAL, &m_progress);
#if defined(TX_THREAD_SMP_MAX_CORES)
            // SMP: Run() has posted the semaphore but may still be running on
            // another core, returning to ThreadX. tx_thread_terminate() there
            // would suspend it from here while it suspends itself in
            // _tx_thread_shell_entry() (unlinking it twice from the ready list),
            // and returns before that core switches away, so the control block
            // and stack would be freed under it. Let it finish first. On a single
            // core it isn't running while this thread is: terminating it is safe.
            WaitUntilFinished(&m_thread, THREAD_NAME.c_str(), m_progress);
#endif
        }

        // Force terminate if still running (safety net)
        // tx_thread_terminate returns TX_SUCCESS if terminated or TX_THREAD_ERROR if already terminated
        // The thread has finished (or, on a self-exit, is in its last handler):
        // stop watchdog checks. Not earlier, so a thread that hangs while
        // ExitThread() waits for it is still reported.
        DisarmWatchdog();

        // The thread is done: its last stack reading, before the control block
        // is cleared below (its stack pointers go with it)
        m_stackWatermark.Finish(MeasureStackFree(), [] { tx_thread_sleep(1); }, DMQ_HANG_SITE(THREAD_NAME.c_str()));

        tx_thread_terminate(&m_thread);
        tx_thread_delete(&m_thread);

        // A post that got in before the gate closed may still be inside its
        // send: drain, wait for it, drain again, so nothing is sent to the
        // queue once it's deleted (see DispatchGate::DrainIdle())
        ReportDiscarded(m_discardedAtExit + m_gate.DrainIdle(m_queue, [] { tx_thread_sleep(1); }, DMQ_HANG_SITE(THREAD_NAME.c_str())),
            THREAD_NAME.c_str());
        m_discardedAtExit = 0;
        m_queue.Destroy();

        // Remove the registry entry before clearing/reusing the control block
        // (see GetInstanceRegistry() for why this exists).
        WithRegistryLock(GetInstanceRegistryLock(), [this] { GetInstanceRegistry().erase(&m_thread); });

        // Clear control block so CreateThread could potentially be called again
        memset(&m_thread, 0, sizeof(m_thread));
        m_selfExited.store(false);
    }
}

//----------------------------------------------------------------------------
// Stack high-water mark
//----------------------------------------------------------------------------
uint32_t ThreadXThread::MeasureStackFree() const
{
#if defined(TX_DISABLE_STACK_FILLING)
    return dmq::STACK_UNKNOWN;
#else
    // tx_thread_create() filled the stack with TX_STACK_FILL; the stack grows
    // down, so the fill bytes still intact at its low end were never used
#if defined(TX_ENABLE_RANDOM_NUMBER_STACK_FILLING) && defined(TX_ENABLE_STACK_CHECKING)
    const UCHAR fill = static_cast<UCHAR>(m_thread.tx_thread_stack_fill_value & 0xFFu);
#else
    const UCHAR fill = static_cast<UCHAR>(0xEFu);
#endif
    const UCHAR* p = static_cast<const UCHAR*>(m_thread.tx_thread_stack_start);
    const UCHAR* end = static_cast<const UCHAR*>(m_thread.tx_thread_stack_end);
    if (p == nullptr || end == nullptr)
        return dmq::STACK_UNKNOWN;
    uint32_t free = 0;
    while (p <= end && *p == fill) {
        ++p;
        ++free;
    }
    return free;
#endif
}

uint32_t ThreadXThread::GetStackFreeMin()
{
    return m_stackWatermark.Get([this] { return MeasureStackFree(); });
}

//----------------------------------------------------------------------------
// GetThreadId
//----------------------------------------------------------------------------
TX_THREAD* ThreadXThread::GetThreadId()
{
    return &m_thread;
}

//----------------------------------------------------------------------------
// GetCurrentThreadId
//----------------------------------------------------------------------------
TX_THREAD* ThreadXThread::GetCurrentThreadId()
{
    return tx_thread_identify();
}

//----------------------------------------------------------------------------
// IsCurrentThread
//----------------------------------------------------------------------------
bool ThreadXThread::IsCurrentThread()
{
    // Never from an interrupt: tx_thread_identify() returns the thread it
    // interrupted there. Only the address of m_thread, never its fields: a
    // thread that isn't created is never the current one, and tx_thread_id is
    // cleared by another thread's ExitThread() while this runs (#61).
    if (detail::IsInsideThreadXInterrupt())
        return false;
    return GetCurrentThreadId() == &m_thread;
}

//----------------------------------------------------------------------------
// GetQueueSize
//----------------------------------------------------------------------------
size_t ThreadXThread::GetQueueSize()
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
void ThreadXThread::SetStackMem(void* stackBuffer, uint32_t stackSizeBytes)
{
    // A thread that exited itself still runs on the current stack until a
    // later ExitThread() deletes it: finish that first, so the application can
    // reuse the old stack once this returns. Not from the thread itself.
    if (m_selfExited.load()) {
        DMQ_ASSERT_TRUE(tx_thread_identify() != &m_thread);
        ExitThread();
    }
    // Not created, nor exited itself since the check above
    DMQ_ASSERT_TRUE(m_thread.tx_thread_id == 0);
    DMQ_ASSERT_TRUE(stackBuffer == nullptr || stackSizeBytes >= TX_MINIMUM_STACK);
    DMQ_ASSERT_TRUE(reinterpret_cast<uintptr_t>(stackBuffer) % alignof(ULONG) == 0);
    // A heap stack from an earlier CreateThread() isn't needed any more
    if (stackBuffer != nullptr)
        m_stackMemory.reset();
    m_stackMem = stackBuffer;
    m_stackMemSize = (stackBuffer != nullptr) ? stackSizeBytes : 0;
    m_stackBytes.store((stackBuffer != nullptr)
        ? stackSizeBytes
        : static_cast<uint32_t>((STACK_SIZE + sizeof(ULONG) - 1) / sizeof(ULONG) * sizeof(ULONG)));
}

//----------------------------------------------------------------------------
// SetQueueMem
//----------------------------------------------------------------------------
void ThreadXThread::SetQueueMem(void* queueBuffer, size_t bytes)
{
    // As SetStackMem(): finish a self-exit, which still owns the queue
    if (m_selfExited.load()) {
        DMQ_ASSERT_TRUE(tx_thread_identify() != &m_thread);
        ExitThread();
    }
    // Not created, nor exited itself since the check above
    DMQ_ASSERT_TRUE(m_thread.tx_thread_id == 0);
    // Checked against the queue size here too, not only in CreateThread(),
    // so a wrong size faults where it was given
    DMQ_ASSERT_TRUE(queueBuffer == nullptr || bytes >= QueueMemSize(m_queueSize));
    m_queue.SetStorage(queueBuffer, bytes);
}

//----------------------------------------------------------------------------
// Sleep
//----------------------------------------------------------------------------
void ThreadXThread::Sleep(dmq::Duration timeout) {
    dmq::ThisThread::sleep_for(timeout);
}

//----------------------------------------------------------------------------
// DispatchDelegate
//----------------------------------------------------------------------------
bool ThreadXThread::DispatchDelegate(std::shared_ptr<dmq::DelegateMsg> msg)
{
    // Not running: refuse before allocating (checked again, under the gate's
    // lock, once the message exists)
    if (!m_gate.IsOpen()) {
        ReportNotRunning(THREAD_NAME.c_str());
        return false;
    }

    // Allocate message container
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

    // Compute wait option based on policy.
    ULONG wait_option;
    if (FULL_POLICY == FullPolicy::TIMEOUT) {
        // Rounded up (this rounded down before: under one tick became TX_NO_WAIT)
        wait_option = ThreadXToTicks(m_dispatchTimeout);
    } else
        wait_option = TX_NO_WAIT;  // DROP and FAULT: non-blocking

    // URGENT routes to its own lane (drained before NORMAL), preserving
    // FIFO order within each lane -- see ThreadXDelegateQueue.h for why this is
    // NOT tx_queue_front_send (that would make URGENT messages LIFO, not FIFO).
    const bool sent = m_queue.Send(threadMsg, msg->GetPriority() == Priority::URGENT, wait_option);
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
        delete threadMsg; // Failed to enqueue, prevent leak
        return false;
    }

#if defined(DMQ_DATABUS_TOOLS)
    // Update monitoring stats
    const bool statLocked = StatLock(m_statMutex);
    if (depth > m_queueDepthMaxWindow) m_queueDepthMaxWindow = depth;
    if (depth > m_queueDepthMaxAll) m_queueDepthMaxAll = depth;
    StatUnlock(m_statMutex, statLocked);
#endif

    return true;
}

//----------------------------------------------------------------------------
// Process (Static Entry Point)
//----------------------------------------------------------------------------
void ThreadXThread::Process(ULONG /*instance*/)
{
    ThreadXThread* thread = nullptr;
    {
        const dmq::LockGuard<dmq::RecursiveMutex> lock(GetInstanceRegistryLock());
        auto it = GetInstanceRegistry().find(tx_thread_identify());
        if (it != GetInstanceRegistry().end())
            thread = it->second;
    }

    DMQ_ASSERT_TRUE(thread != nullptr);
    thread->Run();
}

//----------------------------------------------------------------------------
// DisarmWatchdog
//----------------------------------------------------------------------------
void ThreadXThread::DisarmWatchdog()
{
    // Under the lock, so a WatchdogCheckAll() in progress never pairs the old
    // heartbeat with a new timeout (a thread created again)
    WithRegistryLock(GetWatchdogLock(), [this] { m_watchdog.Disarm(); });
}

//----------------------------------------------------------------------------
// WatchdogCheckAll
//----------------------------------------------------------------------------
void ThreadXThread::WatchdogCheckAll()
{
    // Report every expired thread to the watchdog hook under the lock, then
    // fault once after releasing it (WatchdogHandler() logs)
    dmq::os::detail::WatchdogReport report;
    {
        const dmq::LockGuard<dmq::RecursiveMutex> lock(GetWatchdogLock());
        ThreadXThread* p = GetWatchdogHead();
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
// GetInstanceRegistry
//----------------------------------------------------------------------------
dmq::xmap<TX_THREAD*, ThreadXThread*>& ThreadXThread::GetInstanceRegistry()
{
    static dmq::detail::Immortal<dmq::xmap<TX_THREAD*, ThreadXThread*>> s_registry;
    return s_registry.Get();
}

//----------------------------------------------------------------------------
// GetInstanceRegistryLock
//----------------------------------------------------------------------------
dmq::RecursiveMutex& ThreadXThread::GetInstanceRegistryLock()
{
    static dmq::detail::Immortal<dmq::RecursiveMutex> s_lock;
    return s_lock.Get();
}

//----------------------------------------------------------------------------
// GetWatchdogHead
//----------------------------------------------------------------------------
ThreadXThread*& ThreadXThread::GetWatchdogHead()
{
    static ThreadXThread* head = nullptr;
    return head;
}

//----------------------------------------------------------------------------
// GetWatchdogLock
//----------------------------------------------------------------------------
dmq::RecursiveMutex& ThreadXThread::GetWatchdogLock()
{
    static dmq::detail::Immortal<dmq::RecursiveMutex> s_lock;
    return s_lock.Get();
}

//----------------------------------------------------------------------------
// Run (Member Function Loop)
//----------------------------------------------------------------------------
void ThreadXThread::Run()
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
        tx_semaphore_put(&m_startSem);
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
        // Otherwise block forever to save power. Rounded up and saturated.
        const auto wait = idle.WaitTimeUs(m_watchdog.HeartbeatWait());
        const ULONG waitOption = (wait < std::chrono::microseconds::zero())
            ? TX_WAIT_FOREVER : ThreadXToTicks(wait);

        msg = m_queue.Receive(waitOption);
        // Whatever runs next (a message, the idle handler) gets the full timeout
        m_watchdog.Beat();
        if (!msg)
        {
            // Exit requested but no exit message arrived (e.g. it could not be allocated)
            if (m_exit.load())
                break;

            // Timeout or other failure: run the idle handler if it is due
            if (idle.IsDue())
            {
                idle.Run();
                // The idle handler exited this thread (and may have deleted it): leave
                // without touching 'this', as the message path does
                if (selfExit)
                    return;
            }
            continue;
        }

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
                const bool statLocked = StatLock(m_statMutex);
                m_latencyTotalWindow += latency;
                m_latencyCountWindow++;
                if (latency > m_latencyMaxWindow) m_latencyMaxWindow = latency;
                if (latency > m_latencyMaxAll) m_latencyMaxAll = latency;
                m_dispatchCountAll++;
                StatUnlock(m_statMutex, statLocked);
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
                const bool statLocked = StatLock(m_statMutex);
                m_invokeTotalWindow += invokeTime;
                m_invokeCountWindow++;
                if (invokeTime > m_invokeMaxWindow) m_invokeMaxWindow = invokeTime;
                if (invokeTime > m_invokeMaxAll) m_invokeMaxAll = invokeTime;
                StatUnlock(m_statMutex, statLocked);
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

    // Run the exit handler before signalling ExitThread(), so it returns only after it
    currentScope.reset();
    m_watchdog.Beat();   // the exit handler gets the full timeout
    exitGuard.Fire();

    // Clear before signalling: once ExitThread() returns, 'this' may be destroyed
    m_selfExitPtr = nullptr;
    // Signal ExitThread() that the loop has exited
    tx_semaphore_put(&m_exitSem);
}

#if defined(DMQ_DATABUS_TOOLS)
//----------------------------------------------------------------------------
// SnapshotStats
//----------------------------------------------------------------------------
ThreadXThread::ThreadStats ThreadXThread::SnapshotStats()
{
    const bool statLocked = StatLock(m_statMutex);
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

    // Reset windowed stats
    m_queueDepthMaxWindow = 0;
    m_latencyTotalWindow = dmq::HighResClock::duration::zero();
    m_latencyCountWindow = 0;
    m_latencyMaxWindow = dmq::HighResClock::duration::zero();

    m_invokeTotalWindow = dmq::HighResClock::duration::zero();
    m_invokeCountWindow = 0;
    m_invokeMaxWindow = dmq::HighResClock::duration::zero();

    StatUnlock(m_statMutex, statLocked);

    // Outside the stats lock, as on the other ports
    stats.stack_size = GetStackSize();
    stats.stack_free_min = GetStackFreeMin();
    return stats;
}
#endif

} // namespace dmq::os

#endif // DMQ_THREAD_THREADX
