// ThreadMonitor publishes per-thread stats gathered by Thread::SnapshotStats(),
// which only exists when DMQ_DATABUS_TOOLS is enabled (desktop default; off on
// embedded DataBus builds -- see DelegateSelect.h). Otherwise this file
// compiles to nothing, so it can stay in a build that adds every DelegateMQ
// source file (see src/DelegateMQ.cpp).
#include "delegate-mq/delegate/DelegateSelect.h"
#if defined(DMQ_HAS_THREADING) && defined(DMQ_DATABUS) && defined(DMQ_DATABUS_TOOLS)

#include "ThreadMonitor.h"
#include "delegate-mq/DelegateMQ.h"
#include "delegate-mq/port/os/common/ThreadHooks.h"   // g_threadDestroyedHook

#include <array>
#include <chrono>

namespace dmq::util {

namespace detail {
void InitThreadMonitor() {
    ThreadMonitor::Init();
}
} // namespace detail

ThreadMonitor::~ThreadMonitor() {
    Disable();
}

void ThreadMonitor::Register(dmq::os::Thread* thread) {
    if (!thread) return;
    auto& instance = GetInstance();
    // From now on a destroyed Thread deregisters itself (see ~Thread())
    dmq::os::detail::g_threadDestroyedHook.store(&ThreadMonitor::OnThreadDestroyed);
    dmq::LockGuard<dmq::Mutex> lock(instance.m_mutex);
    for (size_t i = 0; i < instance.m_threadCount; ++i) {
        if (instance.m_threads[i] == thread) return;
    }
    if (instance.m_threadCount < dmq::MAX_MONITOR_THREADS)
        instance.m_threads[instance.m_threadCount++] = thread;
    else
        DMQ_ASSERT();
}

void ThreadMonitor::Deregister(dmq::os::Thread* thread) {
    OnThreadDestroyed(thread);
}

void ThreadMonitor::OnThreadDestroyed(const void* thread) {
    if (!thread) return;
    auto& instance = GetInstance();
    dmq::LockGuard<dmq::Mutex> lock(instance.m_mutex);
    for (size_t i = 0; i < instance.m_threadCount; ++i) {
        if (instance.m_threads[i] == thread) {
            instance.m_threads[i] = instance.m_threads[--instance.m_threadCount];
            instance.m_threads[instance.m_threadCount] = nullptr;
            return;
        }
    }
}

bool ThreadMonitor::Enable(const dmq::xstring& topic) {
    auto& instance = GetInstance();
    bool created = true;
    {
        dmq::LockGuard<dmq::Mutex> lock(instance.m_lifecycleMutex);
        if (instance.m_enabled.load())
            return true;

        // The monitor thread isn't running: nothing reads m_topic yet
        instance.m_topic = topic;

        // Publish once at start (CreateThread() returns after it), then from
        // the idle handler: it runs after each quiet period (the thread
        // receives no messages), so Disable() never waits out a sleep
        instance.m_monitorThread.emplace("ThreadMonitor", dmq::THREAD_MONITOR_QUEUE_SIZE);
        instance.m_monitorThread->SetStartHandler(dmq::MakeDelegate(&instance, &ThreadMonitor::Publish));
        instance.m_monitorThread->SetIdleHandler(
            dmq::MakeDelegate(&instance, &ThreadMonitor::Publish), dmq::THREAD_MONITOR_PERIOD);
        created = instance.m_monitorThread->CreateThread();
        if (created)
            instance.m_enabled.store(true);
        else
            instance.m_monitorThread.reset();
    }
    if (!created)
        DMQ_LOG_ERR("ThreadMonitor", "Enable(): its thread could not be created");
    return created;
}

void ThreadMonitor::Disable() {
    auto& instance = GetInstance();
    dmq::LockGuard<dmq::Mutex> lock(instance.m_lifecycleMutex);
    if (!instance.m_enabled.load())
        return;
    instance.m_enabled.store(false);

    // Joins the monitor thread (waits for a Publish() in progress). Not under
    // m_mutex: Publish() takes it, and so does the reset()'s ~Thread() hook
    instance.m_monitorThread->ExitThread();
    instance.m_monitorThread.reset();
}

void ThreadMonitor::Publish() {
    size_t snapshotCount = 0;
    {
        dmq::LockGuard<dmq::Mutex> lock(m_mutex);
        for (size_t i = 0; i < m_threadCount && i < dmq::MAX_MONITOR_THREADS; ++i) {
            if (m_threads[i] != nullptr)
                m_snapshots[snapshotCount++] = m_threads[i]->SnapshotStats();
        }
    }

    for (size_t i = 0; i < snapshotCount; ++i) {
        const auto& s = m_snapshots[i];
        ThreadStatsPacket packet;
        packet.cpu_name = s.cpu_name;
        packet.thread_name = s.thread_name;
        packet.queue_depth = static_cast<uint32_t>(s.queue_depth);
        packet.queue_depth_max_window = static_cast<uint32_t>(s.queue_depth_max_window);
        packet.queue_depth_max_all = static_cast<uint32_t>(s.queue_depth_max_all);
        packet.queue_size_limit = static_cast<uint32_t>(s.queue_size_limit);
        packet.latency_avg_ms = s.latency_avg_ms;
        packet.latency_max_window_ms = s.latency_max_window_ms;
        packet.latency_max_all_ms = s.latency_max_all_ms;
        packet.invoke_avg_ms = s.invoke_avg_ms;
        packet.invoke_max_window_ms = s.invoke_max_window_ms;
        packet.invoke_max_all_ms = s.invoke_max_all_ms;
        packet.dispatch_count = s.dispatch_count;
        packet.stack_size = s.stack_size;
        packet.stack_free_min = s.stack_free_min;

        dmq::databus::DataBus::Publish(m_topic, packet);
    }
}

} // namespace dmq::util

#endif // DMQ_HAS_THREADING && DMQ_DATABUS && DMQ_DATABUS_TOOLS
