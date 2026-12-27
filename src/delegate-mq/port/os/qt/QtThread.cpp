// Compiles to nothing unless DMQ_THREAD_QT is selected, so every DelegateMQ source
// file can be added to a build (see src/DelegateMQ.cpp).
#include "delegate-mq/delegate/DelegateSelect.h"
#if defined(DMQ_THREAD_QT)

#include "delegate-mq/DelegateMQ.h"
#include "QtThread.h"
#include <QCoreApplication>
#include <stdexcept>
#include "delegate-mq/extras/util/Fault.h"
#include "delegate-mq/port/os/common/CoreAffinity.h"
#include "delegate-mq/port/os/common/DesktopPriority.h"
#include "delegate-mq/port/os/common/ThreadMsg.h"
#include "delegate-mq/port/os/common/ThreadHooks.h"
#include <new>
#include <QDebug>
#include <limits>

namespace dmq::os {

using namespace dmq;
using namespace dmq::util;

// QTimer takes an int millisecond interval: at least 1, clamped so a very long
// interval (over ~24 days) doesn't overflow
static int ToTimerInterval(long long ms)
{
    if (ms < 1) return 1;
    if (ms > std::numeric_limits<int>::max()) return std::numeric_limits<int>::max();
    return static_cast<int>(ms);
}

// Register the metatype ID once
static int registerId = qRegisterMetaType<std::shared_ptr<dmq::DelegateMsg>>();

//----------------------------------------------------------------------------
// Worker::OnDispatch
//----------------------------------------------------------------------------
void Worker::OnDispatch(std::shared_ptr<dmq::DelegateMsg> msg) {
    // The message has left the queue: free its slot before running it, as the
    // other ports do, so a blocked TIMEOUT dispatch can queue behind it.
    emit MessageDequeued();

    // Watchdog heartbeat: the event loop reached another message
    if (m_thread)
        m_thread->ThreadCheck();

    // ExitPolicy::DISCARD: skip messages queued ahead of the event loop's quit
    if (m_discard.load()) {
        if (msg) {
            msg->Cancel();
            if (m_thread)
                m_thread->m_discardedAtExit.store(m_thread->m_discardedAtExit.load() + 1);
        }
        return;
    }

    if (msg) {
        auto invoker = msg->GetInvoker();
        if (invoker) {
#if defined(DMQ_DATABUS_TOOLS)
            const dmq::HighResClock::time_point start = dmq::HighResClock::now();
#endif
#if defined(__cpp_exceptions) && !defined(DMQ_ASSERTS)
            try {
                bool success = invoker->Invoke(msg);
                DMQ_ASSERT_TRUE(success);
            }
            catch (const std::bad_alloc& e) {
                qWarning() << "[Thread:" << m_thread->objectName() << "] Unhandled bad_alloc in delegate callback:" << e.what();
                DMQ_ASSERT();
            }
            catch (const std::invalid_argument& e) {
                qWarning() << "[Thread:" << m_thread->objectName() << "] Unhandled invalid_argument in delegate callback:" << e.what();
                DMQ_ASSERT();
            }
            catch (const std::runtime_error& e) {
                qWarning() << "[Thread:" << m_thread->objectName() << "] Unhandled runtime_error in delegate callback:" << e.what();
                DMQ_ASSERT();
            }
            catch (const std::exception& e) {
                qWarning() << "[Thread:" << m_thread->objectName() << "] Unhandled exception in delegate callback:" << e.what();
                DMQ_ASSERT();
            }
            catch (...) {
                qWarning() << "[Thread:" << m_thread->objectName() << "] Unhandled unknown exception in delegate callback.";
                DMQ_ASSERT();
            }
#else
            bool success = invoker->Invoke(msg);
            DMQ_ASSERT_TRUE(success);
#endif
#if defined(DMQ_DATABUS_TOOLS)
            if (m_thread) {
                const dmq::HighResClock::duration invokeTime = dmq::HighResClock::now() - start;
                m_thread->UpdateInvokeStats(invokeTime);
            }
#endif
        }
    }

    // Any message restarts the idle countdown. A queue that never empties
    // mustn't starve the idle handler: run it between messages once it has
    // missed ThreadIdleTimer::IDLE_STARVED_INTERVALS intervals.
    // Not once ExitThread() was requested, by this message (a self-exit) or
    // another thread: the idle handler doesn't run after that.
    if (m_idleTimer && !m_exiting.load()) {
        m_idleTimer->start();
        if (dmq::Clock::now() - m_idleLastRun >= m_idleInterval * dmq::os::ThreadIdleTimer::IDLE_STARVED_INTERVALS)
            RunIdle();
    }
}

//----------------------------------------------------------------------------
// Worker::RunIdle
//----------------------------------------------------------------------------
void Worker::RunIdle()
{
    // Also the idle timer's slot: a timeout already pending when ExitThread()
    // was requested must not run the handler either
    if (m_exiting.load())
        return;
    Heartbeat();   // the idle handler gets the full watchdog timeout
    m_idleHandler();
    m_idleLastRun = dmq::Clock::now();
    if (!m_exiting.load())      // the handler may have exited this thread
        m_idleTimer->start();
}

//----------------------------------------------------------------------------
// Worker::StartIdleTimer
//----------------------------------------------------------------------------
void Worker::StartIdleTimer(const dmq::UnicastDelegate<void()>& handler, dmq::Duration interval)
{
    m_idleHandler = handler;
    m_idleInterval = interval;
    m_idleLastRun = dmq::Clock::now();
    auto ms = std::chrono::ceil<std::chrono::milliseconds>(interval).count();

    m_idleTimer = new QTimer(this);
    m_idleTimer->setTimerType(Qt::PreciseTimer);   // a coarse timer may fire 5% late
    m_idleTimer->setSingleShot(true);
    m_idleTimer->setInterval(ToTimerInterval(ms));
    connect(m_idleTimer, &QTimer::timeout, this, &Worker::RunIdle);
    m_idleTimer->start();
}

//----------------------------------------------------------------------------
// Worker::StartHeartbeat
//----------------------------------------------------------------------------
void Worker::StartHeartbeat(dmq::Duration interval)
{
    auto ms = std::chrono::ceil<std::chrono::milliseconds>(interval).count();

    m_heartbeatTimer = new QTimer(this);
    m_heartbeatTimer->setTimerType(Qt::PreciseTimer);   // a coarse timer may fire 5% late
    m_heartbeatTimer->setInterval(ToTimerInterval(ms));
    // Fires only while the event loop runs, so a stuck handler stops the heartbeat
    connect(m_heartbeatTimer, &QTimer::timeout, this, &Worker::Heartbeat);
    m_heartbeatTimer->start();
}

//----------------------------------------------------------------------------
// Worker::Heartbeat
//----------------------------------------------------------------------------
void Worker::Heartbeat()
{
    if (m_thread)
        m_thread->ThreadCheck();
}

//----------------------------------------------------------------------------
// Thread Constructor
//----------------------------------------------------------------------------
QtThread::QtThread(const char* threadName, size_t maxQueueSize, FullPolicy fullPolicy, dmq::Duration dispatchTimeout, const char* cpuName)
    : m_threadName(threadName)
    , m_cpuName(cpuName)
    , m_maxQueueSize((maxQueueSize == 0) ? DEFAULT_QUEUE_SIZE : maxQueueSize)
    , m_fullPolicy(fullPolicy)
    , m_dispatchTimeout(dispatchTimeout)
{
}

//----------------------------------------------------------------------------
// Thread Destructor
//----------------------------------------------------------------------------
QtThread::~QtThread()
{
    // First: ThreadMonitor (DMQ_DATABUS_TOOLS) stops polling this thread
    NotifyThreadDestroyed(this);

    ExitThread();

    const std::lock_guard<dmq::RecursiveMutex> lock(GetWatchdogLock());
    QtThread** pp = &GetWatchdogHead();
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
bool QtThread::CreateThread(std::optional<dmq::Duration> watchdogTimeout)
{
    if (!m_thread)
    {
        // A message dispatched while the previous thread was exiting may have
        // been counted but never dequeued: start the new thread empty
        m_queueSize.store(0);
        // Held from creation, so the watchdog never sees a gated thread as hung
        // before it reaches the gate (e.g. created before the scheduler runs)
        m_startGate.OnCreate();
        // Set before the thread exists. Faults on a bad timeout (negative, too
        // long, or under DIVISOR + 2 desktop ticks, 96 ms); watched once its event loop starts.
        const uint32_t watchdogMs = detail::WatchdogTimeoutMs(watchdogTimeout, dmq::WATCHDOG_DESKTOP_TICK);
        {
            dmq::LockGuard<dmq::RecursiveMutex> lock(GetWatchdogLock());
            m_watchdog.Arm(watchdogMs);
        }
        m_thread = new QThread();
        m_currentQThread.store(m_thread);
        m_thread->setObjectName(QString::fromUtf8(m_threadName.c_str()));

        // Create worker and move it to the new thread
        m_worker = new Worker(this);
        m_worker->moveToThread(m_thread);

        // Connect the Dispatch signal to the Worker's slot.
        // Qt::QueuedConnection is mandatory for cross-thread communication,
        // but Qt defaults to AutoConnection which handles this correctly.
        connect(this, &QtThread::SignalDispatch, 
                m_worker, &Worker::OnDispatch, 
                Qt::QueuedConnection);

        // Track when a message leaves the queue to decrement m_queueSize.
        // Qt::DirectConnection: runs on the worker thread as the message
        // is taken. The default (queued, since this object lives on the
        // creating thread) would decrement only when the creating thread runs
        // a Qt event loop: without one the count never drops, and a TIMEOUT
        // dispatch blocked on m_cvNotFull holds that loop, so it can't drain.
        connect(m_worker, &Worker::MessageDequeued,
                this, &QtThread::OnMessageDequeued, Qt::DirectConnection);

        // Ensure worker is deleted when thread finishes
        connect(m_thread, &QThread::finished, m_worker, &QObject::deleteLater);

        // Start handler and idle timer run on the new thread (started is emitted
        // there; DirectConnection runs the lambda in place) before its event loop
        // processes any dispatched message.
        Worker* worker = m_worker;
        QSemaphore* startSem = &m_startSem;
        dmq::IThread* self = this;
        QtThread* qt = this;    // start gate state; see the self-exit check below
        connect(m_thread, &QThread::started, m_worker,
            [worker, self, qt, startSem, startHandler = m_startHandler,
             idleHandler = m_idleHandler, idleInterval = m_idleInterval,
             heartbeat = m_watchdog.HeartbeatWait(), coreMask = m_coreMask]() {
                worker->BeginCurrentScope(self);
                DMQ_ASSERT_TRUE(dmq::os::detail::SetCurrentThreadCoreAffinity(coreMask));
                dmq::os::detail::StartDesktopPriority(qt->m_priority, qt->m_threadName.c_str());
                if (startHandler)
                    startHandler();

                // A start handler that exited this thread (ExitThread() on itself)
                // leaves right after the release below: once CreateThread() returns,
                // the QtThread may be destroyed, so nothing after it may touch 'qt'.
                const bool exitedInStart = qt->m_exiting.load();
                startSem->release();
                if (exitedInStart)
                    return;

                // Optional start gate: hold here, before the event loop runs any
                // dispatched message, until it opens
                if (qt->m_startGate.Enabled())
                {
                    const bool opened = qt->m_startGate.Wait(qt->m_exiting);
                    qt->m_startGate.Passed();
                    // ExitThread() while held: the event loop cancels every
                    // queued message (discard) up to the quit queued behind them
                    if (!opened)
                        worker->SetDiscard(true);
                }

                // The idle countdown and the watchdog start now, as the event
                // loop is about to run: the start handler and the gate weren't
                // quiet time, and aren't watched
                if (idleHandler)
                    worker->StartIdleTimer(idleHandler, idleInterval);
                if (heartbeat > std::chrono::microseconds::zero())
                    worker->StartHeartbeat(std::chrono::duration_cast<dmq::Duration>(
                        std::chrono::ceil<std::chrono::milliseconds>(heartbeat)));
                qt->m_watchdog.LoopStarted();
            }, Qt::DirectConnection);

        // Exit handler runs on the worker thread as it finishes (finished is
        // emitted there), after GetCurrent() is cleared. Captured by copy so it
        // works even if this QtThread was destroyed by a self-exit.
        connect(m_thread, &QThread::finished, m_worker,
            [worker, exitHandler = m_exitHandler]() {
                worker->EndCurrentScope();
                worker->Heartbeat();   // the exit handler gets the full watchdog timeout
                if (exitHandler)
                    exitHandler();
            }, Qt::DirectConnection);
        
        // Also delete the QThread object itself when finished (optional, depending on ownership)
        // connect(m_thread, &QThread::finished, m_thread, &QObject::deleteLater);

        // m_exiting cleared only now, with m_thread and m_worker set up, and
        // under m_mutex: a post that saw the previous thread's m_created and
        // waited for m_mutex must not find m_exiting clear and m_thread null
        // or half built (see DispatchDelegate()). Before start: the start
        // handler may post to this thread.
        m_mutex.lock();
        m_exiting.store(false);
        m_created.store(true);
        m_mutex.unlock();
        m_thread->start();

        // Wait for the start handler to complete
        m_startSem.acquire();

        if (watchdogMs != 0)
        {

            // Add to watchdog registry if not already present
            {
                dmq::LockGuard<dmq::RecursiveMutex> lock(GetWatchdogLock());
                bool found = false;
                QtThread* p = GetWatchdogHead();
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
// DisarmWatchdog
//----------------------------------------------------------------------------
void QtThread::DisarmWatchdog()
{
    // Under the lock, so a WatchdogCheckAll() in progress never pairs the old
    // heartbeat with a new timeout (a thread created again)
    const dmq::LockGuard<dmq::RecursiveMutex> lock(GetWatchdogLock());
    m_watchdog.Disarm();
}

//----------------------------------------------------------------------------
// WatchdogCheckAll
//----------------------------------------------------------------------------
void QtThread::WatchdogCheckAll()
{
    // Report every expired thread to the watchdog hook under the lock, then
    // fault once after releasing it (WatchdogHandler() logs)
    dmq::os::detail::WatchdogReport report;
    {
        const dmq::LockGuard<dmq::RecursiveMutex> lock(GetWatchdogLock());
        QtThread* p = GetWatchdogHead();
        while (p != nullptr)
        {
            dmq::Duration stalledFor{};
            if (p->m_watchdog.Expired(stalledFor))
                report.Expired(*p, p->m_threadName.c_str(), stalledFor);
            p = p->m_watchdogNext;
        }
    }
    report.Finish();
}

//----------------------------------------------------------------------------
// GetWatchdogHead
//----------------------------------------------------------------------------
QtThread*& QtThread::GetWatchdogHead()
{
    static QtThread* head = nullptr;
    return head;
}

//----------------------------------------------------------------------------
// GetWatchdogLock
//----------------------------------------------------------------------------
dmq::RecursiveMutex& QtThread::GetWatchdogLock()
{
    static dmq::detail::Immortal<dmq::RecursiveMutex> s_lock;
    return s_lock.Get();
}

//----------------------------------------------------------------------------
// SetPriority
//----------------------------------------------------------------------------
bool QtThread::SetPriority(ThreadPriority band, int /*step*/)
{
    return dmq::os::detail::SetDesktopPriority(m_priority, band);
}

//----------------------------------------------------------------------------
// ExitThread
//----------------------------------------------------------------------------
void QtThread::ExitThread(ExitPolicy policy)
{
    // Stop SetPriority() from reaching this thread's OS id first, while the
    // thread still holds it: once it ends, the OS may reuse the id. Waits for
    // a SetPriority() in progress.
    dmq::os::detail::StopDesktopPriority(m_priority);

    if (m_thread)
    {
        // Under m_mutex: DispatchDelegate() checks m_exiting and emits under it,
        // so a message is either dispatched ahead of the quit posted below (and
        // drained or canceled) or sees m_exiting and is dropped. Never queued
        // behind the quit, where it would never run and an async-wait sender
        // would wait out its timeout.
        m_mutex.lock();
        m_exiting.store(true);
        m_mutex.unlock();
        m_discardedAtExit.store(0);
        const bool selfExit = (QThread::currentThread() == m_thread);
        if (selfExit)
            m_startGate.Leave();     // exited from its start handler: never reaches the gate

        // A self-exit always discards: the event loop keeps running after this
        // object may be destroyed.
        m_worker->SetExiting();
        m_worker->SetDiscard(policy == ExitPolicy::DISCARD || selfExit);

        // A thread held at its start gate isn't waiting on its queue: wake it so it
        // sees the exit flag (set above) and leaves. Never touches the gate itself,
        // which may be destroyed once the thread is released.
        m_startGate.Wake();

        // Quit queued behind every message already dispatched, so DRAIN invokes
        // them first and DISCARD cancels them first. With no QCoreApplication
        // (e.g. a static Thread destroyed after main() returns) Qt no longer
        // delivers posted events, so the queued quit would never run and wait()
        // below would hang: stop the event loop directly instead. Messages still
        // queued then are not run.
        QThread* thread = m_thread;
        if (QCoreApplication::instance())
            QMetaObject::invokeMethod(m_worker, [thread]() { thread->quit(); }, Qt::QueuedConnection);
        else
            thread->quit();

        // Wake any blocked threads
        m_mutex.lock();
        m_cvNotFull.wakeAll();
        m_mutex.unlock();

        if (!selfExit) {
            m_thread->wait();
            // Before the delete, so a QThread created at the freed address is
            // never taken for this one. The exit handler ran inside wait().
            m_currentQThread.store(nullptr);
            delete m_thread;
            // A self-exit discards after this returns: those go uncounted
            ReportDiscarded(m_discardedAtExit.load(), m_threadName.c_str());
        } else {
            m_currentQThread.store(nullptr);
            m_thread->deleteLater();
        }

        // The thread has finished (or, on a self-exit, is in its last handler):
        // stop watchdog checks. Not earlier, so a thread that hangs while
        // ExitThread() waits for it is still reported.
        DisarmWatchdog();

        // Self-exit: the Worker outlives this call (deleted later on its own
        // thread), so null its back-pointer to this Thread. Otherwise don't
        // touch it: QThread::finished -> deleteLater already deleted it on the
        // worker thread before wait() returned.
        if (selfExit && m_worker) {
            m_worker->ClearThread();
        }

        m_created.store(false);
        m_thread = nullptr;
        m_worker = nullptr;
    }
}

//----------------------------------------------------------------------------
// GetThreadId
//----------------------------------------------------------------------------
QThread* QtThread::GetThreadId()
{
    return m_thread;
}

//----------------------------------------------------------------------------
// GetCurrentThreadId
//----------------------------------------------------------------------------
QThread* QtThread::GetCurrentThreadId()
{
    return QThread::currentThread();
}

//----------------------------------------------------------------------------
// IsCurrentThread
//----------------------------------------------------------------------------
bool QtThread::IsCurrentThread()
{
    // The atomic copy, not m_thread: another thread's ExitThread() may be
    // clearing m_thread meanwhile (#61)
    QThread* const thread = m_currentQThread.load();
    return thread != nullptr && thread == GetCurrentThreadId();
}

void QtThread::Sleep(dmq::Duration timeout) {
    dmq::ThisThread::sleep_for(timeout);
}

//----------------------------------------------------------------------------
// DispatchDelegate
//----------------------------------------------------------------------------
bool QtThread::DispatchDelegate(std::shared_ptr<dmq::DelegateMsg> msg)
{
    // Don't emit if the thread isn't created or is tearing down. m_created
    // first: m_thread is deleted by ExitThread() without m_mutex, after it set
    // m_exiting, so it's only touched under m_mutex once m_exiting is clear.
    if (m_created.load() && !m_exiting.load())
    {
        m_mutex.lock();
        if (m_queueSize >= m_maxQueueSize)
        {
            if (m_fullPolicy == FullPolicy::DROP)
            {
                size_t depth = m_queueSize.load();
                m_mutex.unlock();
                dmq::ReportError(dmq::ErrorSource::THREAD, static_cast<int>(dmq::ThreadError::QUEUE_DROPPED), static_cast<int>(depth), 0, 0, m_threadName.c_str());
                if (m_droppedHandler)
                    m_droppedHandler(depth);
                return false; // reported above
            }

            if (m_fullPolicy == FullPolicy::FAULT)
            {
                m_mutex.unlock();
                printf("[Thread] CRITICAL: Queue full on thread '%s'! TRIGGERING FAULT.\n", m_threadName.c_str());
                DMQ_ASSERT_TRUE(m_queueSize < m_maxQueueSize);
                return false;
            }

            if (m_fullPolicy == FullPolicy::TIMEOUT)
            {
                auto ms = static_cast<unsigned long>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(m_dispatchTimeout).count());
                // m_exiting first: ExitThread() wakes this wait, then deletes
                // m_thread without m_mutex, so once exiting, don't touch it
                while (!m_exiting.load() && m_queueSize >= m_maxQueueSize && m_thread->isRunning())
                {
                    if (!m_cvNotFull.wait(&m_mutex, ms))
                    {
                        size_t depth = m_queueSize.load();
                        m_mutex.unlock();
                        DMQ_LOG_WRN("Thread", "queue post timed out on \'%s\' (possible deadlock): message dropped", m_threadName.c_str());
                        dmq::ReportError(dmq::ErrorSource::THREAD, static_cast<int>(dmq::ThreadError::QUEUE_TIMEOUT), static_cast<int>(depth), 0, 0, m_threadName.c_str());
                        if (m_droppedHandler)
                            m_droppedHandler(depth);
                        return false;
                    }
                }
            }
        }

        // Re-check after the wait. Exiting: the quit is already queued, so a
        // message sent now would never run; drop it (m_exiting checked first,
        // see above)
        if (!m_exiting.load() && m_thread->isRunning())
        {
            m_queueSize++;
            
#if defined(DMQ_DATABUS_TOOLS)
            // Update monitoring stats
            size_t currentDepth = m_queueSize.load();
            if (currentDepth > m_queueDepthMaxWindow) m_queueDepthMaxWindow = currentDepth;
            if (currentDepth > m_queueDepthMaxAll) m_queueDepthMaxAll = currentDepth;
            m_dispatchCountAll++;
#endif

            // Unlike the other thread ports, msg->GetPriority() is ignored here:
            // the queued signal goes into Qt's single FIFO event queue, so a
            // Priority::URGENT message runs after every message dispatched before
            // it. The other ports keep an URGENT and a NORMAL queue and drain URGENT
            // first. Supporting priority would need a two-lane queue here, with
            // the signal only waking the worker to drain it.
            emit SignalDispatch(msg);
            m_mutex.unlock();
            return true;
        }
        m_mutex.unlock();
    }
    ReportNotRunning(m_threadName.c_str());
    return false;
}

#if defined(DMQ_DATABUS_TOOLS)
//----------------------------------------------------------------------------
// UpdateInvokeStats
//----------------------------------------------------------------------------
void QtThread::UpdateInvokeStats(dmq::HighResClock::duration invokeTime)
{
    m_mutex.lock();
    m_invokeTotalWindow += invokeTime;
    m_invokeCountWindow++;
    if (invokeTime > m_invokeMaxWindow) m_invokeMaxWindow = invokeTime;
    if (invokeTime > m_invokeMaxAll) m_invokeMaxAll = invokeTime;
    m_mutex.unlock();
}

//----------------------------------------------------------------------------
// SnapshotStats
//----------------------------------------------------------------------------
QtThread::ThreadStats QtThread::SnapshotStats()
{
    m_mutex.lock();
    ThreadStats stats;
    stats.cpu_name = m_cpuName;
    stats.thread_name = m_threadName;
    stats.queue_depth = m_queueSize.load();
    stats.queue_depth_max_window = m_queueDepthMaxWindow;
    stats.queue_depth_max_all = m_queueDepthMaxAll;
    stats.queue_size_limit = m_maxQueueSize;
    
    // Qt port doesn't implement latency yet due to Signal/Slot bridge limitations
    stats.latency_avg_ms = 0.0f;
    stats.latency_max_window_ms = 0.0f;
    stats.latency_max_all_ms = 0.0f;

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

    m_mutex.unlock();
    return stats;
}
#endif

} // namespace dmq::os

#endif // DMQ_THREAD_QT
