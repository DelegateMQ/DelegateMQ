// Compiles to nothing unless DMQ_THREAD_FREERTOS is selected, so every DelegateMQ source
// file can be added to a build (see src/DelegateMQ.cpp).
#include "delegate-mq/delegate/DelegateSelect.h"
#if defined(DMQ_THREAD_FREERTOS)

#include "delegate-mq/DelegateMQ.h"
#include "FreeRTOSThread.h"
#include "FreeRTOSTicks.h"
#include "delegate-mq/port/os/common/ThreadMsg.h"
#include "delegate-mq/port/os/common/ThreadHooks.h"
#include "delegate-mq/extras/util/Fault.h"
#include "delegate-mq/port/os/common/HangGuard.h"
#include <cstdio>
#include <limits>
#include <stdexcept>

namespace dmq::os {

using namespace dmq;
using namespace dmq::util;

// Kernel functions the port calls on every build. FreeRTOS compiles them only
// when FreeRTOSConfig.h asks, so say which setting is missing here rather than
// fail to link.
#if !((defined(INCLUDE_xTaskGetSchedulerState) && (INCLUDE_xTaskGetSchedulerState == 1)) || \
      (defined(configUSE_TIMERS) && (configUSE_TIMERS == 1)))
#error "DelegateMQ FreeRTOS port: set INCLUDE_xTaskGetSchedulerState to 1 in FreeRTOSConfig.h (xTaskGetSchedulerState())"
#endif
#if !defined(INCLUDE_vTaskDelete) || (INCLUDE_vTaskDelete != 1)
#error "DelegateMQ FreeRTOS port: set INCLUDE_vTaskDelete to 1 in FreeRTOSConfig.h (a Thread's task is deleted when it exits)"
#endif

// One step of a bounded wait (HangGuard.h), in ticks: at most HANG_WAIT_STEP,
// below portMAX_DELAY, so a 16-bit tick holds it
static TickType_t HangStepTicks()
{
    return FreeRTOSToTicks(dmq::detail::HangStep());
}

// Takes a semaphore, bounded: faults (what, naming the thread) after
// dmq::HANG_TIMEOUT without the semaphore or, with progress, without the
// thread finishing a message
static void TakeBounded(SemaphoreHandle_t sem, const char* name, dmq::HangWait what,
                        const std::atomic<uint32_t>* progress)
{
    auto now = [progress]() { return progress ? progress->load() : 0u; };
    dmq::detail::HangDeadline deadline(now());
    while (xSemaphoreTake(sem, HangStepTicks()) != pdTRUE) {
        if (deadline.Expired(now()))
            DMQ_HUNG_WAIT(name, what);
    }
}

//----------------------------------------------------------------------------
// Thread Constructor
//----------------------------------------------------------------------------
FreeRTOSThread::FreeRTOSThread(const char* threadName, size_t maxQueueSize, FullPolicy fullPolicy, dmq::Duration dispatchTimeout, const char* cpuName)
    : THREAD_NAME(threadName)
    , CPU_NAME(cpuName)
    , FULL_POLICY(fullPolicy)
    , m_dispatchTimeout(dispatchTimeout)
    , m_exit(false)
{
    m_queueSize = (maxQueueSize == 0) ? DEFAULT_QUEUE_SIZE : maxQueueSize;
    if constexpr (dmq::FREERTOS_THREAD_PRIORITY >= 0) {
        // DMQ_FREERTOS_THREAD_PRIORITY; checked against configMAX_PRIORITIES in CreateThread()
        m_priority = dmq::FREERTOS_THREAD_PRIORITY;
    } else {
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable: 6326)
#endif
        m_priority = configMAX_PRIORITIES > 2 ? configMAX_PRIORITIES - 2 : tskIDLE_PRIORITY + 1;
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
    }
}

//----------------------------------------------------------------------------
// Destructor
//----------------------------------------------------------------------------
FreeRTOSThread::~FreeRTOSThread()
{
    // First: ThreadMonitor (DMQ_DATABUS_TOOLS) stops polling this thread
    NotifyThreadDestroyed(this);

    ExitThread();

    // A static task that exited itself still runs on m_tcb and its stack
    // until it parks: wait for that, then delete it. Deleting this Thread from
    // its own callback can't: the task would park on freed memory.
    if (m_parkedTask != nullptr) {
        DMQ_ASSERT_TRUE(m_parkedTask != xTaskGetCurrentTaskHandle());
        ReapStaticTask(m_parkedTask);
        m_parkedTask = nullptr;
    }

    {
        const dmq::LockGuard<dmq::RecursiveMutex> lock(GetWatchdogLock());
        FreeRTOSThread** pp = &GetWatchdogHead();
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

    if (m_exitSem) {
        vSemaphoreDelete(m_exitSem);
        m_exitSem = nullptr;
    }

    if (m_startSem) {
        vSemaphoreDelete(m_startSem);
        m_startSem = nullptr;
    }
}

//----------------------------------------------------------------------------
// SetStackMem (Static Stack Configuration)
//----------------------------------------------------------------------------
void FreeRTOSThread::SetStackMem(StackType_t* stackBuffer, uint32_t stackSizeInWords)
{
    DMQ_ASSERT_TRUE(!IsThreadCreated());
    DMQ_ASSERT_TRUE(stackBuffer == nullptr || stackSizeInWords > 0);
#if (configSUPPORT_STATIC_ALLOCATION != 1)
    // A static stack needs xTaskCreateStatic(): set
    // configSUPPORT_STATIC_ALLOCATION to 1 in FreeRTOSConfig.h
    DMQ_ASSERT_TRUE(stackBuffer == nullptr);
#elif (defined(ESP_PLATFORM) || (defined(configNUMBER_OF_CORES) && (configNUMBER_OF_CORES > 1))) && \
      (!defined(INCLUDE_eTaskGetState) || (INCLUDE_eTaskGetState != 1))
    // SMP: ReapStaticTask() needs eTaskGetState() to wait until the parked
    // task is off the other core before deleting it. Set
    // INCLUDE_eTaskGetState to 1 in FreeRTOSConfig.h (a fault here, not an
    // #error, so SMP builds that use no static stack still compile)
    DMQ_ASSERT_TRUE(stackBuffer == nullptr);
#endif
    // A static task that exited itself may still be parked on the current
    // stack: delete it before the application can reuse or free that stack
    if (m_parkedTask != nullptr) {
        DMQ_ASSERT_TRUE(m_parkedTask != xTaskGetCurrentTaskHandle());
        ReapStaticTask(m_parkedTask);
        m_parkedTask = nullptr;
    }
    m_stackBuffer = stackBuffer;
    m_stackSize = (stackBuffer != nullptr) ? stackSizeInWords : dmq::FREERTOS_STACK_WORDS;
}

//----------------------------------------------------------------------------
// SetQueueMem (Static Queue Configuration)
//----------------------------------------------------------------------------
void FreeRTOSThread::SetQueueMem(uint8_t* queueBuffer, size_t bytes)
{
    DMQ_ASSERT_TRUE(!IsThreadCreated());
    // Checked against the queue size here too, not only in CreateThread(),
    // so a wrong size faults where it was given
    DMQ_ASSERT_TRUE(queueBuffer == nullptr || bytes >= QueueMemSize(m_queueSize));
    m_queue.SetStorage(queueBuffer, bytes);
}

//----------------------------------------------------------------------------
// CreateBinarySem
//----------------------------------------------------------------------------
SemaphoreHandle_t FreeRTOSThread::CreateBinarySem(StaticSemaphore_t* storage)
{
#if (configSUPPORT_STATIC_ALLOCATION == 1)
    return xSemaphoreCreateBinaryStatic(storage);
#else
    (void)storage;
    return xSemaphoreCreateBinary();
#endif
}

//----------------------------------------------------------------------------
// ReapStaticTask
//----------------------------------------------------------------------------
void FreeRTOSThread::ReapStaticTask(TaskHandle_t task)
{
    // Process() sets m_taskParked as the task's last access to this object,
    // then blocks for good. Not deleted before: the task may still be running
    // its exit handler, or on its way out of Run().
    // Bounded (HangWait::EXIT_REAP). After a self-exit the task may still be
    // in its exit handler, which advanced m_progress as it started: the handler
    // gets a full limit of its own, the rest of the task's exit is short.
    dmq::detail::HangDeadline deadline(m_progress.load());
    while (!m_taskParked.load()) {
        if (deadline.Expired(m_progress.load()))
            DMQ_HUNG_WAIT(THREAD_NAME.c_str(), dmq::HangWait::EXIT_REAP);
        vTaskDelay(1);
    }
#if (defined(ESP_PLATFORM) || (defined(configNUMBER_OF_CORES) && (configNUMBER_OF_CORES > 1))) && (INCLUDE_eTaskGetState == 1)
    // Another core may still be running it between the flag and its block.
    // vTaskDelete() of a task running on another core would leave its control
    // block (m_tcb) on the kernel's termination list until the idle task runs.
    while (eTaskGetState(task) != eBlocked && eTaskGetState(task) != eSuspended) {
        if (deadline.Expired(m_progress.load()))
            DMQ_HUNG_WAIT(THREAD_NAME.c_str(), dmq::HangWait::EXIT_REAP);
        vTaskDelay(1);
    }
#endif
    // Not running: deleted at once. A static task's control block and stack
    // are the application's, so the kernel frees nothing.
    vTaskDelete(task);
}

//----------------------------------------------------------------------------
// CreateThread
//----------------------------------------------------------------------------
bool FreeRTOSThread::CreateThread(std::optional<dmq::Duration> watchdogTimeout)
{
    if (IsThreadCreated())
        return true;

    // A static task that exited itself: delete it before m_tcb and its stack
    // are used again. Not from that task itself (a callback that exited its
    // thread and creates it again).
    if (m_parkedTask != nullptr) {
        DMQ_ASSERT_TRUE(m_parkedTask != xTaskGetCurrentTaskHandle());
        ReapStaticTask(m_parkedTask);
        m_parkedTask = nullptr;
    }

    // Reset from a previous ExitThread(), so the thread can be created again
    m_exit.store(false);
    // Held from creation, so the watchdog never sees a gated thread as hung
    // before it reaches the gate (e.g. created before the scheduler runs)
    m_startGate.OnCreate();
    m_discard.store(false);
    m_discardedAtExit = 0;

    // 1. Create Synchronization Semaphore (Critical for cleanup)
    if (!m_exitSem) {
#if (configSUPPORT_STATIC_ALLOCATION == 1)
        m_exitSem = CreateBinarySem(&m_exitSemBuf);
#else
        m_exitSem = CreateBinarySem(nullptr);
#endif
        if (!m_exitSem) {
            DMQ_LOG_ERR("Thread", "\'%s\' failed to create its exit semaphore", THREAD_NAME.c_str());
            m_startGate.OnCreateFailed();
            return false;
        }
    }

    // 2. Create the Queue NOW (Synchronously)
    // We must do this BEFORE creating the task so it's ready for immediate use.
    if (!m_queue.IsCreated()) {
        if (!m_queue.Create(m_queueSize)) {
            DMQ_LOG_ERR("Thread", "\'%s\' failed to create its queue", THREAD_NAME.c_str());
            m_startGate.OnCreateFailed();
            return false;
        }
    }

    // Faults on a bad timeout (negative, too long, or under DIVISOR + 2 ticks)
    const uint32_t watchdogMs = detail::WatchdogTimeoutMs(watchdogTimeout,
        std::chrono::microseconds((1000000u + configTICK_RATE_HZ - 1u) / configTICK_RATE_HZ));
    {
        const dmq::LockGuard<dmq::RecursiveMutex> lock(GetWatchdogLock());
        // Set before the task exists; watched once its loop starts
        m_watchdog.Arm(watchdogMs);
    }

    if (watchdogMs != 0)
    {
        const dmq::LockGuard<dmq::RecursiveMutex> lock(GetWatchdogLock());

        // Add to watchdog registry if not already present
        bool found = false;
        FreeRTOSThread* p = GetWatchdogHead();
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

    // If the scheduler is running, CreateThread() waits for the start handler.
    // Before vTaskStartScheduler() it cannot block; the start handler then runs
    // when the scheduler starts, still before any message is processed.
    m_startSync = (xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED);
    if (m_startSync && !m_startSem) {
#if (configSUPPORT_STATIC_ALLOCATION == 1)
        m_startSem = CreateBinarySem(&m_startSemBuf);
#else
        m_startSem = CreateBinarySem(nullptr);
#endif
        if (!m_startSem) {
            // Undo the queue and watchdog setup above, as for a failed task create
            DMQ_LOG_ERR("Thread", "\'%s\' failed to create its start semaphore", THREAD_NAME.c_str());
            DisarmWatchdog();
            m_queue.Destroy();
            m_startGate.OnCreateFailed();
            return false;
        }
    }

    // Read by Process() as the task starts, so set before it exists
    m_staticTask = (m_stackBuffer != nullptr);
    m_taskParked.store(false);
#if (configSUPPORT_DYNAMIC_ALLOCATION != 1)
    // No FreeRTOS heap (configSUPPORT_DYNAMIC_ALLOCATION == 0): the task
    // needs a static stack, SetStackMem()
    DMQ_ASSERT_TRUE(m_staticTask);
#endif

    // 3. Create Task, on the cores set by SetCoreAffinity()
#if defined(ESP_PLATFORM)
    // ESP-IDF pins to one core or allows any (tskNO_AFFINITY)
    const uint32_t allCores = (1u << portNUM_PROCESSORS) - 1;
    BaseType_t coreId = tskNO_AFFINITY;
    if (m_coreMask != 0 && (m_coreMask & allCores) != allCores) {
        DMQ_ASSERT_TRUE((m_coreMask & ~allCores) == 0 && (m_coreMask & (m_coreMask - 1)) == 0);
        coreId = 0;
        while (!(m_coreMask & (1u << coreId)))
            coreId++;
    }
#elif defined(configNUMBER_OF_CORES) && (configNUMBER_OF_CORES > 1) && defined(configUSE_CORE_AFFINITY) && (configUSE_CORE_AFFINITY == 1)
    // Only cores that exist: a mask naming none of them would leave a task
    // that never runs, and CreateThread() waiting for it forever
    const uint32_t allCores = (configNUMBER_OF_CORES >= 32) ? 0xFFFFFFFFu : ((1u << configNUMBER_OF_CORES) - 1u);
    DMQ_ASSERT_TRUE((m_coreMask & ~allCores) == 0);
    const UBaseType_t affinity = (m_coreMask == 0) ? tskNO_AFFINITY : static_cast<UBaseType_t>(m_coreMask);
#elif defined(configNUMBER_OF_CORES) && (configNUMBER_OF_CORES > 1)
    // SMP without configUSE_CORE_AFFINITY: every task may run on any core, so
    // a mask can't be honored. Set configUSE_CORE_AFFINITY to 1 to use one.
    DMQ_ASSERT_TRUE(m_coreMask == 0);
#else
    // One core: only a mask that includes it
    DMQ_ASSERT_TRUE(m_coreMask == 0 || (m_coreMask & 1u) != 0);
#endif
    DMQ_ASSERT_TRUE(m_priority >= 0 && m_priority < configMAX_PRIORITIES);
    const UBaseType_t priority = static_cast<UBaseType_t>(m_priority);

    // FreeRTOS 10+ defines configSTACK_DEPTH_TYPE (uint16_t by default; also
    // used by xTaskCreateStatic() in FreeRTOS 11+). FreeRTOS 8/9 used uint16_t.
#if defined(configSTACK_DEPTH_TYPE)
    using StackDepthType = configSTACK_DEPTH_TYPE;
#else
    using StackDepthType = uint16_t;
#endif
    DMQ_ASSERT_TRUE(m_stackSize <= std::numeric_limits<StackDepthType>::max());
    const StackDepthType stackDepth = static_cast<StackDepthType>(m_stackSize);

#if (configSUPPORT_STATIC_ALLOCATION == 1)
    if (m_stackBuffer != nullptr)
    {
        // --- STATIC ALLOCATION ---
#if defined(ESP_PLATFORM)
        m_thread = xTaskCreateStaticPinnedToCore(
            &FreeRTOSThread::Process, THREAD_NAME.c_str(), stackDepth,
            this, priority, m_stackBuffer, &m_tcb, coreId);
#elif defined(configNUMBER_OF_CORES) && (configNUMBER_OF_CORES > 1) && defined(configUSE_CORE_AFFINITY) && (configUSE_CORE_AFFINITY == 1)
        m_thread = xTaskCreateStaticAffinitySet(
            &FreeRTOSThread::Process, THREAD_NAME.c_str(), stackDepth,
            this, priority, m_stackBuffer, &m_tcb, affinity);
#else
        m_thread = xTaskCreateStatic(
            &FreeRTOSThread::Process,
            THREAD_NAME.c_str(),
            stackDepth,
            this,
            priority,
            m_stackBuffer,
            &m_tcb
        );
#endif
    }
    else
#endif  // configSUPPORT_STATIC_ALLOCATION; otherwise SetStackMem() faults, so always heap
#if (configSUPPORT_DYNAMIC_ALLOCATION == 1)
    {
        // --- DYNAMIC ALLOCATION (Heap) ---
        // Into a local: m_thread is atomic. Stored below, before Run() can use it
        // (with the scheduler running, Run() waits for CreateThread()'s notify).
        TaskHandle_t created = nullptr;
        // m_stackSize is the DMQ_FREERTOS_STACK_WORDS default here: SetStackMem()
        // changes it only together with a static buffer (the branch above).
#if defined(ESP_PLATFORM)
        BaseType_t xReturn = xTaskCreatePinnedToCore(
            &FreeRTOSThread::Process, THREAD_NAME.c_str(), stackDepth,
            this, priority, &created, coreId);
#elif defined(configNUMBER_OF_CORES) && (configNUMBER_OF_CORES > 1) && defined(configUSE_CORE_AFFINITY) && (configUSE_CORE_AFFINITY == 1)
        BaseType_t xReturn = xTaskCreateAffinitySet(
            &FreeRTOSThread::Process, THREAD_NAME.c_str(), stackDepth,
            this, priority, affinity, &created);
#else
        BaseType_t xReturn = xTaskCreate(
            &FreeRTOSThread::Process,
            THREAD_NAME.c_str(),
            stackDepth,
            this,
            priority,
            &created);
#endif

        if (xReturn != pdPASS) {
            DMQ_LOG_ERR("Thread", "failed to create task \'%s\' (out of memory?)", THREAD_NAME.c_str());
            DisarmWatchdog();     // no task to refresh the heartbeat
            // No task: delete the queue too, so the Thread is as before (the
            // gate is still closed, so nothing was posted to it). Left alive,
            // ExitThread() would send to it and wait forever for a task.
            m_queue.Destroy();
            m_startGate.OnCreateFailed();
            return false;
        }
        m_thread = created;
    }
#else
    {
        // Unreachable: CreateThread() faulted above without a static stack
    }
#endif

    DMQ_ASSERT_TRUE(m_thread != nullptr);
    m_stackWatermark.Start();   // GetStackFreeMin() may query the task now

    // Posts are accepted from here on: before the start handler, which may post
    // to this thread
    m_gate.Open();
    // SetThreadPriority() may change the task's priority from here on
    m_priorityGate.Open();

    if (m_startSync) {
        // m_thread is now stored: let Run() proceed to the start handler (see Run()),
        // then wait for it to complete.
        xTaskNotifyGive(m_thread);
        // Bounded: a start handler that never returns faults, naming the thread
        TakeBounded(m_startSem, THREAD_NAME.c_str(), dmq::HangWait::START, nullptr);
    }
    return true;
}

//----------------------------------------------------------------------------
// ExitThread
//----------------------------------------------------------------------------
void FreeRTOSThread::ExitThread(ExitPolicy policy)
{
    // It blocks (the exit message, the wait for the task): never from an ISR
    DMQ_ASSERT_TRUE(detail::IsInsideFreeRTOSInterrupt() == pdFALSE);

    if (!m_queue.IsCreated()) {
        // A static task that exited itself earlier: delete it now, so its
        // stack and control block are free when this returns, as after any
        // other ExitThread(). Not from that task (a later callback of its own
        // can't be running: it has left Run()).
        if (m_parkedTask != nullptr && m_parkedTask != xTaskGetCurrentTaskHandle()) {
            ReapStaticTask(m_parkedTask);
            m_parkedTask = nullptr;
        }
        return;
    }

    {
        // No new posts: DispatchDelegate() reports NOT_RUNNING from here on
        m_gate.Close();

        // No more priority changes to the task, and none still in progress
        // once the task can end (SetThreadPriority() never blocks, so this is short)
        m_priorityGate.Close();
        m_priorityGate.WaitIdle([] { vTaskDelay(1); }, DMQ_HANG_SITE(THREAD_NAME.c_str()));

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
        // blocked here, inside ExitThread(). A blocking Send() would
        // deadlock forever if the queue happened to be full. No message needs
        // to be queued in that case: Run()'s dispatch loop already checks
        // m_selfExitPtr immediately after the current callback invoke
        // returns, and unwinds without touching 'this' again.
        if (xTaskGetCurrentTaskHandle() == m_thread) {
            if (m_selfExitPtr) { *m_selfExitPtr = true; m_selfExitPtr = nullptr; }
            m_startGate.Leave();     // exited from its start handler: never reaches the gate
            // The task deletes itself once Run() returns: no queries of it after this
            FinishStackWatermark();
            // A static task parks instead; deleted later from another task
            if (m_staticTask)
                m_parkedTask = m_thread;
        } else {
            ThreadMsg* msg = new (std::nothrow) ThreadMsg(ThreadMsg::EXIT_THREAD);
            if (!msg)
                BAD_ALLOC();   // never skip the exit message: ExitThread() would wait forever

            if (msg) {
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

            if (m_exitSem) {
                // Returning early would delete a task still running. Bounded: a
                // handler that never returns faults naming the thread; a
                // finished message (ExitPolicy::DRAIN) restarts the limit.
                TakeBounded(m_exitSem, THREAD_NAME.c_str(), dmq::HangWait::EXIT_SIGNAL, &m_progress);
            }

            // A static task doesn't delete itself (it runs on m_tcb): delete
            // it here, so m_tcb and the stack are free when this returns
            if (m_staticTask)
                ReapStaticTask(m_thread);
        }

        // The thread has finished (or, on a self-exit, is in its last handler):
        // stop watchdog checks. Not earlier, so a thread that hangs while
        // ExitThread() waits for it is still reported.
        DisarmWatchdog();

        // A post that got in before the gate closed may still be inside its
        // send: drain, wait for it, drain again, so nothing is sent to the queue once it's deleted
        // (see DispatchGate::DrainIdle())
        ReportDiscarded(m_discardedAtExit + m_gate.DrainIdle(m_queue, [] { vTaskDelay(1); }, DMQ_HANG_SITE(THREAD_NAME.c_str())),
            THREAD_NAME.c_str());
        m_discardedAtExit = 0;
        m_queue.Destroy();
        m_thread = nullptr;
    }
}

//----------------------------------------------------------------------------
// Getters / Setters
//----------------------------------------------------------------------------
TaskHandle_t FreeRTOSThread::GetThreadId() { return m_thread; }
TaskHandle_t FreeRTOSThread::GetCurrentThreadId() { return xTaskGetCurrentTaskHandle(); }
bool FreeRTOSThread::IsCurrentThread()
{
    // Never from an interrupt (the current task there is the one it
    // interrupted), and never for a thread that isn't running: before the
    // scheduler starts the "current task" may be null too, or another task
    if (detail::IsInsideFreeRTOSInterrupt() != pdFALSE)
        return false;
    const TaskHandle_t task = m_thread.load();
    return task != nullptr && task == GetCurrentThreadId();
}

//----------------------------------------------------------------------------
// GetQueueSize
//----------------------------------------------------------------------------
size_t FreeRTOSThread::GetQueueSize()
{
    // Inside the gate, so ExitThread() can't delete the queue meanwhile (a
    // monitor may ask at any time). 0 while the thread isn't running.
    if (!m_gate.Enter())
        return 0;
    const size_t depth = m_queue.Size();
    m_gate.Leave();
    return depth;
}

void FreeRTOSThread::Sleep(dmq::Duration timeout) {
    dmq::ThisThread::sleep_for(timeout);
}

bool FreeRTOSThread::SetThreadPriority(int priority) {
    if (priority < 0 || priority >= static_cast<int>(configMAX_PRIORITIES)) {
        DMQ_LOG_WRN("FreeRTOSThread", "%s: priority %d out of range 0-%d",
            THREAD_NAME.c_str(), priority, static_cast<int>(configMAX_PRIORITIES) - 1);
        return false;
    }
    // The running task too, inside the priority gate: ExitThread() closes it
    // and waits for this before the task can end, so the handle stays valid
    if (m_priorityGate.Enter()) {
#if defined(INCLUDE_vTaskPrioritySet) && (INCLUDE_vTaskPrioritySet == 1)
        vTaskPrioritySet(m_thread.load(), static_cast<UBaseType_t>(priority));
#else
        // A running task's priority can't change: set INCLUDE_vTaskPrioritySet
        // to 1 in FreeRTOSConfig.h (before CreateThread() needs nothing)
        DMQ_ASSERT();
#endif
        m_priorityGate.Leave();
    }
    m_priority = priority;
    return true;
}

bool FreeRTOSThread::SetPriority(ThreadPriority band, int step) {
    // IDLE at the idle task's level, TIME_CRITICAL at configMAX_PRIORITIES - 1
    const int most = static_cast<int>(configMAX_PRIORITIES) - 1;
    const auto bands = detail::SpreadPriorityBands(static_cast<int>(tskIDLE_PRIORITY), most / 2, most);
    return SetThreadPriority(detail::PriorityToNative(bands, band, step));
}

//----------------------------------------------------------------------------
// DispatchDelegate
//----------------------------------------------------------------------------
bool FreeRTOSThread::DispatchDelegate(std::shared_ptr<dmq::DelegateMsg> msg)
{
    // Not running: refuse before allocating (checked again, under the gate's
    // lock, once the message exists)
    if (!m_gate.IsOpen()) {
        ReportNotRunning(THREAD_NAME.c_str());
        return false;
    }

    // If using XALLOCATOR explicit operator new required. See xallocator.h.
    ThreadMsg* threadMsg = new (std::nothrow) ThreadMsg(ThreadMsg::DISPATCH_DELEGATE, msg);

    if (threadMsg == nullptr)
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

    // Compute send timeout based on policy.
    TickType_t timeout;
    if (FULL_POLICY == FullPolicy::TIMEOUT)
        timeout = FreeRTOSToTicks(m_dispatchTimeout);   // rounded up, saturated below portMAX_DELAY
    else
        timeout = 0;  // DROP and FAULT: non-blocking

    // URGENT routes to its own lane (drained before NORMAL), preserving
    // FIFO order within each lane -- see FreeRTOSDelegateQueue.h for why this is
    // NOT xQueueSendToFront (that would make URGENT messages LIFO, not FIFO).
    const bool sent = m_queue.Send(threadMsg, msg->GetPriority() == Priority::URGENT, timeout);
    // Read while the queue surely exists (inside the gate)
    const size_t depth = m_queue.Size();
    m_gate.Leave();

    if (!sent) {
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
        delete threadMsg;
        return false;
    }

#if defined(DMQ_DATABUS_TOOLS)
    // Update monitoring stats
    // Locked max, not a compare_exchange loop: no atomic RMW on Cortex-M0
    dmq::detail::LockedMax<FreeRTOSThread>(m_queueDepthMaxWindow, depth);
    dmq::detail::LockedMax<FreeRTOSThread>(m_queueDepthMaxAll, depth);
#endif

    return true;
}

//----------------------------------------------------------------------------
// Process & Run
//----------------------------------------------------------------------------
void FreeRTOSThread::Process(void* instance)
{
    FreeRTOSThread* thread = static_cast<FreeRTOSThread*>(instance);
    DMQ_ASSERT_TRUE(thread != nullptr);
    const bool staticTask = thread->m_staticTask;
    thread->Run();
    if (staticTask) {
        // Its control block (m_tcb) and stack are the application's: a task
        // that deleted itself would stay on them until the idle task cleaned
        // up, so they couldn't safely be reused or freed. Park instead;
        // ReapStaticTask() deletes it from another task. The Thread outlives
        // this: its destructor waits for the flag (and faults if run on this task).
        thread->m_taskParked.store(true);
        for (;;)
            vTaskDelay(portMAX_DELAY);
    }
    vTaskDelete(NULL);
}

//----------------------------------------------------------------------------
// WatchdogCheckAll
//----------------------------------------------------------------------------
void FreeRTOSThread::WatchdogCheckAll()
{
    // Report every expired thread to the watchdog hook under the lock, then
    // fault once after releasing it (WatchdogHandler() logs)
    dmq::os::detail::WatchdogReport report;
    {
        const dmq::LockGuard<dmq::RecursiveMutex> lock(GetWatchdogLock());
        FreeRTOSThread* p = GetWatchdogHead();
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
void FreeRTOSThread::DisarmWatchdog()
{
    // Under the lock, so a WatchdogCheckAll() in progress never pairs the old
    // heartbeat with a new timeout (a thread created again)
    const dmq::LockGuard<dmq::RecursiveMutex> lock(GetWatchdogLock());
    m_watchdog.Disarm();
}

void FreeRTOSThread::Run()
{
    bool selfExit = false;
    m_selfExitPtr = &selfExit;

    // Exit and idle handlers are copied onto this stack frame so they work on
    // every return path, including a self-exit where 'this' may already be freed.
    // The exit handler gets a full hang limit of its own. On a self-exit with
    // a heap stack the Thread may already be freed: no progress then (nothing
    // waits for that task). A static task parks and is reaped, so it may.
    ThreadExitGuard exitGuard(m_exitHandler, &m_progress, m_staticTask ? nullptr : &selfExit);
    ThreadIdleTimer idle(m_idleHandler, m_idleInterval);

    // xTaskCreateStatic() stores m_thread only after this task may already be
    // running; wait for CreateThread() so the start handler can use it.
    const bool startSync = m_startSync;
    // Bounded (HangWait::START_HANDSHAKE): CreateThread() notifies right after
    // storing m_thread
    if (startSync) {
        dmq::detail::HangDeadline deadline;
        while (ulTaskNotifyTake(pdTRUE, HangStepTicks()) == 0) {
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
        xSemaphoreGive(m_startSem);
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
        const TickType_t waitTicks = (wait < std::chrono::microseconds::zero())
            ? portMAX_DELAY : FreeRTOSToTicks(wait);

        msg = m_queue.Receive(waitTicks);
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
                int64_t latNs = std::chrono::duration_cast<std::chrono::nanoseconds>(latency).count();
                
                {
                    const dmq::LockGuard<dmq::RecursiveMutex> lock(m_statsLock);
                    m_latencyTotalWindow += latNs;
                    m_latencyCountWindow += 1;
                    if (latNs > m_latencyMaxWindow) m_latencyMaxWindow = latNs;
                    if (latNs > m_latencyMaxAll) m_latencyMaxAll = latNs;
                    m_dispatchCountAll += 1;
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
                int64_t invokeNs = std::chrono::duration_cast<std::chrono::nanoseconds>(invokeTime).count();
                {
                    const dmq::LockGuard<dmq::RecursiveMutex> lock(m_statsLock);
                    m_invokeTotalWindow += invokeNs;
                    m_invokeCountWindow += 1;
                    if (invokeNs > m_invokeMaxWindow) m_invokeMaxWindow = invokeNs;
                    if (invokeNs > m_invokeMaxAll) m_invokeMaxAll = invokeNs;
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

    // Before signalling: Process() deletes the task (and the kernel may free its
    // control block and stack) once Run() returns
    FinishStackWatermark();

    // Clear before signalling: once ExitThread() returns, 'this' may be destroyed
    m_selfExitPtr = nullptr;
    if (m_exitSem) {
        xSemaphoreGive(m_exitSem);
    }
}

//----------------------------------------------------------------------------
// Stack high-water mark
//----------------------------------------------------------------------------
uint32_t FreeRTOSThread::MeasureStackFree(TaskHandle_t task)
{
#if (INCLUDE_uxTaskGetStackHighWaterMark == 1)
    // Words on mainline FreeRTOS, bytes on ESP-IDF (StackType_t is uint8_t there)
    return static_cast<uint32_t>(uxTaskGetStackHighWaterMark(task)) *
           static_cast<uint32_t>(sizeof(StackType_t));
#else
    (void)task;
    return dmq::STACK_UNKNOWN;
#endif
}

void FreeRTOSThread::FinishStackWatermark()
{
    if (m_stackWatermark.IsLive())
        m_stackWatermark.Finish(MeasureStackFree(nullptr), [] { vTaskDelay(1); }, DMQ_HANG_SITE(THREAD_NAME.c_str()));
}

uint32_t FreeRTOSThread::GetStackFreeMin()
{
    return m_stackWatermark.Get([this] { return MeasureStackFree(m_thread); });
}

#if defined(DMQ_DATABUS_TOOLS)
//----------------------------------------------------------------------------
// SnapshotStats
//----------------------------------------------------------------------------
FreeRTOSThread::ThreadStats FreeRTOSThread::SnapshotStats()
{
    ThreadStats stats;
    stats.cpu_name = CPU_NAME;
    stats.thread_name = THREAD_NAME;
    stats.queue_depth = GetQueueSize();
    stats.queue_depth_max_window = dmq::detail::LockedExchange<FreeRTOSThread>(m_queueDepthMaxWindow, size_t{0});
    stats.queue_depth_max_all = m_queueDepthMaxAll.load();
    stats.queue_size_limit = m_queueSize;
    
    {
        const dmq::LockGuard<dmq::RecursiveMutex> lock(m_statsLock);
        uint32_t count = m_latencyCountWindow;
        m_latencyCountWindow = 0;
        int64_t total = m_latencyTotalWindow;
        m_latencyTotalWindow = 0;

        if (count > 0) {
            stats.latency_avg_ms = static_cast<float>(total) / (static_cast<float>(count) * 1000000.0f);
        } else {
            stats.latency_avg_ms = 0.0f;
        }

        stats.latency_max_window_ms = static_cast<float>(m_latencyMaxWindow) / 1000000.0f;
        m_latencyMaxWindow = 0;
        stats.latency_max_all_ms = static_cast<float>(m_latencyMaxAll) / 1000000.0f;

        uint32_t iCount = m_invokeCountWindow;
        m_invokeCountWindow = 0;
        int64_t iTotal = m_invokeTotalWindow;
        m_invokeTotalWindow = 0;

        if (iCount > 0) {
            stats.invoke_avg_ms = static_cast<float>(iTotal) / (static_cast<float>(iCount) * 1000000.0f);
        } else {
            stats.invoke_avg_ms = 0.0f;
        }

        stats.invoke_max_window_ms = static_cast<float>(m_invokeMaxWindow) / 1000000.0f;
        m_invokeMaxWindow = 0;
        stats.invoke_max_all_ms = static_cast<float>(m_invokeMaxAll) / 1000000.0f;

        stats.dispatch_count = m_dispatchCountAll;
    }

    stats.stack_size = GetStackSize();
    stats.stack_free_min = GetStackFreeMin();
    return stats;
}
#endif

} // namespace dmq::os

// Newlib's malloc/free are not thread-safe by default on bare-metal toolchains
// (arm-none-eabi-gcc): its built-in __malloc_lock/__malloc_unlock call empty
// retarget stubs unless the BSP overrides them. Provide weak FreeRTOS-backed
// defaults so multi-task C++ allocations (std::shared_ptr, STL containers,
// printf) don't corrupt the newlib heap. A BSP or app that defines strong
// __malloc_lock/__malloc_unlock overrides these automatically; define
// DMQ_NO_NEWLIB_MALLOC_LOCK to omit them (e.g. when using newlib
// __retarget_lock_* hooks or a custom SMP heap lock). Skipped on ESP-IDF,
// which ships its own multi-heap lock.
#if defined(_NEWLIB_VERSION) && !defined(ESP_PLATFORM) && !defined(DMQ_NO_NEWLIB_MALLOC_LOCK)
#include <reent.h>

extern "C" __attribute__((weak)) void __malloc_lock(struct _reent* r)
{
    (void)r;
#if (defined(INCLUDE_xTaskGetSchedulerState) && (INCLUDE_xTaskGetSchedulerState == 1)) || \
    (defined(configUSE_TIMERS) && (configUSE_TIMERS == 1))
    if (xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED)
        vTaskSuspendAll();
#elif defined(INCLUDE_xTaskGetCurrentTaskHandle) && (INCLUDE_xTaskGetCurrentTaskHandle == 1)
    if (xTaskGetCurrentTaskHandle() != nullptr)
        vTaskSuspendAll();
#else
    vTaskSuspendAll();
#endif
}

extern "C" __attribute__((weak)) void __malloc_unlock(struct _reent* r)
{
    (void)r;
#if (defined(INCLUDE_xTaskGetSchedulerState) && (INCLUDE_xTaskGetSchedulerState == 1)) || \
    (defined(configUSE_TIMERS) && (configUSE_TIMERS == 1))
    if (xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED)
        (void)xTaskResumeAll();
#elif defined(INCLUDE_xTaskGetCurrentTaskHandle) && (INCLUDE_xTaskGetCurrentTaskHandle == 1)
    if (xTaskGetCurrentTaskHandle() != nullptr)
        (void)xTaskResumeAll();
#else
    (void)xTaskResumeAll();
#endif
}
#endif

#endif // DMQ_THREAD_FREERTOS
