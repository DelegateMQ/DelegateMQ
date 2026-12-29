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
#include "delegate-mq/port/os/common/HangGuard.h"
#include <new>
#include <cstdio>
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

//----------------------------------------------------------------------------
// CancelQueue
//----------------------------------------------------------------------------
// Cancel every message in a queue without invoking it (DelegateMsg::Cancel()
// releases a sender waiting on it), then clear it. Returns how many.
static size_t CancelQueue(std::deque<std::shared_ptr<dmq::DelegateMsg>>& queue)
{
    const size_t count = queue.size();
    for (auto& msg : queue)
        msg->Cancel();
    queue.clear();
    return count;
}

//----------------------------------------------------------------------------
// Worker::Name
//----------------------------------------------------------------------------
const char* Worker::Name() const
{
    const char* name = m_name.Get();
    return name ? name : "";
}

//----------------------------------------------------------------------------
// Worker::OnDispatch
//----------------------------------------------------------------------------
void Worker::OnDispatch() {
    // Detached by a self-exit (which canceled the queue), or told to take
    // nothing more: ExitThread() cancels what is left once the thread ends
    if (!m_thread || m_discard.load())
        return;

    // Watchdog heartbeat: the event loop reached another message
    m_thread->ThreadCheck();

    // Off the queue before it runs, freeing its slot, so a blocked TIMEOUT
    // dispatch can queue behind it. None left: ExitThread() took them
    // (ExitPolicy::DISCARD).
    std::shared_ptr<dmq::DelegateMsg> msg = m_thread->TakeNext();
    if (!msg)
        return;

    auto invoker = msg->GetInvoker();
    DMQ_ASSERT_TRUE(invoker != nullptr);   // every DelegateMsg has one
#if defined(DMQ_DATABUS_TOOLS)
    const dmq::HighResClock::time_point start = dmq::HighResClock::now();
#endif
#if defined(__cpp_exceptions) && !defined(DMQ_ASSERTS)
    try {
        bool success = invoker->Invoke(msg);
        DMQ_ASSERT_TRUE(success);
    }
    catch (const std::bad_alloc& e) {
        fprintf(stderr, "[Thread:%s] Unhandled bad_alloc in delegate callback: %s\n", Name(), e.what());
        DMQ_ASSERT();
    }
    catch (const std::invalid_argument& e) {
        fprintf(stderr, "[Thread:%s] Unhandled invalid_argument in delegate callback: %s\n", Name(), e.what());
        DMQ_ASSERT();
    }
    catch (const std::runtime_error& e) {
        fprintf(stderr, "[Thread:%s] Unhandled runtime_error in delegate callback: %s\n", Name(), e.what());
        DMQ_ASSERT();
    }
    catch (const std::exception& e) {
        fprintf(stderr, "[Thread:%s] Unhandled exception in delegate callback: %s\n", Name(), e.what());
        DMQ_ASSERT();
    }
    catch (...) {
        fprintf(stderr, "[Thread:%s] Unhandled unknown exception in delegate callback.\n", Name());
        DMQ_ASSERT();
    }
#else
    bool success = invoker->Invoke(msg);
    DMQ_ASSERT_TRUE(success);
#endif
    // Progress for ExitThread()'s bounded wait
    NoteProgress();
#if defined(DMQ_DATABUS_TOOLS)
    // Null after a self-exit from this message: the QtThread may be gone
    if (m_thread) {
        const dmq::HighResClock::duration invokeTime = dmq::HighResClock::now() - start;
        m_thread->UpdateInvokeStats(invokeTime);
    }
#endif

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
// Worker::NoteProgress
//----------------------------------------------------------------------------
void Worker::NoteProgress()
{
    // Single writer (this thread): a plain store. Null after a self-exit: the
    // QtThread may be gone, and nothing waits for it.
    if (m_thread)
        m_thread->m_progress.store(m_thread->m_progress.load() + 1u);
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
        QThread* const thread = new QThread();
        thread->setObjectName(QString::fromUtf8(m_threadName.c_str()));

        // Create worker and move it to the new thread
        Worker* const worker = new Worker(this, m_threadName.c_str());
        worker->moveToThread(thread);

        // One queued wake per message pushed to m_queue: the Worker takes the
        // message from there on its own thread
        connect(this, &QtThread::SignalDispatch,
                worker, &Worker::OnDispatch,
                Qt::QueuedConnection);

        // Ensure worker is deleted when thread finishes
        connect(thread, &QThread::finished, worker, &QObject::deleteLater);

        // Start handler and idle timer run on the new thread (started is emitted
        // there; DirectConnection runs the lambda in place) before its event loop
        // processes any dispatched message.
        QSemaphore* startSem = &m_startSem;
        dmq::IThread* self = this;
        QtThread* qt = this;    // start gate state; see the self-exit check below
        connect(thread, &QThread::started, worker,
            [worker, self, qt, startSem, startHandler = m_startHandler,
             idleHandler = m_idleHandler, idleInterval = m_idleInterval,
             heartbeat = m_watchdog.HeartbeatWait(), coreMask = m_coreMask]() {
                // CreateThread() holds it until it has checked the start
                { QMutexLocker sync(&qt->m_mutex); }
                worker->BeginCurrentScope(self);
                const bool pinned = dmq::os::detail::SetCurrentThreadCoreAffinity(coreMask);
                DMQ_ASSERT_TRUE(pinned);   // a mask the OS rejects faults
                (void)pinned;
                dmq::os::detail::StartDesktopPriority(qt->m_priority, qt->m_threadName.c_str());
                if (startHandler)
                    startHandler();

                // A start handler that exited this thread (ExitThread() on itself)
                // leaves right after the release below: once CreateThread() returns,
                // the QtThread may be destroyed, so nothing after it may touch 'qt'.
                // Only a self-exit detaches the Worker: an ExitThread() from another
                // thread waits for this one, so 'qt' stays valid and the gate below
                // is still left properly.
                const bool exitedInStart = !worker->HasThread();
                startSem->release();
                if (exitedInStart)
                    return;

                // Optional start gate: hold here, before the event loop runs any
                // dispatched message, until it opens
                if (qt->m_startGate.Enabled())
                {
                    const bool opened = qt->m_startGate.Wait(qt->m_exiting);
                    qt->m_startGate.Passed();
                    // ExitThread() while held: the event loop runs nothing and
                    // ends at the quit; ExitThread() cancels what is queued.
                    // No idle handler or watchdog for a loop that only ends.
                    if (!opened)
                    {
                        worker->SetDiscard(true);
                        return;
                    }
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
        connect(thread, &QThread::finished, worker,
            [worker, exitHandler = m_exitHandler]() {
                worker->EndCurrentScope();
                worker->Heartbeat();   // the exit handler gets the full watchdog timeout
                worker->NoteProgress(); // and a full hang limit of its own
                if (exitHandler)
                    exitHandler();
            }, Qt::DirectConnection);

        // Held across start(): the start lambda takes m_mutex first, so the new
        // thread can't run or end before isRunning() below, which is then false
        // only if the OS refused the thread (QThread::start() returns no error).
        // The members are set only then, under m_mutex, with m_exiting cleared
        // only now that the thread and worker are built: a post that saw the
        // previous thread's m_created and waited for m_mutex must not find a
        // half-built one. Before the start handler runs: it may post to this
        // thread. A refused thread is never seen by another thread.
        bool started = false;
        {
            QMutexLocker lock(&m_mutex);
            thread->start();
            started = thread->isRunning();
            if (started)
            {
                m_thread = thread;
                m_worker = worker;
                m_currentQThread.store(thread);
                m_exiting.store(false);
                m_created.store(true);
            }
        }
        if (!started)
        {
            // Leave the Thread as before: nothing created, no watchdog, the
            // start gate released
            delete worker;
            delete thread;
            DisarmWatchdog();
            m_startGate.OnCreateFailed();
            DMQ_LOG_ERR("Thread", "'%s' create failed: QThread::start() refused", m_threadName.c_str());
            return false;
        }

        // Wait for the start handler to complete, bounded: a start handler
        // that never returns faults, naming the thread
        {
            dmq::detail::HangDeadline deadline;
            const int step = static_cast<int>(dmq::detail::HangStep().count());
            while (!m_startSem.tryAcquire(1, step)) {
                if (deadline.Expired())
                    DMQ_HUNG_WAIT(m_threadName.c_str(), dmq::HangWait::START);
            }
        }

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
    // Messages taken off the queue without being invoked; canceled outside the
    // lock. Created only once this call owns the exit: a std::deque may
    // allocate as it is constructed, and ExitThread() on a thread that isn't
    // running (the destructor after an exit) allocates nothing.
    std::optional<decltype(m_queue)> discarded;
    size_t count = 0;      // messages canceled
    dmq::ErrorName name;   // for the report, once this object may be gone

    QMutexLocker lock(&m_mutex);   // emplace() below may throw

    // m_thread and m_worker are set and cleared under m_mutex
    if (!m_thread)
        return;
    QThread* const thread = m_thread;
    Worker* const worker = m_worker;
    // The atomic id, cleared before the QThread is deleted: a new QThread at
    // the freed address must not pass for this one
    const bool selfExit = IsCurrentThread();

    // Another ExitThread() is already shutting this thread down: only one call
    // may wait for and delete the QThread
    if (m_exitClaimed)
    {
        if (selfExit)
        {
            // On the thread itself (a handler run by an ExitPolicy::DRAIN exit):
            // take nothing more after this handler. The other call waits for
            // the thread, and cancels and reports what is still queued.
            worker->SetDiscard(true);
            return;
        }
        // From another thread: return once that exit is finished. Bounded:
        // the other call is waiting for this thread to end.
        dmq::detail::HangDeadline deadline(m_progress.load());
        const unsigned long step = static_cast<unsigned long>(dmq::detail::HangStep().count());
        while (m_exitClaimed) {
            (void)m_cvExitDone.wait(&m_mutex, step);   // timeout or wake: the loop rechecks
            if (m_exitClaimed && deadline.Expired(m_progress.load())) {
                dmq::ErrorName hung;
                hung.Set(m_threadName.c_str());
                lock.unlock();   // the error and log handlers may lock
                DMQ_HUNG_WAIT(hung.Get(), dmq::HangWait::EXIT_OTHER);
            }
        }
        return;
    }
    // May throw (bad_alloc): before the claim, so the Thread is unchanged
    discarded.emplace();
    m_exitClaimed = true;

    // Stop SetPriority() from reaching this thread's OS id before the exit
    // flag is set: once set, the thread may end at once, and the OS may reuse
    // its id (Linux frees a tid as the thread exits). Waits for a SetPriority()
    // in progress. Its lock is a leaf: nothing is locked while it is held.
    dmq::os::detail::StopDesktopPriority(m_priority);

    // Under m_mutex: DispatchDelegate() checks m_exiting and queues under it,
    // so a message is either queued (and drained or canceled) or refused
    m_exiting.store(true);
    worker->SetExiting();

    // DISCARD, or a self-exit (the event loop may outlive this object): empty
    // the queue now, so the loop ends after the message it is running. DRAIN:
    // the Worker takes what is queued first.
    if (policy == ExitPolicy::DISCARD || selfExit)
    {
        discarded->swap(m_queue);
        m_queueSize.store(0);
    }

    // Wake blocked producers (DispatchDelegate)
    m_cvNotFull.wakeAll();

    if (selfExit)
    {
        m_startGate.Leave();     // exited from its start handler: never reaches the gate

        // The Worker and the event loop outlive this call (and maybe this
        // object): no more wakes to the Worker, and no pointer back. Both on
        // this thread, so no wake is being handled meanwhile.
        QObject::disconnect(this, nullptr, worker, nullptr);
        worker->ClearThread();

        // Deleted by its creating thread's event loop once it has finished:
        // deleting a QThread still running is a qFatal
        connect(thread, &QThread::finished, thread, &QObject::deleteLater);

        // On this thread: the event loop ends once this handler returns
        // (from the start handler, exec() returns at once)
        thread->quit();

        // This thread is in its last handler: stop watchdog checks. Before the
        // claim is released, so a CreateThread() from another thread then
        // arms its own.
        lock.unlock();
        DisarmWatchdog();
        lock.relock();
    }
    else
    {
        // Quit queued behind every wake already posted, so DRAIN takes those
        // messages first. With no QCoreApplication (e.g. a static Thread
        // destroyed after main() returns) Qt delivers no posted events: the
        // queued quit would never run, so stop the event loop directly. The
        // Worker then isn't deleted either: disconnect it so a later
        // CreateThread()'s wakes don't reach it. What is still queued is
        // canceled below.
        if (QCoreApplication::instance())
            QMetaObject::invokeMethod(worker, [thread]() { thread->quit(); }, Qt::QueuedConnection);
        else
        {
            QObject::disconnect(this, nullptr, worker, nullptr);
            thread->quit();
        }
        lock.unlock();

        // ExitPolicy::DISCARD: what was taken above
        count += CancelQueue(*discarded);

        // A thread held at its start gate isn't waiting on its queue: wake it so it
        // sees the exit flag (set above) and leaves. Never touches the gate itself,
        // which may be destroyed once the thread is released.
        m_startGate.Wake();

        // Wait for the thread to end, bounded: a handler that never returns,
        // or one deadlocked with this caller, faults naming the thread. A
        // finished message restarts the limit, so an ExitPolicy::DRAIN of slow
        // handlers never faults.
        {
            dmq::detail::HangDeadline deadline(m_progress.load());
            const unsigned long step = static_cast<unsigned long>(dmq::detail::HangStep().count());
            while (!thread->wait(step)) {
                if (deadline.Expired(m_progress.load()))
                    DMQ_HUNG_WAIT(m_threadName.c_str(), dmq::HangWait::EXIT_SIGNAL);
            }
        }

        // The thread has finished: stop watchdog checks. Not earlier, so a
        // thread that hangs while ExitThread() waits for it is still reported.
        DisarmWatchdog();

        // Before the delete, so a QThread created at the freed address is never
        // taken for this one. The exit handler ran inside wait(), and the
        // Worker was deleted on its thread as it finished (QThread::finished).
        m_currentQThread.store(nullptr);
        delete thread;
        lock.relock();
    }

    // Normally empty after a DRAIN. Left: the Worker stopped taking messages
    // (start gate closed, a self-exit during this drain) or the event loop was
    // stopped directly. A self-exit already took them.
    if (!selfExit)
    {
        discarded->swap(m_queue);   // *discarded is empty: canceled above
        m_queueSize.store(0);
    }
    m_currentQThread.store(nullptr);
    m_thread = nullptr;
    m_worker = nullptr;
    m_created.store(false);

    // The exit is finished: a concurrent ExitThread() returns, and the next
    // CreateThread() may start the thread again. From here on nothing touches
    // a member: that caller (the destructor) may free this object, so the
    // report uses a copy of the name.
    name.Set(m_threadName.c_str());
    m_exitClaimed = false;
    m_cvExitDone.wakeAll();
    lock.unlock();

    count += CancelQueue(*discarded);
    ReportDiscarded(count, name.Get());
}

//----------------------------------------------------------------------------
// GetThreadId
//----------------------------------------------------------------------------
QThread* QtThread::GetThreadId()
{
    // The atomic copy: another thread's ExitThread() may be clearing m_thread
    return m_currentQThread.load();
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
// TakeNext
//----------------------------------------------------------------------------
std::shared_ptr<dmq::DelegateMsg> QtThread::TakeNext()
{
    QMutexLocker lock(&m_mutex);
    if (m_queue.empty())
        return nullptr;
    std::shared_ptr<dmq::DelegateMsg> msg = std::move(m_queue.front());
    m_queue.pop_front();
    m_queueSize.store(m_queue.size());
    // Under m_mutex, so a dispatcher between its queue-full check and
    // m_cvNotFull.wait() can't miss the wake
    m_cvNotFull.wakeAll();
    return msg;
}

//----------------------------------------------------------------------------
// DispatchDelegate
//----------------------------------------------------------------------------
bool QtThread::DispatchDelegate(std::shared_ptr<dmq::DelegateMsg> msg)
{
    DMQ_ASSERT_TRUE(msg != nullptr);

    QMutexLocker lock(&m_mutex);   // push_back() below may throw

    // Not created, or exiting: ExitThread() sets m_exiting under this lock, and
    // a message queued now would never run
    if (!m_created.load() || m_exiting.load())
    {
        lock.unlock();
        ReportNotRunning(m_threadName.c_str());
        return false;
    }

    if (m_queue.size() >= m_maxQueueSize)
    {
        if (m_fullPolicy == FullPolicy::DROP)
        {
            const size_t depth = m_queue.size();
            lock.unlock();
            dmq::ReportError(dmq::ErrorSource::THREAD, static_cast<int>(dmq::ThreadError::QUEUE_DROPPED), static_cast<int>(depth), 0, 0, m_threadName.c_str());
            if (m_droppedHandler)
                m_droppedHandler(depth);
            return false; // reported above
        }

        if (m_fullPolicy == FullPolicy::FAULT)
        {
            lock.unlock();
            printf("[Thread] CRITICAL: Queue full on thread '%s'! TRIGGERING FAULT.\n", m_threadName.c_str());
            DMQ_ASSERT();
            return false;
        }

        if (m_fullPolicy == FullPolicy::TIMEOUT)
        {
            // Against a deadline: a wake that finds the queue still full (another
            // producer took the slot, or a spurious wakeup) waits only the time
            // left, not m_dispatchTimeout again
            const auto deadline = dmq::Clock::now() + m_dispatchTimeout;
            while (m_created.load() && !m_exiting.load() && m_queue.size() >= m_maxQueueSize)
            {
                const auto now = dmq::Clock::now();
                if (now >= deadline)
                {
                    const size_t depth = m_queue.size();
                    lock.unlock();
                    DMQ_LOG_WRN("Thread", "queue post timed out on \'%s\' (possible deadlock): message dropped", m_threadName.c_str());
                    dmq::ReportError(dmq::ErrorSource::THREAD, static_cast<int>(dmq::ThreadError::QUEUE_TIMEOUT), static_cast<int>(depth), 0, 0, m_threadName.c_str());
                    if (m_droppedHandler)
                        m_droppedHandler(depth);
                    return false;
                }
                // Milliseconds rounded up (at least 1), saturated below
                // ULONG_MAX, which QWaitCondition takes as forever
                const long long ms = std::chrono::ceil<std::chrono::milliseconds>(deadline - now).count();
                const unsigned long cap = std::numeric_limits<unsigned long>::max() - 1;
                const unsigned long wait = (static_cast<unsigned long long>(ms) >= cap) ? cap : static_cast<unsigned long>(ms);
                // Result ignored: a timeout or a wake, the loop checks the queue
                (void)m_cvNotFull.wait(&m_mutex, wait);
            }
        }
    }

    // Exit started, or the thread ended (and a CreateThread() may have failed),
    // while a TIMEOUT wait had the lock released: abort
    if (!m_created.load() || m_exiting.load())
    {
        lock.unlock();
        ReportNotRunning(m_threadName.c_str());
        return false;
    }

    m_queue.push_back(std::move(msg));
    m_queueSize.store(m_queue.size());

#if defined(DMQ_DATABUS_TOOLS)
    // Update monitoring stats
    size_t currentDepth = m_queue.size();
    if (currentDepth > m_queueDepthMaxWindow) m_queueDepthMaxWindow = currentDepth;
    if (currentDepth > m_queueDepthMaxAll) m_queueDepthMaxAll = currentDepth;
    m_dispatchCountAll++;
#endif

    // Unlike the other thread ports, msg->GetPriority() is ignored here: one
    // FIFO queue, so a Priority::URGENT message runs after every message
    // dispatched before it. The other ports keep an URGENT and a NORMAL queue
    // and drain URGENT first.
    // The wake is posted under m_mutex: wakes reach the Worker in queue order,
    // and ExitThread()'s quit is posted after the last one.
    emit SignalDispatch();
    return true;
}

#if defined(DMQ_DATABUS_TOOLS)
//----------------------------------------------------------------------------
// UpdateInvokeStats
//----------------------------------------------------------------------------
void QtThread::UpdateInvokeStats(dmq::HighResClock::duration invokeTime)
{
    QMutexLocker lock(&m_mutex);
    m_invokeTotalWindow += invokeTime;
    m_invokeCountWindow++;
    if (invokeTime > m_invokeMaxWindow) m_invokeMaxWindow = invokeTime;
    if (invokeTime > m_invokeMaxAll) m_invokeMaxAll = invokeTime;
}

//----------------------------------------------------------------------------
// SnapshotStats
//----------------------------------------------------------------------------
QtThread::ThreadStats QtThread::SnapshotStats()
{
    QMutexLocker lock(&m_mutex);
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

    return stats;
}
#endif

} // namespace dmq::os

#endif // DMQ_THREAD_QT
