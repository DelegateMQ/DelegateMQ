#ifndef DMQ_STACK_WATERMARK_H
#define DMQ_STACK_WATERMARK_H

/// @file StackWatermark.h
/// @brief A thread's stack high-water mark, readable from any thread, also
/// after the thread has exited.
///
/// The RTOS ports measure free stack with a kernel call on the thread's control
/// block or a scan of its stack. Both must not run once the kernel or the port
/// frees that memory, which can happen while another thread (ThreadMonitor) is
/// asking. StackWatermark closes that window without a kernel object:
/// - Start() when the thread is created: queries go to the live thread.
/// - Get() counts itself in while it queries, and returns the final value
///   once the thread has finished.
/// - Finish() records the final value, stops new live queries, then waits for
///   any query already running. Call it before the stack or control block can
///   go away: from the thread itself just before it exits (FreeRTOS,
///   CMSIS-RTOS2, whose kernels free those on self-delete), or from the
///   cleanup in ExitThread() before the memory is freed (ThreadX, Zephyr).
///
/// Ports include this header directly, as they do ThreadMsg.h.

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/port/os/common/HangGuard.h"
#include <atomic>
#include <cstdint>

namespace dmq::os::detail {

class StackWatermark
{
public:
    /// The thread is running: queries go to it.
    void Start()
    {
        m_final.store(dmq::STACK_UNKNOWN);
        m_live.store(true);
    }

    /// The least free stack seen, in bytes: from query() while the thread is
    /// live, then the final value; dmq::STACK_UNKNOWN before the thread starts.
    /// @param query a callable returning the live thread's free stack in bytes
    template <typename Query>
    uint32_t Get(Query query)
    {
        // Check live and count in as one step against Finish(), which clears
        // live under the same lock: either Finish() waits for this query, or
        // this query sees the thread finished. The query itself runs unlocked.
        // (A CriticalSection, not an atomic RMW: none on Cortex-M0)
        {
            dmq::LockGuard<dmq::CriticalSection> lock(Lock());
            if (!m_live.load())
                return m_final.load();
            m_queries.store(m_queries.load() + 1);
        }
        const uint32_t free = query();
        dmq::detail::LockedSub<StackWatermark>(m_queries, 1u);
        return free;
    }

    /// Record the final value and stop live queries. Returns once no query is
    /// running, after which the stack and control block may be freed.
    /// @param finalFree the thread's free stack, measured now
    /// Bounded: a query that never returns faults after dmq::HANG_TIMEOUT with
    /// none finishing (HangWait::STACK_QUERY, see HangGuard.h).
    /// @param pause called while a query is still running (a short sleep)
    /// @param site the Thread's name and the caller's location: DMQ_HANG_SITE(name)
    template <typename Pause>
    void Finish(uint32_t finalFree, Pause pause, const dmq::detail::HangSite& site)
    {
        {
            dmq::LockGuard<dmq::CriticalSection> lock(Lock());
            m_final.store(finalFree);
            m_live.store(false);
        }
        dmq::detail::HangDeadline deadline(m_queries.load());
        while (m_queries.load() != 0) {
            if (deadline.Expired(m_queries.load()))
                dmq::detail::ReportHungWait(site.name, dmq::HangWait::STACK_QUERY, site.file, site.line);
            pause();
        }
    }

    bool IsLive() const { return m_live.load(); }

private:
    // One lock for every StackWatermark: it guards a load and a store
    static dmq::CriticalSection& Lock()
    {
        return dmq::detail::ImmortalLock<dmq::CriticalSection, StackWatermark>::Get();
    }

    std::atomic<bool> m_live{false};
    std::atomic<uint32_t> m_queries{0};
    std::atomic<uint32_t> m_final{dmq::STACK_UNKNOWN};
};

} // namespace dmq::os::detail

#endif // DMQ_STACK_WATERMARK_H
