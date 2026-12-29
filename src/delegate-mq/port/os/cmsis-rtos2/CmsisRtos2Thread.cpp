// Compiles to nothing unless DMQ_THREAD_CMSIS_RTOS2 is selected, so every DelegateMQ source
// file can be added to a build (see src/DelegateMQ.cpp).
#include "delegate-mq/delegate/DelegateSelect.h"
#if defined(DMQ_THREAD_CMSIS_RTOS2)

#include "delegate-mq/DelegateMQ.h"
#include "CmsisRtos2Thread.h"
#include "CmsisRtos2Ticks.h"
#include "delegate-mq/port/os/common/ThreadMsg.h"
#include "delegate-mq/port/os/common/ThreadHooks.h"
#include "delegate-mq/extras/util/Fault.h"
#include "delegate-mq/port/os/common/HangGuard.h"
#include <cstdio>
#include <stdexcept>
#include <new>

namespace dmq::os {

using namespace dmq;
using namespace dmq::util;

// True once osKernelStart() has run: before it nothing can block, and a mutex
// can't be waited on (Keil RTX5 refuses osMutexAcquire() then).
//
// Zephyr's CMSIS-RTOS2 compatibility layer (subsys/portability/cmsis_rtos_v2/)
// never implements osKernelGetState() -- calling it is a link error -- but on
// Zephyr the kernel is already scheduling before main() runs (there is no
// separate osKernelStart() call on this backend; see os/cmsis-rtos2's
// main_delegate.cpp), so it would always report osKernelRunning anyway.
// __ZEPHYR__ is defined by Zephyr's own build system on every compile.
static bool KernelRunning()
{
#if defined(__ZEPHYR__)
    return true;
#else
    return osKernelGetState() == osKernelRunning;
#endif
}

// Runs f under lock once the kernel runs, without it before (no other thread
// runs yet then)
template <class F>
static void WithRegistryLock(dmq::RecursiveMutex& lock, F&& f)
{
    if (KernelRunning()) {
        const dmq::LockGuard<dmq::RecursiveMutex> guard(lock);
        f();
    } else {
        f();
    }
}

// One step of a bounded wait (HangGuard.h), in ticks: at most HANG_WAIT_STEP,
// below osWaitForever
static uint32_t HangStepTicks()
{
    return CmsisRtos2ToTicks(dmq::detail::HangStep());
}

// Acquires a semaphore, bounded: faults (what, naming the thread) after
// dmq::HANG_TIMEOUT without the semaphore or, with progress, without the
// thread finishing a message. Any result but a timeout is misuse (an ISR).
static void AcquireBounded(osSemaphoreId_t sem, const char* name, dmq::HangWait what,
                           const std::atomic<uint32_t>* progress)
{
    auto now = [progress]() { return progress ? progress->load() : 0u; };
    dmq::detail::HangDeadline deadline(now());
    for (;;) {
        const osStatus_t st = osSemaphoreAcquire(sem, HangStepTicks());
        if (st == osOK)
            return;
        DMQ_ASSERT_TRUE(st == osErrorTimeout || st == osErrorResource);   // a timeout
        if (deadline.Expired(now()))
            DMQ_HUNG_WAIT(name, what);
    }
}

#if defined(DMQ_DATABUS_TOOLS)
// Priority inheritance, as dmq::Mutex: senders of every priority and the
// monitor's SnapshotStats() share the stats lock
static const osMutexAttr_t s_statMutexAttr = { "StatMutex", osMutexPrioInherit, NULL, 0U };

// The stats lock, taken only once the kernel runs: RTX5 refuses
// osMutexAcquire() before osKernelStart() (a post from main() between
// CreateThread() and osKernelStart() updates the stats), and no other thread
// runs yet then. Skipped too while the mutex doesn't exist (before the first
// CreateThread(), when nothing runs on this thread). A wait-forever acquire
// fails only on misuse (an ISR).
// @return whether it was taken, for StatUnlock()
static bool StatLock(osMutexId_t mutex)
{
    if (mutex == NULL || !KernelRunning())
        return false;
    const osStatus_t st = osMutexAcquire(mutex, osWaitForever);
    DMQ_ASSERT_TRUE(st == osOK);
    (void)st;
    return true;
}

static void StatUnlock(osMutexId_t mutex, bool locked)
{
    if (locked)
        osMutexRelease(mutex);
}
#endif

//----------------------------------------------------------------------------
// Thread Constructor
//----------------------------------------------------------------------------
CmsisRtos2Thread::CmsisRtos2Thread(const char* threadName, size_t maxQueueSize, FullPolicy fullPolicy, dmq::Duration dispatchTimeout, const char* cpuName)
    : THREAD_NAME(threadName)
    , CPU_NAME(cpuName)
    , m_queueSize((maxQueueSize == 0) ? DEFAULT_QUEUE_SIZE : maxQueueSize)
    , FULL_POLICY(fullPolicy)
    , m_dispatchTimeout(dispatchTimeout)
    , m_exit(false)
{
    // Default Priority
    m_priority = static_cast<osPriority_t>(dmq::CMSIS_RTOS2_THREAD_PRIORITY); // DMQ_CMSIS_RTOS2_THREAD_PRIORITY
    // A bad DMQ_CMSIS_RTOS2_THREAD_PRIORITY faults here, not as a failed osThreadNew()
    DMQ_ASSERT_TRUE(m_priority >= osPriorityLow && m_priority <= osPriorityRealtime7);
    m_stackSize.store(STACK_SIZE);   // what CreateThread() asks for

#if defined(DMQ_DATABUS_TOOLS)
    // NULL before osKernelInitialize() (a Thread at file scope): created
    // again in CreateThread() then
    m_statMutex = osMutexNew(&s_statMutexAttr);
#endif
}

//----------------------------------------------------------------------------
// Thread Destructor
//----------------------------------------------------------------------------
CmsisRtos2Thread::~CmsisRtos2Thread()
{
    // First: ThreadMonitor (DMQ_DATABUS_TOOLS) stops polling this thread
    NotifyThreadDestroyed(this);

    ExitThread();

    // A thread on an application stack that exited itself still runs on that
    // stack until it parks: wait for that, then terminate it. Deleting this
    // Thread from its own callback can't: the thread would park on freed memory.
    if (m_parkedThread != NULL) {
        DMQ_ASSERT_TRUE(m_parkedThread != osThreadGetId());
        ReapUserStackThread(m_parkedThread);
        m_parkedThread = NULL;
    }

    // As in CreateThread(): no lock before osKernelStart()
    WithRegistryLock(GetWatchdogLock(), [this] {
        CmsisRtos2Thread** pp = &GetWatchdogHead();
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
    if (m_statMutex) {
        osMutexDelete(m_statMutex);
        m_statMutex = NULL;
    }
#endif

    // Cleanup semaphore if it exists
    if (m_exitSem) {
        osSemaphoreDelete(m_exitSem);
        m_exitSem = NULL;
    }

    if (m_startSem) {
        osSemaphoreDelete(m_startSem);
        m_startSem = NULL;
    }
}

//----------------------------------------------------------------------------
// CreateThread
//----------------------------------------------------------------------------
void CmsisRtos2Thread::SetStackMem(void* stackBuffer, uint32_t stackSizeBytes)
{
    DMQ_ASSERT_TRUE(m_thread == NULL);
    DMQ_ASSERT_TRUE(stackBuffer == nullptr || stackSizeBytes > 0);
    // 8-byte aligned: the Arm ABI and Keil RTX5 require it (K_THREAD_STACK_DEFINE() is)
    DMQ_ASSERT_TRUE((reinterpret_cast<uintptr_t>(stackBuffer) & 7u) == 0);
    // A thread that exited itself may still be parked on the current stack:
    // terminate it before the application can reuse or free that stack
    if (m_parkedThread != NULL) {
        DMQ_ASSERT_TRUE(m_parkedThread != osThreadGetId());
        ReapUserStackThread(m_parkedThread);
        m_parkedThread = NULL;
    }
    m_stackMem = stackBuffer;
    m_stackMemSize = (stackBuffer != nullptr) ? stackSizeBytes : 0;
    m_stackSize.store(stackBuffer != nullptr ? stackSizeBytes : STACK_SIZE);
}

void CmsisRtos2Thread::SetQueueMem(void* queueBuffer, uint32_t bytes)
{
    DMQ_ASSERT_TRUE(m_thread == NULL);
    // Checked here too, not only in CreateThread(), so a wrong size faults
    // where it was given
    DMQ_ASSERT_TRUE(queueBuffer == nullptr || bytes >= QueueMemSize(m_queueSize));
    m_queue.SetStorage(queueBuffer, bytes);
}

void CmsisRtos2Thread::ReapUserStackThread(osThreadId_t thread)
{
    // Process() sets m_threadParked as the thread's last access to this
    // object, then waits for good. Not terminated before: it may still be
    // running its exit handler, or on its way out of Run().
    // Bounded (HangWait::EXIT_REAP). After a self-exit the thread may still be
    // in its exit handler, which advanced m_progress as it started: the handler
    // gets a full limit of its own, the rest of the thread's exit is short.
    dmq::detail::HangDeadline deadline(m_progress.load());
    while (!m_threadParked.load()) {
        if (deadline.Expired(m_progress.load()))
            DMQ_HUNG_WAIT(THREAD_NAME.c_str(), dmq::HangWait::EXIT_REAP);
        osDelay(1);
    }
    // Terminated from here, it's off the stack when this returns (Keil RTX5
    // and Zephyr terminate a thread that isn't running at once; Zephyr's SMP
    // k_thread_abort() waits for one running on another CPU)
    (void)osThreadTerminate(thread);
}

bool CmsisRtos2Thread::CreateThread(std::optional<dmq::Duration> watchdogTimeout)
{
    if (m_thread == NULL)
    {
        // A thread on an application stack that exited itself: terminate it
        // before the stack is used again. Not from that thread itself (a
        // callback that exited its thread and creates it again).
        if (m_parkedThread != NULL) {
            DMQ_ASSERT_TRUE(m_parkedThread != osThreadGetId());
            ReapUserStackThread(m_parkedThread);
            m_parkedThread = NULL;
        }

        // Reset from a previous ExitThread(), so the thread can be created again
        m_exit.store(false);
        // Held from creation, so the watchdog never sees a gated thread as hung
        // before it reaches the gate (e.g. created before the scheduler runs)
        m_startGate.OnCreate();
        // Set before the thread exists: its loop reads the timeout before its
        // first queue wait. Faults on a bad timeout (negative, too long, or under
        // DIVISOR + 2 ticks); watched once its loop starts.
        const uint32_t tickHz = CmsisRtos2TickFreq();
        const uint32_t watchdogMs = detail::WatchdogTimeoutMs(watchdogTimeout,
            std::chrono::microseconds((1000000u + tickHz - 1u) / tickHz));
        WithRegistryLock(GetWatchdogLock(), [this, watchdogMs] { m_watchdog.Arm(watchdogMs); });
        m_discard.store(false);
        m_discardedAtExit = 0;

        // 1. Create Exit Semaphore (Max 1, Initial 0)
        // We use this to wait for the thread to shut down gracefully. Created
        // once and reused across ExitThread()/CreateThread() cycles (ExitThread()
        // doesn't delete it; the destructor does), so a restart doesn't leak one.
        if (m_exitSem == NULL) {
            m_exitSem = osSemaphoreNew(1, 0, NULL);
            if (m_exitSem == NULL) {
                DMQ_LOG_ERR("Thread", "\'%s\' failed to create its exit semaphore", THREAD_NAME.c_str());
                DisarmWatchdog();
                m_startGate.OnCreateFailed();
                return false;
            }
        }

#if defined(DMQ_DATABUS_TOOLS)
        // The stats mutex, if the constructor ran before osKernelInitialize()
        // (a Thread at file scope). Kept, like the exit semaphore.
        if (m_statMutex == NULL) {
            m_statMutex = osMutexNew(&s_statMutexAttr);
            if (m_statMutex == NULL) {
                DMQ_LOG_ERR("Thread", "\'%s\' failed to create its stats mutex", THREAD_NAME.c_str());
                DisarmWatchdog();
                m_startGate.OnCreateFailed();
                return false;
            }
        }
#endif

        // 2. Create Message Queue
        if (!m_queue.Create(m_queueSize)) {
            DMQ_LOG_ERR("Thread", "\'%s\' failed to create its queue", THREAD_NAME.c_str());
            DisarmWatchdog();
            m_startGate.OnCreateFailed();
            return false;
        }

        // 3. Create Thread
        osThreadAttr_t attr = {};
        attr.name = THREAD_NAME.c_str();
        attr.stack_size = STACK_SIZE;
        attr.priority = m_priority;
        // SetStackMem(): the application's stack
        if (m_stackMem != nullptr) {
            attr.stack_mem = m_stackMem;
            attr.stack_size = m_stackMemSize;
        }
        // Read by Process() as the thread starts, so set before it exists
        m_userStack = (m_stackMem != nullptr);
        m_threadParked.store(false);
        // The cores set by SetCoreAffinity()
#if defined(osThreadProcessor)
        attr.affinity_mask = m_coreMask;
#else
        DMQ_ASSERT_TRUE(m_coreMask == 0 || (m_coreMask & 1u) != 0);
#endif

        // If the kernel is running, CreateThread() waits for the start handler.
        // Before osKernelStart() it cannot block; the start handler then runs
        // when the kernel starts, still before any message is processed.
        m_startSync = KernelRunning();
        if (m_startSync && m_startSem == NULL) {
            m_startSem = osSemaphoreNew(1, 0, NULL);
            if (m_startSem == NULL) {
                // Undo the queue created above, as for a failed thread create
                DMQ_LOG_ERR("Thread", "\'%s\' failed to create its start semaphore", THREAD_NAME.c_str());
                DisarmWatchdog();
                m_queue.Destroy();
                m_startGate.OnCreateFailed();
                return false;
            }
        }

        m_thread = osThreadNew(CmsisRtos2Thread::Process, this, &attr);
        if (m_thread == NULL) {
            // Undo the above, so the Thread is as before and ExitThread() has
            // nothing to do (the gate is still closed: nothing was posted)
            DMQ_LOG_ERR("Thread", "failed to create thread \'%s\' (out of memory?)", THREAD_NAME.c_str());
            DisarmWatchdog();
            m_queue.Destroy();
            m_startGate.OnCreateFailed();
            return false;
        }

        // Posts are accepted from here on: before the start handler (it runs
        // once START_FLAG is set below, or when the kernel starts), which may
        // post to this thread
        m_gate.Open();
        // SetThreadPriority() may change the thread's priority from here on
        m_priorityGate.Open();
        // The stack the kernel actually gave the thread, which the free-stack
        // readings are relative to (Zephyr's layer may give more than asked)
        const uint32_t actualSize = osThreadGetStackSize(m_thread.load());
        m_stackSize.store(actualSize != 0 ? actualSize : attr.stack_size);
        m_stackWatermark.Start();   // GetStackFreeMin() may query the thread now

        if (m_startSync) {
            // m_thread is now stored: let Run() proceed to the start handler (see
            // Run()), then wait for it to complete.
            osThreadFlagsSet(m_thread, START_FLAG);
            // Bounded: a start handler that never returns faults, naming the thread
            AcquireBounded(m_startSem, THREAD_NAME.c_str(), dmq::HangWait::START, nullptr);
        }

        if (watchdogMs != 0)
        {
            // Before osKernelStart() no other thread runs, and a mutex can't be
            // waited on (Keil RTX5 refuses osMutexAcquire() then): no lock
            std::optional<dmq::LockGuard<dmq::RecursiveMutex>> lock;
            if (m_startSync)
                lock.emplace(GetWatchdogLock());

            // Add to watchdog registry if not already present
            bool found = false;
            CmsisRtos2Thread* p = GetWatchdogHead();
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
// SetThreadPriority
//----------------------------------------------------------------------------
bool CmsisRtos2Thread::SetThreadPriority(osPriority_t priority)
{
    // Checked here, not only by the kernel: before CreateThread() a bad value
    // would be stored and fault there instead. osPriorityIdle is the kernel's
    // idle thread's, osPriorityISR its deferred-interrupt thread's.
    if (priority < osPriorityLow || priority > osPriorityRealtime7) {
        DMQ_LOG_WRN("CmsisRtos2Thread", "%s: priority %d out of range %d-%d",
            THREAD_NAME.c_str(), static_cast<int>(priority), static_cast<int>(osPriorityLow),
            static_cast<int>(osPriorityRealtime7));
        return false;
    }
    // If the thread is running, update it live, inside the priority gate:
    // ExitThread() closes it and waits for this before the thread can end.
    // m_priority changes only once the kernel accepts the value:
    // GetThreadPriority() and a later CreateThread() must not see a rejected one.
    if (m_priorityGate.Enter()) {
        const osStatus_t status = osThreadSetPriority(m_thread.load(), priority);
        m_priorityGate.Leave();
        if (status != osOK) {
            DMQ_LOG_WRN("CmsisRtos2Thread", "%s: priority %d rejected (osStatus %d)",
                THREAD_NAME.c_str(), static_cast<int>(priority), static_cast<int>(status));
            return false;
        }
    }
    m_priority = priority;
    return true;
}

//----------------------------------------------------------------------------
// SetPriority
//----------------------------------------------------------------------------
bool CmsisRtos2Thread::SetPriority(ThreadPriority band, int step)
{
    // The named levels, so a step moves through osPriorityNormal1..7 and the
    // like. osPriorityIdle is the kernel's idle thread's.
    static constexpr detail::PriorityBands BANDS = {
        { osPriorityLow, osPriorityLow4, osPriorityBelowNormal, osPriorityNormal,
          osPriorityAboveNormal, osPriorityHigh, osPriorityRealtime },
        osPriorityLow, osPriorityRealtime7 };
    return SetThreadPriority(static_cast<osPriority_t>(detail::PriorityToNative(BANDS, band, step)));
}

//----------------------------------------------------------------------------
// GetThreadPriority
//----------------------------------------------------------------------------
osPriority_t CmsisRtos2Thread::GetThreadPriority()
{
    return m_priority;
}

//----------------------------------------------------------------------------
// ExitThread
//----------------------------------------------------------------------------
void CmsisRtos2Thread::ExitThread(ExitPolicy policy)
{
    // It blocks (the exit message, the wait for the thread): never from an ISR
    DMQ_ASSERT_TRUE(!detail::IsInsideCmsisRtos2Interrupt());

    if (!m_queue.IsCreated())
    {
        // A thread on an application stack that exited itself earlier:
        // terminate it now, so its stack is free when this returns, as after
        // any other ExitThread(). Not from that thread.
        if (m_parkedThread != NULL && m_parkedThread != osThreadGetId()) {
            ReapUserStackThread(m_parkedThread);
            m_parkedThread = NULL;
        }
        return;
    }

    {
        // No new posts: DispatchDelegate() reports NOT_RUNNING from here on
        m_gate.Close();

        // No more priority changes, and none in progress once the thread can
        // end (SetThreadPriority() never blocks, so this is short)
        m_priorityGate.Close();
        m_priorityGate.WaitIdle([] { osDelay(1); }, DMQ_HANG_SITE(THREAD_NAME.c_str()));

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
        // blocked here, inside ExitThread(). A blocking osMessageQueuePut()
        // would deadlock forever if the queue happened to be full. No message
        // needs to be queued in that case: Run()'s dispatch loop already
        // checks m_selfExitPtr immediately after the current callback invoke
        // returns, and unwinds without touching 'this' again.
        if (osThreadGetId() == m_thread) {
            if (m_selfExitPtr) { *m_selfExitPtr = true; m_selfExitPtr = nullptr; }
            m_startGate.Leave();     // exited from its start handler: never reaches the gate
            // The thread exits once Run() returns: no queries of it after this
            FinishStackWatermark();
            // On an application stack it parks instead; terminated later from another thread
            if (m_userStack)
                m_parkedThread = m_thread;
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

            // Wait for thread to process the exit message and signal completion.
            // Bounded: a handler that never returns faults naming the thread; a
            // finished message (ExitPolicy::DRAIN) restarts the limit.
            if (m_exitSem != NULL)
                AcquireBounded(m_exitSem, THREAD_NAME.c_str(), dmq::HangWait::EXIT_SIGNAL, &m_progress);

            // On an application stack the thread doesn't end itself: terminate
            // it here, so the stack is free when this returns
            if (m_userStack)
                ReapUserStackThread(m_thread);
        }

        // The thread has finished (or, on a self-exit, is in its last handler):
        // stop watchdog checks. Not earlier, so a thread that hangs while
        // ExitThread() waits for it is still reported.
        DisarmWatchdog();

        // A post that got in before the gate closed may still be inside its
        // send: drain, wait for it, drain again, so nothing is sent to the queue once it's deleted
        // (see DispatchGate::DrainIdle())
        ReportDiscarded(m_discardedAtExit + m_gate.DrainIdle(m_queue, [] { osDelay(1); }, DMQ_HANG_SITE(THREAD_NAME.c_str())),
            THREAD_NAME.c_str());
        m_discardedAtExit = 0;
        m_queue.Destroy();

        // Last, as FreeRTOSThread does: a thread polling GetThreadId() for a
        // self-exit to finish must not see NULL while the queue is still being
        // torn down (its destructor's ExitThread() would take the other path)
        m_thread = NULL;
    }
}

//----------------------------------------------------------------------------
// GetThreadId
//----------------------------------------------------------------------------
osThreadId_t CmsisRtos2Thread::GetThreadId()
{
    return m_thread;
}

//----------------------------------------------------------------------------
// GetCurrentThreadId
//----------------------------------------------------------------------------
osThreadId_t CmsisRtos2Thread::GetCurrentThreadId()
{
    return osThreadGetId();
}

//----------------------------------------------------------------------------
// IsCurrentThread
//----------------------------------------------------------------------------
bool CmsisRtos2Thread::IsCurrentThread()
{
    // Never from an interrupt (osThreadGetId() is NULL there, or the thread
    // it interrupted), and never for a thread that isn't running
    if (detail::IsInsideCmsisRtos2Interrupt())
        return false;
    const osThreadId_t thread = m_thread.load();
    return thread != NULL && thread == GetCurrentThreadId();
}

//----------------------------------------------------------------------------
// GetQueueSize
//----------------------------------------------------------------------------
size_t CmsisRtos2Thread::GetQueueSize()
{
    // Inside the gate, so ExitThread() can't delete the queue meanwhile (a
    // monitor may ask at any time). 0 while the thread isn't running.
    if (!m_gate.Enter())
        return 0;
    const size_t depth = m_queue.Size();
    m_gate.Leave();
    return depth;
}

void CmsisRtos2Thread::Sleep(dmq::Duration timeout) {
    dmq::ThisThread::sleep_for(timeout);
}

//----------------------------------------------------------------------------
// DispatchDelegate
//----------------------------------------------------------------------------
bool CmsisRtos2Thread::DispatchDelegate(std::shared_ptr<dmq::DelegateMsg> msg)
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

    // Not created yet, exiting or exited: the queue may be gone. Reported,
    // not logged (a timer or signal can keep posting to a stopped thread).
    if (!m_gate.Enter()) {
        delete threadMsg;
        ReportNotRunning(THREAD_NAME.c_str());
        return false;
    }

    // 2. Send pointer to queue
    uint32_t timeout;
    if (FULL_POLICY == FullPolicy::TIMEOUT)
        timeout = CmsisRtos2ToTicks(m_dispatchTimeout);
    else
        timeout = 0;  // DROP and FAULT: non-blocking

    // URGENT goes to the queue's URGENT lane, drained first (see CmsisRtos2DelegateQueue).
    const bool sent = m_queue.Send(threadMsg, msg->GetPriority() == Priority::URGENT, timeout);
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
        // Failed to send (queue full or timed out)
        delete threadMsg;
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
void CmsisRtos2Thread::Process(void* argument)
{
    CmsisRtos2Thread* thread = static_cast<CmsisRtos2Thread*>(argument);
    if (thread)
    {
        const bool userStack = thread->m_userStack;
        thread->Run();
        if (userStack) {
            // On the application's stack (SetStackMem()): a thread that ended
            // itself could still be on it after ExitThread() returned and the
            // stack was reused. Park instead; ReapUserStackThread() terminates
            // it from another thread. The Thread outlives this: its destructor
            // waits for the flag (and faults if run on this thread).
            thread->m_threadParked.store(true);
            // osDelay() takes a finite tick count: osWaitForever isn't defined
            // for it, and a kernel that rejects it at once would spin here
            for (;;)
                osDelay(0x7FFFFFFFu);
        }
    }

    // Thread terminates automatically when function returns.
    osThreadExit();
}

//----------------------------------------------------------------------------
// DisarmWatchdog
//----------------------------------------------------------------------------
void CmsisRtos2Thread::DisarmWatchdog()
{
    // Under the lock, so a WatchdogCheckAll() in progress never pairs the old
    // heartbeat with a new timeout (a thread created again)
    WithRegistryLock(GetWatchdogLock(), [this] { m_watchdog.Disarm(); });
}

//----------------------------------------------------------------------------
// WatchdogCheckAll
//----------------------------------------------------------------------------
void CmsisRtos2Thread::WatchdogCheckAll()
{
    // Report every expired thread to the watchdog hook under the lock, then
    // fault once after releasing it (WatchdogHandler() logs)
    dmq::os::detail::WatchdogReport report;
    {
        const dmq::LockGuard<dmq::RecursiveMutex> lock(GetWatchdogLock());
        CmsisRtos2Thread* p = GetWatchdogHead();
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
CmsisRtos2Thread*& CmsisRtos2Thread::GetWatchdogHead()
{
    static CmsisRtos2Thread* head = nullptr;
    return head;
}

//----------------------------------------------------------------------------
// GetWatchdogLock
//----------------------------------------------------------------------------
dmq::RecursiveMutex& CmsisRtos2Thread::GetWatchdogLock()
{
    static dmq::detail::Immortal<dmq::RecursiveMutex> s_lock;
    return s_lock.Get();
}

void CmsisRtos2Thread::Run()
{
    bool selfExit = false;
    m_selfExitPtr = &selfExit;

    // Exit and idle handlers are copied onto this stack frame so they work on
    // every return path, including a self-exit where 'this' may already be freed.
    // The exit handler gets a full hang limit of its own. On a self-exit with
    // a kernel stack the Thread may already be freed: no progress then
    // (nothing waits for that thread). An application stack parks and is
    // reaped, so it may.
    ThreadExitGuard exitGuard(m_exitHandler, &m_progress, m_userStack ? nullptr : &selfExit);
    ThreadIdleTimer idle(m_idleHandler, m_idleInterval);

    // osThreadNew() returns m_thread only after this thread may already be
    // running; wait for CreateThread() so the start handler can use it.
    const bool startSync = m_startSync;
    if (startSync) {
        // An error result has osFlagsError set; anything but a timeout is
        // misuse. Bounded (HangWait::START_HANDSHAKE): CreateThread() sets the
        // flag right after storing m_thread.
        dmq::detail::HangDeadline deadline;
        for (;;) {
            const uint32_t flags = osThreadFlagsWait(START_FLAG, osFlagsWaitAny, HangStepTicks());
            if ((flags & osFlagsError) == 0)
                break;
            DMQ_ASSERT_TRUE(flags == osFlagsErrorTimeout);
            if (deadline.Expired())
                DMQ_HUNG_WAIT(THREAD_NAME.c_str(), dmq::HangWait::START_HANDSHAKE);
        }
    }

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

    if (startSync)
        osSemaphoreRelease(m_startSem);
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
        const uint32_t waitOption = (wait < std::chrono::microseconds::zero())
            ? osWaitForever : CmsisRtos2ToTicks(wait);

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
    }

    // Run the exit handler before signalling ExitThread(), so it returns only after it
    currentScope.reset();
    m_watchdog.Beat();   // the exit handler gets the full timeout
    exitGuard.Fire();

    // Before signalling: Process() ends the thread (osThreadExit(), and the
    // kernel may free its control block and stack) once Run() returns
    FinishStackWatermark();

    // Clear before signalling: once ExitThread() returns, 'this' may be destroyed
    m_selfExitPtr = nullptr;
    // Signal ExitThread() that we are done
    if (m_exitSem) {
        osSemaphoreRelease(m_exitSem);
    }
}

//----------------------------------------------------------------------------
// Stack high-water mark
//----------------------------------------------------------------------------
uint32_t CmsisRtos2Thread::MeasureStackFree(osThreadId_t thread)
{
    // 0: no watermarking in this kernel, or an error (never a real reading of
    // a thread that is still running)
    const uint32_t space = osThreadGetStackSpace(thread);
    return space != 0 ? space : dmq::STACK_UNKNOWN;
}

void CmsisRtos2Thread::FinishStackWatermark()
{
    if (m_stackWatermark.IsLive())
        m_stackWatermark.Finish(MeasureStackFree(osThreadGetId()), [] { osDelay(1); }, DMQ_HANG_SITE(THREAD_NAME.c_str()));
}

uint32_t CmsisRtos2Thread::GetStackFreeMin()
{
    return m_stackWatermark.Get([this] { return MeasureStackFree(m_thread); });
}

#if defined(DMQ_DATABUS_TOOLS)
//----------------------------------------------------------------------------
// SnapshotStats
//----------------------------------------------------------------------------
CmsisRtos2Thread::ThreadStats CmsisRtos2Thread::SnapshotStats()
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

    StatUnlock(m_statMutex, statLocked);
    return stats;
}
#endif

} // namespace dmq::os

#endif // DMQ_THREAD_CMSIS_RTOS2
