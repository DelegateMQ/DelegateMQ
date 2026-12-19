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
// embedded DataBus builds -- see DelegateSelect.h). Same condition as ThreadMonitor.cpp.
#if defined(DMQ_HAS_THREADING) && defined(DMQ_DATABUS) && defined(DMQ_DATABUS_TOOLS)

#include <array>
#include <atomic>
#include <optional>

namespace dmq::util {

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
/// @details Every DMQ_THREAD_MONITOR_PERIOD_MS (2 s by default) its own thread
/// publishes a ThreadStatsPacket per registered thread on the DataBus topic
/// given to Enable(). Register(), Deregister(), Enable() and Disable() are
/// safe from any thread.
class ThreadMonitor {
public:
    /// Register a thread for monitoring (at most DMQ_MAX_MONITOR_THREADS:
    /// one more faults). A registered Thread deregisters itself first thing
    /// in its destructor, so destroying it without Deregister() is safe.
    static void Register(dmq::os::Thread* thread);

    /// Deregister a thread. Once it returns, the thread isn't polled again.
    static void Deregister(dmq::os::Thread* thread);

    /// Enable the monitor: start its thread, publishing on `topic` at once and
    /// then every DMQ_THREAD_MONITOR_PERIOD_MS. Already enabled: no change (the
    /// topic too).
    /// @return false if its thread could not be created (logged); call again to retry.
    static bool Enable(const dmq::xstring& topic = "ThreadStats");

    /// Disable the monitor and stop its thread. Waits for a publish in progress.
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

    /// The monitor thread's idle handler: publish one round of stats.
    void Publish();

    /// Installed as dmq::os::detail::g_threadDestroyedHook by Register().
    static void OnThreadDestroyed(const void* thread);

    // m_mutex: the registered threads. Leaf: held only to copy the list or
    // change it (and over SnapshotStats(), which takes only the thread's own lock).
    std::array<dmq::os::Thread*, dmq::MAX_MONITOR_THREADS> m_threads{};
    size_t m_threadCount = 0;
    dmq::Mutex m_mutex;

    // m_lifecycleMutex: Enable()/Disable() one at a time, and m_monitorThread.
    // Never taken by the monitor thread, so Disable() can join it under the lock.
    dmq::Mutex m_lifecycleMutex;
    std::optional<dmq::os::Thread> m_monitorThread;
    std::atomic<bool> m_enabled{false};
    // Written by Enable() before the monitor thread starts, read only by that thread
    dmq::xstring m_topic;
    // Publish()'s snapshots: a member, not ~1.8 KB on the monitor thread's stack
    std::array<dmq::os::Thread::ThreadStats, dmq::MAX_MONITOR_THREADS> m_snapshots;
};

} // namespace dmq::util

#endif // DMQ_HAS_THREADING && DMQ_DATABUS && DMQ_DATABUS_TOOLS

#endif
