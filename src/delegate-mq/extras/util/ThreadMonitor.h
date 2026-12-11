#ifndef THREAD_MONITOR_H
#define THREAD_MONITOR_H

/// @file ThreadMonitor.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief ThreadMonitor: publishes each thread's queue depth, dispatch latency and stack use on the
/// DataBus (DMQ_DATABUS_TOOLS).

#include "delegate-mq/DelegateMQ.h"

// ThreadMonitor publishes per-thread stats gathered by Thread::SnapshotStats(),
// which only exists when DMQ_DATABUS_TOOLS is enabled (desktop default; off on
// embedded DataBus builds -- see DelegateOpt.h).
#if defined(DMQ_DATABUS) && defined(DMQ_DATABUS_TOOLS)

#include <array>
#include <atomic>
#include <optional>

namespace dmq::util {
// ... rest of namespace dmq::util content ...

/// @brief Packet published to DataBus for thread monitoring.
struct ThreadStatsPacket {
    dmq::xstring cpu_name;
    dmq::xstring thread_name;
    uint32_t    queue_depth = 0;
    uint32_t    queue_depth_max_window = 0;
    uint32_t    queue_depth_max_all = 0;
    uint32_t    queue_size_limit = 0;
    float       latency_avg_ms = 0.0f;
    float       latency_max_window_ms = 0.0f;
    float       latency_max_all_ms = 0.0f;
    float       invoke_avg_ms = 0.0f;
    float       invoke_max_window_ms = 0.0f;
    float       invoke_max_all_ms = 0.0f;
    uint64_t    dispatch_count = 0;
    uint32_t    stack_size = dmq::STACK_UNKNOWN;      ///< Bytes (Thread::GetStackSize())
    uint32_t    stack_free_min = dmq::STACK_UNKNOWN;  ///< Least free stack seen, bytes (Thread::GetStackFreeMin())
};

/// @brief Central monitor that polls registered threads and publishes stats.
class ThreadMonitor {
public:
    /// Register a thread for monitoring.
    static void Register(dmq::os::Thread* thread);

    /// Deregister a thread.
    static void Deregister(dmq::os::Thread* thread);

    /// Enable the monitor (starts the 2-second polling loop).
    static void Enable(const dmq::xstring& topic = "ThreadStats");

    /// Disable the monitor.
    static void Disable();

    /// Eagerly construct the ThreadMonitor singleton (called by dmq::Init()).
    static void Init() {
        (void)GetInstance();
    }

private:
    friend class dmq::detail::Immortal<ThreadMonitor>;

    ThreadMonitor() = default;
    ~ThreadMonitor();

    static ThreadMonitor& GetInstance() {
        static dmq::detail::Immortal<ThreadMonitor> s_instance;
        return s_instance.Get();
    }

    void MonitorLoop();

    std::array<dmq::os::Thread*, dmq::MAX_WATCHDOG_THREADS> m_threads{};
    size_t m_threadCount = 0;
    dmq::Mutex m_mutex;
    std::optional<dmq::os::Thread> m_monitorThread;
    std::atomic<bool> m_enabled{false};
    dmq::xstring m_topic;
};

} // namespace dmq::util

#endif // DMQ_DATABUS && DMQ_DATABUS_TOOLS

#endif
