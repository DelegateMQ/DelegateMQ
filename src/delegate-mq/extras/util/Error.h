#ifndef DMQ_ERROR_H
#define DMQ_ERROR_H

/// @file Error.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Global recoverable error hook: one place for an application to observe
/// runtime errors across DelegateMQ subsystems without wiring each one
/// separately.
///
/// @code
/// static void OnDmqError(const dmq::ErrorEvent& e) {
///     DMQ_LOG_ERR("App", "%s err=%d aux=%d id=%u seq=%u name=%s",
///                 dmq::ErrorSourceName(e.source), e.code, e.aux,
///                 static_cast<unsigned>(e.id), static_cast<unsigned>(e.seq),
///                 e.name ? e.name : "");
/// }
/// dmq::SetErrorHandler(&OnDmqError);
/// @endcode
///
/// - **Plain function pointer, zero overhead when unset:** stored in
///   `std::atomic<ErrorHandler>` and accessed only with plain `load()` /
///   `store()` (no read-modify-write atomics, so it links on Cortex-M0 /
///   ARMv6-M). No heap, no `Signal`, no mutex; when unset (`nullptr`), cost is
///   one atomic load and a branch.
/// - **Unlatched:** reports every occurrence; the application decides on any
///   rate-limiting. Keep the handler fast and count or rate-limit rather than
///   logging every event unconditionally — hot paths such as
///   `TimerError::FELL_BEHIND` (common on desktop OSes with coarse timer ticks)
///   or `DelegateError::ERR_NO_SERIALIZER` on a high-rate topic can fire
///   repeatedly.
/// - **Layered reporting:** a single failure can emit one `ErrorEvent` per
///   layer it crosses (for example, a full `TransportMonitor` can report
///   `RELIABILITY/CAP_EXCEEDED`, `RELIABILITY/DELIVERY_FAILED`, and
///   `REMOTE/ERR_DISPATCH`; a full `RemoteDispatcher` queue can report
///   `THREAD/QUEUE_DROPPED` and `REMOTE/ERR_DISPATCH`). Do not sum raw event
///   counts across sources as distinct lost messages.
/// - **Fires alongside local signals and return values, never instead of them:**
///   an application subscribed to both a local signal (e.g.
///   `DataBus::SubscribeError`, `NetworkNode::OnDeliveryFailed`,
///   `Thread::SetDroppedHandler`, `ServiceLink::OnDropped`) and
///   `dmq::SetErrorHandler()` will see each event in both places.
/// - **Called outside internal locks**, with a re-entrancy guard so a handler
///   that logs, publishes, or dispatches cannot recurse infinitely. On desktop
///   ports the guard is `thread_local`; on RTOS ports it tracks up to
///   `DMQ_MAX_ACTIVE_ERROR_HANDLERS` (`dmq::MAX_ACTIVE_ERROR_HANDLERS`, default
///   8) concurrent callers by native task handle (`ThisThread::CurrentKey()`)
///   plus one slot for ISR/pre-scheduler callers (`key == 0`), protected by a
///   `CriticalSection` (no RMW atomics, Cortex-M0 safe); on bare metal it uses
///   a plain atomic bool. Same-task recursion or calls past the RTOS slot cap
///   are skipped and counted (`dmq::GetErrorSkippedCount()`).
/// - **`name` is valid only during the callback** (may be `nullptr`); copy if
///   needed.
/// - **No subsystem dependencies:** uses only `<atomic>`, `<cstddef>`,
///   `<cstdint>`, `DMQ_LOG_ERR` (`Log.h`, included first by `DelegateOpt.h`)
///   (and `CriticalSection` / `ThisThread::CurrentKey()` from
///   `DelegateOpt.h` on RTOS ports); does not include `DataBus`, `ServiceLink`,
///   `Thread`, or any transport header. Subsystem codes travel as `int`, tagged
///   with `ErrorSource`.
/// - **No handler set:** events are counted (`dmq::GetErrorUnhandledCount()`)
///   and the first one is logged (`DMQ_LOG_ERR`), so an application that never
///   installed a hook still learns that errors happen.
/// - **Interrupt-side drops are reported late:** a full `IsrDelegate` ring, an
///   `IsrByteStream` (UART/SPI/USB-CDC) overflow, a full CAN receive ring or a
///   controller overrun are counted in the interrupt and reported from task
///   context (the next `ProcessAll()` or transport `Receive()`; for CAN,
///   `IsoTpTransport`'s next `Receive()` or `Send()` through
///   `ICanBus::TakeFault()`), aux = how
///   many since the last report.
/// - **Exclusions and bare-metal timer caveat:** log truncation
///   (`GetLogTruncatedCount()`) and `SpyLogSink` skips (`GetSkipped()`) stay
///   counter-only (diagnostic output, not messages); duplicate-frame drops
///   (`OnDuplicateDropped`) and `NetworkNode::AddPeer()` setup failures
///   (`false`) are reported only there. On bare metal (`DMQ_THREAD_NONE`), if the
///   application drives `Timer::ProcessTimers()` from a hardware ISR (e.g.
///   `SysTick_Handler`), `ErrorSource::TIMER` events arrive in interrupt
///   context — the handler must be ISR-safe for `TIMER` events in that setup
///   (the same caveat as `Log.h`).
/// - **Fatal hooks stay separate:** `dmq::util::SetFaultHook()` and
///   `dmq::os::SetWatchdogHook()` are `[[noreturn]]` with their own contracts.
///
/// Include `DelegateOpt.h` (or `DelegateMQ.h`), not this header directly:
/// `DelegateOpt.h` includes it right after `Log.h`.

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace dmq {

/// @brief Which subsystem originated an ErrorEvent.
enum class ErrorSource : uint8_t
{
    DATABUS = 0,    ///< DataBus / Participant (`code` = dmq::DelegateError)
    REMOTE,         ///< DelegateRemote / RemoteChannel / RemoteDispatcher (`code` = dmq::DelegateError)
    TRANSPORT,      ///< ITransport framing/IO. `name` = the transport ("IsoTpTransport", ...);
                    ///< `code` = that transport's own list (CanError, RpmsgError, ShmRingError,
                    ///< MqttError, StreamError) or the shared TransportError (port/transport/common/TransportError.h)
    RELIABILITY,    ///< TransportMonitor / RetryMonitor (`code` = dmq::ReliabilityError)
    SERVICE,        ///< ServiceLink drops/failures (`code` = dmq::databus::RequestStatus)
    THREAD,         ///< OS Thread queue drops (`code` = dmq::ThreadError)
    TIMER,          ///< Timer starvation / batch cap (`code` = dmq::TimerError)
    REPORTER        ///< NodeReporter / SpyReporter drops and cut strings (`code` = dmq::ReporterError)
};

/// @brief Error codes for `ErrorSource::RELIABILITY`.
enum class ReliabilityError : int
{
    CAP_EXCEEDED     = 1,   ///< TransportMonitor pending cap reached
    PENDING_EXCEEDED = 2,   ///< TransportMonitor::Process() expired batch cap reached
    SEQ_COLLISION    = 3,   ///< 16-bit sequence wraparound collision
    DELIVERY_FAILED  = 4,   ///< RetryMonitor abandoned one message (send/add fail or retries exhausted): id and seq set, aux 0
    DISCARDED        = 5,   ///< A node discarded its pending RELIABLE messages (LinkNode::Stop(),
                            ///< NetworkNode::Stop()/RemovePeer()): aux = how many, name = the peer,
                            ///< id and seq 0. One event for the batch, not one per message.
    HEARTBEAT_FAILED = 6,   ///< A LinkNode/NetworkNode heartbeat couldn't be sent: aux = the send's
                            ///< result, name = the peer. Reported when sending starts failing, not
                            ///< for every heartbeat; the peer's side sees the link go down.
    STOP_WAIT_TIMEOUT = 7   ///< A LinkNode/NetworkNode Stop() gave up waiting for another thread's
                            ///< Stop() (or a NetworkNode's Start() or AddPeer())
                            ///< (DMQ_NODE_STOP_WAIT_TIMEOUT): aux = the wait in ms, or 0 for a
                            ///< Stop() inside this thread's own Start()/AddPeer(); name = the
                            ///< LinkNode's peer (NetworkNode: none). It returned with that
                            ///< operation still running: don't destroy the node yet.
};

/// @brief Error codes for `ErrorSource::THREAD`.
enum class ThreadError : int
{
    QUEUE_DROPPED = 1,      ///< Message dropped under FullPolicy::DROP
    QUEUE_TIMEOUT = 2,      ///< Message dropped after timeout under FullPolicy::TIMEOUT
    NOT_RUNNING   = 3,      ///< Posted to a thread not created yet, exiting or exited: the
                            ///< message is not run (DispatchDelegate() returns false). aux 0
    DISCARDED     = 4,      ///< Messages still queued when the thread exited, not run
                            ///< (ExitPolicy::DISCARD, or posted while it was exiting).
                            ///< aux = how many; one event per exit
    ISR_POST_DROPPED = 5,   ///< IsrDelegate ring full: posts from the interrupt dropped. Reported
                            ///< by the next ProcessAll() (task context): aux = drops since the
                            ///< last report, name = IsrDelegate::SetName()
    WOULD_DEADLOCK = 6,     ///< A blocking async-wait delegate called on its own target thread:
                            ///< the call isn't made (it would wait for itself until the timeout),
                            ///< and the delegate reports failure. aux 0
    PRIORITY_REFUSED = 7,   ///< Desktop ports: the OS refused the priority band set before
                            ///< CreateThread() as the thread started (Linux: raising it needs
                            ///< CAP_SYS_NICE). The thread runs at its default priority.
                            ///< aux = the band (dmq::os::ThreadPriority)
    WAIT_HUNG = 8           ///< A wait the library can't abandon went DMQ_HANG_TIMEOUT_MS
                            ///< without progress. Reported, logged, then FaultHandler():
                            ///< never returns. aux = which wait (dmq::HangWait), name = the
                            ///< thread or component
};

/// @brief The wait that hung, in a `ThreadError::WAIT_HUNG` report's `aux`.
enum class HangWait : int
{
    START           = 1,    ///< CreateThread(): the new thread never signalled it started
    START_HANDSHAKE = 2,    ///< The new thread: CreateThread() never released it
    EXIT_SEND       = 3,    ///< ExitThread(): the exit message couldn't be queued
    EXIT_SIGNAL     = 4,    ///< ExitThread(): the thread never left its loop (a handler
                            ///< blocked, or a deadlock with the caller)
    EXIT_JOIN       = 5,    ///< ExitThread(): the OS thread never finished after its loop
    EXIT_REAP       = 6,    ///< ExitThread(): the OS never parked or reaped the task
    EXIT_OTHER      = 7,    ///< ExitThread(): another thread's ExitThread() never finished
    PRIORITY_GATE   = 8,    ///< A SetThreadPriority() in progress never finished
    DRAIN           = 9,    ///< ExitThread(): posts in progress to the queue never finished
    STACK_QUERY     = 10,   ///< ExitThread(): a stack-watermark query never finished
    START_GATE_IDLE = 11,   ///< ~StartGate(): released threads never left the gate
    IDLE_WAIT       = 12,   ///< A component's Stop()/Detach() waiting for calls in progress
                            ///< on other threads (name = the component)
    INIT            = 13    ///< Another thread's one-time initialization never finished.
                            ///< Printed and faulted only, never reported: Immortal.h
                            ///< is set up before the error and log handlers
};

/// @brief The name of a HangWait, for logs.
inline const char* HangWaitName(HangWait wait)
{
    switch (wait) {
    case HangWait::START:           return "START";
    case HangWait::START_HANDSHAKE: return "START_HANDSHAKE";
    case HangWait::EXIT_SEND:       return "EXIT_SEND";
    case HangWait::EXIT_SIGNAL:     return "EXIT_SIGNAL";
    case HangWait::EXIT_JOIN:       return "EXIT_JOIN";
    case HangWait::EXIT_REAP:       return "EXIT_REAP";
    case HangWait::EXIT_OTHER:      return "EXIT_OTHER";
    case HangWait::PRIORITY_GATE:   return "PRIORITY_GATE";
    case HangWait::DRAIN:           return "DRAIN";
    case HangWait::STACK_QUERY:     return "STACK_QUERY";
    case HangWait::START_GATE_IDLE: return "START_GATE_IDLE";
    case HangWait::IDLE_WAIT:       return "IDLE_WAIT";
    case HangWait::INIT:            return "INIT";
    }
    return "?";
}

/// @brief Error codes for `ErrorSource::TIMER`.
enum class TimerError : int
{
    FELL_BEHIND = 1,        ///< Periodic timer missed whole periods
    BATCH_CAP   = 2,        ///< Timer::ProcessTimers() hit MAX_TIMER_EXPIRED batch cap
    NOT_DRIVEN  = 3         ///< A node's timer tick stopped arriving for DMQ_TIMER_STALL_TIMEOUT:
                            ///< nothing calls Timer::ProcessTimers(), or its caller is blocked.
                            ///< aux = milliseconds since the last tick (or since Start()), name =
                            ///< the node. Once per stall; reported again only after ticks resume.
};

/// @brief Error codes for `ErrorSource::REPORTER`.
enum class ReporterError : int
{
    DROPPED = 1,            ///< NodeReporter / SpyReporter dropped a packet
    TRUNCATED = 2           ///< A string was cut to DIAG_STRING_CAP (SpyPacket.h) and sent
                            ///< ending "..." (`aux` = total cut so far)
};

/// @brief A name a component reports as `ErrorEvent::name` (e.g. the peer a
/// RetryMonitor serves). Fixed size, no heap; a longer name is cut short.
/// @note Set it before the component is in use: reports read it unlocked.
struct ErrorName
{
    static constexpr size_t SIZE = 48;   ///< As NetworkNode peer names (up to 47 chars)
    char text[SIZE] = {};

    void Set(const char* name) noexcept
    {
        size_t i = 0;
        if (name != nullptr) {
            for (; name[i] != '\0' && i < SIZE - 1; ++i) {
                text[i] = name[i];
            }
        }
        text[i] = '\0';
    }
    /// The name, or nullptr when none was set.
    const char* Get() const noexcept { return (text[0] != '\0') ? text : nullptr; }
};

/// @brief Uniform POD record delivered to `dmq::ErrorHandler`.
/// @note `name` is valid only for the duration of the callback (may be nullptr).
struct ErrorEvent
{
    ErrorSource source = ErrorSource::DATABUS;
    int         code   = 0;         ///< Subsystem-specific error code (enum cast to int)
    int         aux    = 0;         ///< Secondary code (transport error, queue depth, count, etc.)
    uint16_t    id     = 0;         ///< Remote ID, service ID, or 0
    uint16_t    seq    = 0;         ///< Sequence number, or 0
    const char* name   = nullptr;   ///< Topic, peer, thread, or reporter name (nullable)
};

/// @brief Plain function pointer called on every recoverable library error.
using ErrorHandler = void (*)(const ErrorEvent& event);

/// @brief Human-readable name for `ErrorSource` (for logs).
inline const char* ErrorSourceName(ErrorSource source) noexcept
{
    switch (source) {
    case ErrorSource::DATABUS:     return "DATABUS";
    case ErrorSource::REMOTE:      return "REMOTE";
    case ErrorSource::TRANSPORT:   return "TRANSPORT";
    case ErrorSource::RELIABILITY: return "RELIABILITY";
    case ErrorSource::SERVICE:     return "SERVICE";
    case ErrorSource::THREAD:      return "THREAD";
    case ErrorSource::TIMER:       return "TIMER";
    case ErrorSource::REPORTER:    return "REPORTER";
    }
    return "UNKNOWN";
}

namespace detail {
    inline std::atomic<ErrorHandler> g_errorHandler{ nullptr };
    inline std::atomic<uint32_t>     g_errorSkipped{ 0 };
    inline std::atomic<uint32_t>     g_errorUnhandled{ 0 };
#if defined(DMQ_THREAD_FREERTOS) || defined(DMQ_THREAD_THREADX) || \
    defined(DMQ_THREAD_ZEPHYR) || defined(DMQ_THREAD_CMSIS_RTOS2) || \
    defined(DMQ_THREAD_NUTTX)
    inline CriticalSection  g_errorGuardCs;
    inline uintptr_t        g_errorActiveKeys[dmq::MAX_ACTIVE_ERROR_HANDLERS] = {};
    inline bool             g_errorAnonActive = false;
#endif
} // namespace detail

/// @brief Register the global recoverable error handler; `nullptr` clears it.
/// Safe to call from any thread (plain atomic store).
inline void SetErrorHandler(ErrorHandler handler) noexcept
{
    detail::g_errorHandler.store(handler);
}

/// @brief Returns the currently registered global error handler (or `nullptr`).
inline ErrorHandler GetErrorHandler() noexcept
{
    return detail::g_errorHandler.load();
}

/// @brief Errors skipped because the calling thread/task was already inside
/// the error handler (re-entrancy guard), or because all concurrent RTOS slots
/// were busy.
inline uint32_t GetErrorSkippedCount() noexcept
{
    return detail::g_errorSkipped.load();
}

/// @brief Errors reported while no handler was set (dmq::SetErrorHandler()).
/// The first one is also logged (DMQ_LOG_ERR), so an application without a
/// hook still sees that errors are happening; the rest only count.
inline uint32_t GetErrorUnhandledCount() noexcept
{
    return detail::g_errorUnhandled.load();
}

namespace detail {
    /// No handler set: count the event, and log the first one so an
    /// application that never installed a hook still hears about it.
    inline void NoteUnhandledError(ErrorSource source, int code, int aux, const char* name) noexcept
    {
        // One writer is not guaranteed; a lost increment only miscounts
        // (no RMW atomics: Cortex-M0 safe, like g_errorSkipped)
        const uint32_t n = g_errorUnhandled.load();
        g_errorUnhandled.store(n + 1);
        if (n == 0) {
            DMQ_LOG_ERR("Error", "%s error %d (aux %d%s%s) with no error handler set: call "
                        "dmq::SetErrorHandler(); later errors are only counted "
                        "(dmq::GetErrorUnhandledCount())",
                        ErrorSourceName(source), code, aux,
                        name ? ", " : "", name ? name : "");
        }
    }
} // namespace detail

/// @brief Report a recoverable error to the global error handler, if set.
/// Without one, the event is counted (GetErrorUnhandledCount()) and the first
/// is logged.
inline void ReportError(const ErrorEvent& event)
{
    const ErrorHandler handler = detail::g_errorHandler.load();
    if (handler == nullptr) {
        detail::NoteUnhandledError(event.source, event.code, event.aux, event.name);
        return;
    }

#if defined(DMQ_THREAD_STDLIB) || defined(DMQ_THREAD_WIN32) || defined(DMQ_THREAD_POSIX) || defined(DMQ_THREAD_QT)
    static thread_local bool t_inErrorHandler = false;
    if (t_inErrorHandler) {
        detail::g_errorSkipped.store(detail::g_errorSkipped.load() + 1);
        return;
    }
    struct Guard {
        bool& flag;
        explicit Guard(bool& f) noexcept : flag(f) { flag = true; }
        ~Guard() noexcept { flag = false; }
    } guard(t_inErrorHandler);
#elif defined(DMQ_THREAD_FREERTOS) || defined(DMQ_THREAD_THREADX) || \
      defined(DMQ_THREAD_ZEPHYR) || defined(DMQ_THREAD_CMSIS_RTOS2) || \
      defined(DMQ_THREAD_NUTTX)
    // Per-task re-entrancy guard keyed by the RTOS native task handle
    // (ThisThread::CurrentKey()). Concurrent tasks do not drop each other's
    // events; only same-task recursion (or ISR/pre-scheduler key == 0 re-entry)
    // is skipped. Protected by CriticalSection (no RMW atomics: Cortex-M0 safe).
    const uintptr_t key = ThisThread::CurrentKey();
    size_t slotIndex = dmq::MAX_ACTIVE_ERROR_HANDLERS;
    bool claimedAnon = false;
    {
        LockGuard<CriticalSection> lock(detail::g_errorGuardCs);
        if (key == 0) {
            if (detail::g_errorAnonActive) {
                detail::g_errorSkipped.store(detail::g_errorSkipped.load() + 1);
                return;
            }
            detail::g_errorAnonActive = true;
            claimedAnon = true;
        } else {
            for (size_t i = 0; i < dmq::MAX_ACTIVE_ERROR_HANDLERS; ++i) {
                if (detail::g_errorActiveKeys[i] == key) {
                    detail::g_errorSkipped.store(detail::g_errorSkipped.load() + 1);
                    return;
                }
                if (detail::g_errorActiveKeys[i] == 0 && slotIndex == dmq::MAX_ACTIVE_ERROR_HANDLERS)
                    slotIndex = i;
            }
            if (slotIndex == dmq::MAX_ACTIVE_ERROR_HANDLERS) {
                detail::g_errorSkipped.store(detail::g_errorSkipped.load() + 1);
                return;
            }
            detail::g_errorActiveKeys[slotIndex] = key;
        }
    }
    struct Guard {
        uintptr_t* slot;
        bool* anon;
        ~Guard() noexcept {
            LockGuard<CriticalSection> lock(detail::g_errorGuardCs);
            if (slot) *slot = 0;
            if (anon) *anon = false;
        }
    } guard{ claimedAnon ? nullptr : &detail::g_errorActiveKeys[slotIndex],
             claimedAnon ? &detail::g_errorAnonActive : nullptr };
#else
    // Bare metal (single thread of control + ISRs): plain load/store (no RMW
    // on Cortex-M0 / ARMv6-M, matching Fault.h::RunFaultHook()).
    static std::atomic<bool> s_inErrorHandler{ false };
    if (s_inErrorHandler.load()) {
        detail::g_errorSkipped.store(detail::g_errorSkipped.load() + 1);
        return;
    }
    struct Guard {
        std::atomic<bool>& flag;
        explicit Guard(std::atomic<bool>& f) noexcept : flag(f) { flag.store(true); }
        ~Guard() noexcept { flag.store(false); }
    } guard(s_inErrorHandler);
#endif

    handler(event);
}

/// @brief Convenience overload that skips constructing `ErrorEvent` when no handler is set.
inline void ReportError(ErrorSource source, int code, int aux = 0,
                        uint16_t id = 0, uint16_t seq = 0,
                        const char* name = nullptr)
{
    if (detail::g_errorHandler.load() == nullptr) {
        detail::NoteUnhandledError(source, code, aux, name);
        return;
    }
    ReportError(ErrorEvent{ source, code, aux, id, seq, name });
}

} // namespace dmq

#endif // DMQ_ERROR_H
