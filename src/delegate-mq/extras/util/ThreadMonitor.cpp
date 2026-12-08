// ThreadMonitor publishes per-thread stats gathered by Thread::SnapshotStats(),
// which only exists when DMQ_DATABUS_TOOLS is enabled (desktop default; off on
// embedded DataBus builds -- see DelegateSelect.h). Otherwise this file
// compiles to nothing, so it can stay in a build that adds every DelegateMQ
// source file (see src/DelegateMQ.cpp).
#include "delegate-mq/delegate/DelegateSelect.h"
#if defined(DMQ_HAS_THREADING) && defined(DMQ_DATABUS) && defined(DMQ_DATABUS_TOOLS)

#include "ThreadMonitor.h"
#include "delegate-mq/DelegateMQ.h"

#include <array>
#include <chrono>

namespace dmq::util {
// ... rest of namespace dmq::util content ...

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
    dmq::LockGuard<dmq::Mutex> lock(instance.m_mutex);
    for (size_t i = 0; i < instance.m_threadCount; ++i) {
        if (instance.m_threads[i] == thread) return;
    }
    if (instance.m_threadCount < dmq::MAX_WATCHDOG_THREADS)
        instance.m_threads[instance.m_threadCount++] = thread;
    else
        DMQ_ASSERT();
}

void ThreadMonitor::Deregister(dmq::os::Thread* thread) {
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

void ThreadMonitor::Enable(const dmq::xstring& topic) {
    auto& instance = GetInstance();
    if (dmq::detail::LockedExchange<ThreadMonitor>(instance.m_enabled, true)) return;

    instance.m_topic = topic;

    dmq::LockGuard<dmq::Mutex> lock(instance.m_mutex);
    instance.m_monitorThread.emplace("ThreadMonitor", 10);
    instance.m_monitorThread->CreateThread();
    
    (void)dmq::MakeDelegate(&instance, &ThreadMonitor::MonitorLoop, *instance.m_monitorThread).AsyncInvoke();
}

void ThreadMonitor::Disable() {
    auto& instance = GetInstance();
    if (!dmq::detail::LockedExchange<ThreadMonitor>(instance.m_enabled, false)) return;

    // ExitThread() must not be called while holding m_mutex: MonitorLoop
    // acquires m_mutex after Sleep() to check m_enabled before re-arming,
    // which would deadlock if Disable() held the lock across the join.
    if (instance.m_monitorThread) {
        instance.m_monitorThread->ExitThread();
    }

    dmq::LockGuard<dmq::Mutex> lock(instance.m_mutex);
    instance.m_monitorThread.reset();
}

void ThreadMonitor::MonitorLoop() {
    if (!m_enabled) return;

    std::array<dmq::os::Thread::ThreadStats, dmq::MAX_WATCHDOG_THREADS> snapshots;
    size_t snapshotCount = 0;
    {
        dmq::LockGuard<dmq::Mutex> lock(m_mutex);
        for (size_t i = 0; i < dmq::MAX_WATCHDOG_THREADS; ++i) {
            if (i >= m_threadCount || snapshotCount >= dmq::MAX_WATCHDOG_THREADS) 
                break;

            if (m_threads[i] != nullptr) {
                snapshots[snapshotCount++] = m_threads[i]->SnapshotStats();
            }
        }
    }

    for (size_t i = 0; i < snapshotCount; ++i) {
        const auto& s = snapshots[i];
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

    if (m_enabled) {
        dmq::os::Thread::Sleep(std::chrono::seconds(2));
        
        dmq::LockGuard<dmq::Mutex> lock(m_mutex);
        if (m_enabled && m_monitorThread.has_value())
            (void)dmq::MakeDelegate(this, &ThreadMonitor::MonitorLoop, *m_monitorThread).AsyncInvoke();
    }
}

} // namespace dmq::util

#endif // DMQ_DATABUS && DMQ_DATABUS_TOOLS
