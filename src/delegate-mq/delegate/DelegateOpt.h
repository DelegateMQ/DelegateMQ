#ifndef DMQ_DELEGATE_OPT_H
#define DMQ_DELEGATE_OPT_H

/// @file
/// @brief Delegate library options header file.

// Option selection (user config, port auto-detection, derived DMQ_* macros)
// comes first so everything below sees the final options.
#include "DelegateSelect.h"

#if defined(_WIN32) || defined(_WIN64)
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif

    // If networking is active, include winsock2.h here to prevent macro 
    // redefinitions when windows.h is included later (e.g. by FreeRTOS or stdlib).
    #if defined(DMQ_DATABUS) || defined(DMQ_TRANSPORT_ZEROMQ) || \
        defined(DMQ_TRANSPORT_WIN32_UDP) || defined(DMQ_TRANSPORT_WIN32_TCP) || \
        defined(DMQ_TRANSPORT_WIN32_PIPE) || defined(DMQ_TRANSPORT_NNG) || \
        defined(DMQ_TRANSPORT_MQTT)
        #include <winsock2.h>
        #include <ws2tcpip.h>
    #endif
#endif

// Host BSD/Winsock socket headers for extras/util/NetworkConnect.h's desktop
// convenience helpers (RAII WSAStartup/WSACleanup, GetLocalAddress()).
//
// _WIN32/__linux__/__APPLE__/__unix__ reflect the compiler/host doing the
// building, not the actual target. A genuine embedded cross-compile (e.g.
// arm-none-eabi-gcc for boards/stm32-freertos) never defines these host-platform
// macros in the first place, so this guard is only ever live for a target
// that is ALSO built with a host compiler -- i.e. a simulator/native sample.
// DMQ_THREAD_HAS_NATIVE_NETWORK_STACK (above) captures exactly which
// embedded RTOS ports bundle a colliding native network stack there and
// must be excluded; see its own comment for why FreeRTOS is deliberately
// not one of them.
#if !defined(DMQ_THREAD_HAS_NATIVE_NETWORK_STACK)
    #define DMQ_NETWORK_CONNECT_DESKTOP_HOST_HEADERS
    #ifdef _WIN32
        #include <winsock2.h>
        #include <ws2tcpip.h>
        #pragma comment(lib, "ws2_32.lib")
    #elif defined(__linux__) || defined(__APPLE__) || defined(__unix__)
        #include <unistd.h>
        #include <sys/types.h>
        #include <sys/socket.h>
        #include <netinet/in.h>
        #include <arpa/inet.h>
        #include <netdb.h>
        #include <ifaddrs.h>
        #include <cstring>
        #include <net/if.h>
    #endif
#endif

#include <chrono>
#include "DelegateCast.h"       // dynamic_cast, or its replacement under DMQ_NO_RTTI
#if defined(DMQ_HAS_THREADING)
    #include <memory>
    #include <mutex>
    #if !defined(__cpp_lib_scoped_lock)
        // No std::scoped_lock on this toolchain; see dmq::ScopedLock below.
        #include "delegate-mq/port/os/common/PortableScopedLock.h"
    #endif

    // arm-none-eabi-g++ ships libstdc++ built with --enable-threads=single
    // (bits/gthr-single.h), making std::shared_ptr / std::weak_ptr use
    // non-atomic refcounting (_S_single) even on Cortex-M3/M4/M7. Under an
    // RTOS, concurrent copies/destructions across tasks corrupt refcounts.
    // Guard every required piece of the atomic-refcount shim:
    //   1. libstdc++ >= 11 (older ext/atomicity.h ignores <sys/single_threaded.h>)
    //   2. lock-free 32-bit atomics (Armv7-M/v8-M; rejects Armv6-M / Cortex-M0+)
    //   3. -D__GTHREADS=1 AND DelegateMQ's <sys/single_threaded.h> on the
    //      global include path (defines DMQ_LIBSTDCXX_ATOMIC_SHIM)
    #if defined(__GLIBCXX__) && defined(_GLIBCXX_GCC_GTHR_SINGLE_H)
        #if !defined(_GLIBCXX_RELEASE) || (_GLIBCXX_RELEASE < 11)
            #error "DelegateMQ: libstdc++ < 11 with gthr-single uses non-atomic std::shared_ptr refcounts " \
                   "and ignores <sys/single_threaded.h>. Upgrade to GCC >= 11 (see docs/PORTING.md)."
        #elif !defined(__GCC_ATOMIC_INT_LOCK_FREE) || (__GCC_ATOMIC_INT_LOCK_FREE < 2)
            #error "DelegateMQ: RTOS builds on Armv6-M (e.g. Cortex-M0/M0+/RP2040) or targets without " \
                   "lock-free 32-bit atomics cannot enable libstdc++ _S_atomic std::shared_ptr refcounts " \
                   "(see docs/PORTING.md)."
        #elif !defined(__GTHREADS) || !defined(DMQ_LIBSTDCXX_ATOMIC_SHIM)
            #error "DelegateMQ: libstdc++ uses gthr-single (non-atomic std::shared_ptr refcounts) under " \
                   "an RTOS. Call dmq_enable_libstdcxx_atomics() in CMake, or pass -D__GTHREADS=1 and " \
                   "-I<dmq>/port/os/common/libstdcxx to EVERY C++ file in the image. Under PlatformIO, " \
                   "set DMQ_THREAD_* in build_flags so the library script can detect it (see docs/PORTING.md)."
        #endif
    #elif defined(_LIBCPP_VERSION) && (defined(_LIBCPP_HAS_NO_THREADS) || (defined(_LIBCPP_HAS_THREADS) && !_LIBCPP_HAS_THREADS))
        // Arm Toolchain for Embedded (ATfE) and other single-threaded libc++
        // runtimes compile __shared_count::__add_shared() / __release_shared()
        // as plain non-atomic ++/-- when _LIBCPP_HAS_THREADS == 0 (or
        // _LIBCPP_HAS_NO_THREADS on older libc++). Reject RTOS builds up front.
        #error "DelegateMQ: libc++ is built without thread support (non-atomic std::shared_ptr refcounts) " \
               "under an RTOS. Use a thread-enabled C++ runtime or bare-metal DMQ_THREAD_NONE (see docs/PORTING.md)."
    #endif
#endif

// Without RTTI, DMQ_NO_RTTI (DelegateSelect.h) replaces the library's
// dynamic_cast; see DelegateCast.h

// Some OS port headers below (e.g. ThreadXMutex.h, ThreadXConditionVariable.h) use
// DMQ_ASSERT_TRUE in constructors. Include Fault.h here, ahead of those port headers,
// so the macro is defined before first use. Fault.h is include-guarded, so the
// later #include "delegate-mq/extras/util/Fault.h" below is a harmless no-op.
#include "delegate-mq/extras/util/Fault.h"

#if defined(DMQ_THREAD_STDLIB) || defined(DMQ_THREAD_WIN32) || defined(DMQ_THREAD_QT) || defined(DMQ_THREAD_POSIX)
    // Windows / Linux / macOS / Qt (Standard Library) / POSIX (raw pthreads,
    // but Mutex/ConditionVariable/Clock/ThisThread still reuse std:: here --
    // see port/os/posix/PosixThread.h, the only file this port adds)
    #include <condition_variable>
    #include <thread>
    #include "delegate-mq/port/os/stdlib/StdlibThisThread.h"
#elif defined(DMQ_THREAD_FREERTOS)
    #include "delegate-mq/port/os/freertos/FreeRTOSClock.h"
    #include "delegate-mq/port/os/freertos/FreeRTOSMutex.h"
    #include "delegate-mq/port/os/freertos/FreeRTOSConditionVariable.h"
    #include "delegate-mq/port/os/freertos/FreeRTOSSemaphore.h"
    #include "delegate-mq/port/os/freertos/FreeRTOSCriticalSection.h"
    #include "delegate-mq/port/os/freertos/FreeRTOSThisThread.h"
#elif defined(DMQ_THREAD_THREADX)
    #include "delegate-mq/port/os/threadx/ThreadXClock.h"
    #include "delegate-mq/port/os/threadx/ThreadXMutex.h"
    #include "delegate-mq/port/os/threadx/ThreadXConditionVariable.h"
    #include "delegate-mq/port/os/threadx/ThreadXSemaphore.h"
    #include "delegate-mq/port/os/threadx/ThreadXCriticalSection.h"
    #include "delegate-mq/port/os/threadx/ThreadXThisThread.h"
#elif defined(DMQ_THREAD_ZEPHYR)
    #include "delegate-mq/port/os/zephyr/ZephyrClock.h"
    #include "delegate-mq/port/os/zephyr/ZephyrMutex.h"
    #include "delegate-mq/port/os/zephyr/ZephyrCriticalSection.h"
    #include "delegate-mq/port/os/zephyr/ZephyrSemaphore.h"
    #include "delegate-mq/port/os/zephyr/ZephyrThisThread.h"
#elif defined(DMQ_THREAD_CMSIS_RTOS2)
    #include "delegate-mq/port/os/cmsis-rtos2/CmsisRtos2Clock.h"
    #include "delegate-mq/port/os/cmsis-rtos2/CmsisRtos2Mutex.h"
    #include "delegate-mq/port/os/cmsis-rtos2/CmsisRtos2CriticalSection.h"
    #include "delegate-mq/port/os/cmsis-rtos2/CmsisRtos2Semaphore.h"
    #include "delegate-mq/port/os/cmsis-rtos2/CmsisRtos2ThisThread.h"
#elif defined(DMQ_THREAD_NUTTX)
    #include "delegate-mq/port/os/nuttx/NuttXClock.h"
    #include "delegate-mq/port/os/nuttx/NuttXMutex.h"
    #include "delegate-mq/port/os/nuttx/NuttXCriticalSection.h"
    #include "delegate-mq/port/os/nuttx/NuttXSemaphore.h"
    #include "delegate-mq/port/os/nuttx/NuttXThisThread.h"
#elif defined(DMQ_THREAD_NONE)
    #include "delegate-mq/port/os/bare-metal/BareMetalClock.h"
    #include "delegate-mq/port/os/bare-metal/BareMetalCriticalSection.h"
    #include "delegate-mq/port/os/bare-metal/BareMetalThisThread.h"
#else
    #include "delegate-mq/port/os/bare-metal/BareMetalClock.h"
    #include "delegate-mq/port/os/bare-metal/BareMetalCriticalSection.h"
    #include "delegate-mq/port/os/bare-metal/BareMetalThisThread.h"
#endif

namespace dmq
{
    // --- PORTABLE LOCK GUARD ---
    // Does not require <mutex>. Works with any BasicLockable type (lock/unlock).
    template<typename T>
    class PortableLockGuard {
        T& m_mutex;
    public:
        explicit PortableLockGuard(T& m) noexcept : m_mutex(m) { m_mutex.lock(); }
        ~PortableLockGuard() noexcept { m_mutex.unlock(); }
        PortableLockGuard(const PortableLockGuard&) = delete;
        PortableLockGuard& operator=(const PortableLockGuard&) = delete;
    };

    // --- PORTABLE SCOPED LOCK ---
    // std::scoped_lock on threaded ports (desktop + RTOS); all RTOS mutex types
    // satisfy BasicLockable (lock/unlock), so it works with them directly. Some
    // bare-metal standard libraries lack std::scoped_lock without thread support
    // (e.g. Arm GNU Toolchain 14); those get dmq::os::PortableScopedLock
    // (port/os/common/PortableScopedLock.h). No-op for DMQ_THREAD_NONE and for
    // any bare-metal build with no thread model.
#if defined(DMQ_HAS_THREADING) && defined(__cpp_lib_scoped_lock)
    template <typename... M>
    using ScopedLock = std::scoped_lock<M...>;
#elif defined(DMQ_HAS_THREADING)
    template <typename... M>
    using ScopedLock = dmq::os::PortableScopedLock<M...>;
#else
    // No-op: DMQ_THREAD_NONE or no thread model defined (bare-metal, single-threaded)
    template <typename... M>
    class ScopedLock {
    public:
        explicit ScopedLock(M&...) noexcept {}
        ~ScopedLock() noexcept = default;
        ScopedLock(const ScopedLock&) = delete;
        ScopedLock& operator=(const ScopedLock&) = delete;
    };
#endif

    // @TODO: Change aliases to switch clock type globally if necessary

    // --- CLOCK SELECTION ---
#if defined(DMQ_THREAD_STDLIB) || defined(DMQ_THREAD_WIN32) || defined(DMQ_THREAD_QT) || defined(DMQ_THREAD_POSIX)
    // Windows / Linux / macOS / Qt / POSIX
    using Clock = std::chrono::steady_clock;

#elif defined(DMQ_THREAD_FREERTOS)
    // Use the custom FreeRTOS wrapper
    using Clock = dmq::os::FreeRTOSClock;

#elif defined(DMQ_THREAD_THREADX)
    // Use the custom ThreadX wrapper
    using Clock = dmq::os::ThreadXClock;

#elif defined(DMQ_THREAD_ZEPHYR)
    // Use the custom Zephyr wrapper
    using Clock = dmq::os::ZephyrClock;

#elif defined(DMQ_THREAD_CMSIS_RTOS2)
    using Clock = dmq::os::CmsisRtos2Clock;

#elif defined(DMQ_THREAD_NUTTX)
    // Use the custom NuttX wrapper
    using Clock = dmq::os::NuttXClock;

#else
    // Assuming implemented the 'g_ticks' variable
    using Clock = dmq::os::BareMetalClock;
#endif

    // --- GENERIC TYPES ---
    // Automatically adapt to the underlying Clock's traits
    using Duration = typename Clock::duration;
    using TimePoint = typename Clock::time_point;

    // --- HIGH-RESOLUTION CLOCK SELECTION ---
    /// @brief A monotonic clock for timing short spans: microseconds or better
    /// where the platform has a source, where dmq::Clock (an RTOS tick, often
    /// 1 ms) shows a sub-millisecond span as 0. The threads time ThreadStats'
    /// dispatch latency and run time with it. Its time points are a separate
    /// type from dmq::TimePoint (a different epoch): use it for durations
    /// (now() - start), not deadlines or timers. ISR-safe on every port. Source:
    /// | Port | Source |
    /// |---|---|
    /// | Desktop (stdlib, Win32, Qt, POSIX) | std::chrono::steady_clock |
    /// | FreeRTOS | ESP-IDF: esp_timer_get_time(); Win32/POSIX simulators: steady_clock; Cortex-M: tick + SysTick progress (port/os/common/SysTickInterpolation.h); else tick resolution |
    /// | ThreadX | Linux/Win32 simulation: steady_clock; Cortex-M: tick + SysTick progress; else tick resolution |
    /// | Zephyr | the hardware cycle counter (k_cycle_get_64/32) |
    /// | CMSIS-RTOS2 | the kernel system timer (osKernelGetSysTimerCount()) |
    /// | NuttX | CLOCK_MONOTONIC (dmq::Clock itself) |
    /// | Bare metal | dmq::Clock (g_ticks) |
#if defined(DMQ_THREAD_STDLIB) || defined(DMQ_THREAD_WIN32) || defined(DMQ_THREAD_QT) || defined(DMQ_THREAD_POSIX)
    using HighResClock = std::chrono::steady_clock;
#elif defined(DMQ_THREAD_FREERTOS)
    using HighResClock = dmq::os::FreeRTOSHighResClock;
#elif defined(DMQ_THREAD_THREADX)
    using HighResClock = dmq::os::ThreadXHighResClock;
#elif defined(DMQ_THREAD_ZEPHYR)
    using HighResClock = dmq::os::ZephyrHighResClock;
#elif defined(DMQ_THREAD_CMSIS_RTOS2)
    using HighResClock = dmq::os::CmsisRtos2HighResClock;
#elif defined(DMQ_THREAD_NUTTX)
    using HighResClock = dmq::os::NuttXClock;
#else
    using HighResClock = dmq::os::BareMetalClock;
#endif

    // --- THIS_THREAD (sleep_for / sleep_until / yield / GetCurrent) SELECTION ---
    // Portable equivalents of std::this_thread::sleep_for()/sleep_until()/yield()
    // for the calling thread. sleep_until() takes a dmq::TimePoint (a time
    // point of another clock doesn't compile) and wakes at that absolute time,
    // so a periodic loop (next += period; sleep_until(next)) doesn't drift by
    // its own run time; it uses the kernel's absolute wake where there is one
    // (FreeRTOS xTaskDelayUntil, CMSIS-RTOS2 osDelayUntil, Zephyr
    // K_TIMEOUT_ABS_MS, NuttX clock_nanosleep TIMER_ABSTIME). Plus
    // GetCurrent(): the dmq::IThread whose worker is the
    // calling thread, or nullptr (registered by dmq::CurrentThreadScope in
    // IThread.h). Exists so library internals that need to delay or yield
    // (e.g. RetryMonitor backoff) aren't forced to pull in a full
    // dmq::os::Thread -- which also drags in the message queue, watchdog, and
    // stats machinery -- just to sleep. Each dmq::os::Thread::Sleep() forwards
    // here too, so every port's native delay call is implemented exactly once.
    // Each port implements it in port/os/<os>/<Os>ThisThread.h.
    //
    // A class (not a "this_thread" namespace) deliberately: sample/app code
    // throughout this project does `using namespace dmq; ... using namespace
    // std;` together, and a same-named nested namespace would make unqualified
    // this_thread::sleep_for() calls in that code ambiguous against
    // std::this_thread.
#if defined(DMQ_THREAD_STDLIB) || defined(DMQ_THREAD_WIN32) || defined(DMQ_THREAD_QT) || defined(DMQ_THREAD_POSIX)
    using ThisThread = dmq::os::StdlibThisThread;
#elif defined(DMQ_THREAD_FREERTOS)
    using ThisThread = dmq::os::FreeRTOSThisThread;
#elif defined(DMQ_THREAD_THREADX)
    using ThisThread = dmq::os::ThreadXThisThread;
#elif defined(DMQ_THREAD_ZEPHYR)
    using ThisThread = dmq::os::ZephyrThisThread;
#elif defined(DMQ_THREAD_CMSIS_RTOS2)
    using ThisThread = dmq::os::CmsisRtos2ThisThread;
#elif defined(DMQ_THREAD_NUTTX)
    using ThisThread = dmq::os::NuttXThisThread;
#else
    // Bare metal (DMQ_THREAD_NONE, or no thread model defined): sleep_for()
    // busy-waits against BareMetalClock; yield() is a no-op.
    using ThisThread = dmq::os::BareMetalThisThread;
#endif

    /// @brief Policy applied when a dmq::os::Thread port's message queue is full.
    /// @details Always enforced -- a constructor's maxQueueSize == 0 is a sentinel meaning
    /// "use this port's default capacity" (dmq::DEFAULT_QUEUE_SIZE for the RTOS ports,
    /// dmq::THREAD_DESKTOP_QUEUE_SIZE for stdlib/Win32/POSIX/Qt), not "disable the cap." Every port's
    /// effective queue capacity is therefore always > 0 at runtime.
    ///   - DROP:    DispatchDelegate() discards the message and returns false at once; the drop
    ///              is reported (THREAD/QUEUE_DROPPED, and the thread's dropped handler).
    ///   - FAULT:   DispatchDelegate() triggers a system fault if the queue is full.
    ///   - TIMEOUT: DispatchDelegate() waits up to dispatchTimeout, then drops and reports it
    ///              (THREAD/QUEUE_TIMEOUT, and the thread's dropped handler).
    ///
    /// Use DROP for high-rate best-effort topics (sensor telemetry, display updates) where
    /// a stale sample is preferable to stalling the publisher. Use TIMEOUT for critical topics
    /// (commands, state transitions) where every message should be delivered if possible.
    /// FAULT is the default. Every dmq::os::Thread port aliases this single definition as
    /// dmq::os::FullPolicy so existing port-qualified references keep working.
    enum class FullPolicy { DROP, FAULT, TIMEOUT };

    /// @brief What a dmq::os::Thread does with messages still queued when ExitThread() is called.
    ///   - DRAIN:   Invoke every message queued before ExitThread(), then exit (default).
    ///   - DISCARD: Invoke only the message already running, then exit. Queued messages are
    ///              discarded without being invoked; a sender blocked on one (an async-wait
    ///              delegate) is released and sees the call fail (DelegateMsg::Cancel()).
    ///
    /// Use DISCARD for fast shutdown when pending work is disposable (telemetry, UI refresh).
    /// A thread that exits itself (ExitThread() called from its own message handler) always
    /// discards, since the thread's owner may already be destroyed.
    enum class ExitPolicy { DRAIN, DISCARD };

    /// @brief Default timeout for the TIMEOUT queue-full policy across all Thread ports.
    /// Override via DMQ_DEFAULT_DISPATCH_TIMEOUT in DelegateMQConfig.h.
    inline constexpr std::chrono::seconds DEFAULT_DISPATCH_TIMEOUT{DMQ_DEFAULT_DISPATCH_TIMEOUT};

    /// @brief Default quiet time before a Thread's idle handler runs, and between
    /// calls while its queue stays empty. See Thread::SetIdleHandler().
    /// Override via DMQ_THREAD_IDLE_INTERVAL in DelegateMQConfig.h.
    inline constexpr std::chrono::milliseconds THREAD_IDLE_INTERVAL{DMQ_THREAD_IDLE_INTERVAL};
    static_assert(DMQ_THREAD_IDLE_INTERVAL > 0, "DMQ_THREAD_IDLE_INTERVAL must be greater than zero");

    /// @brief How long a NetworkNode's or LinkNode's timer tick may stop arriving
    /// before the node reports TIMER/NOT_DRIVEN (see TickSupervisor.h). 0 = off.
    /// Override via DMQ_TIMER_STALL_TIMEOUT in DelegateMQConfig.h.
    inline constexpr std::chrono::milliseconds TIMER_STALL_TIMEOUT{DMQ_TIMER_STALL_TIMEOUT};
    static_assert(DMQ_TIMER_STALL_TIMEOUT >= 0, "DMQ_TIMER_STALL_TIMEOUT must not be negative");

    /// @brief How long RemoteDispatcher::Stop() waits for sends already queued on
    /// its network thread before closing the transports anyway.
    /// Override via DMQ_STOP_FLUSH_TIMEOUT in DelegateMQConfig.h.
    inline constexpr std::chrono::milliseconds STOP_FLUSH_TIMEOUT{DMQ_STOP_FLUSH_TIMEOUT};
    static_assert(DMQ_STOP_FLUSH_TIMEOUT >= 0, "DMQ_STOP_FLUSH_TIMEOUT must not be negative");

    /// @brief How long a wait the library can't abandon (a thread's start and exit,
    /// a queue drain, a Stop() waiting for calls on other threads) may go without
    /// progress before it reports ThreadError::WAIT_HUNG and faults; zero waits
    /// forever. See port/os/common/HangGuard.h.
    /// Override via DMQ_HANG_TIMEOUT_MS in DelegateMQConfig.h.
    inline constexpr std::chrono::milliseconds HANG_TIMEOUT{DMQ_HANG_TIMEOUT_MS};
    static_assert(DMQ_HANG_TIMEOUT_MS >= 0, "DMQ_HANG_TIMEOUT_MS must not be negative");

    /// @brief RemoteDispatcher's network thread queue capacity (FullPolicy::FAULT).
    /// Override via DMQ_REMOTE_DISPATCHER_QUEUE_SIZE in DelegateMQConfig.h.
    inline constexpr size_t REMOTE_DISPATCHER_QUEUE_SIZE = DMQ_REMOTE_DISPATCHER_QUEUE_SIZE;
    static_assert(DMQ_REMOTE_DISPATCHER_QUEUE_SIZE >= 1, "DMQ_REMOTE_DISPATCHER_QUEUE_SIZE must be at least 1");

    /// @brief How long RemoteDispatcher's receive thread waits for a message's
    /// handler to run on the network thread. Override via DMQ_REMOTE_DISPATCHER_RECV_TIMEOUT_MS.
    inline constexpr std::chrono::milliseconds REMOTE_DISPATCHER_RECV_TIMEOUT{DMQ_REMOTE_DISPATCHER_RECV_TIMEOUT_MS};
    static_assert(DMQ_REMOTE_DISPATCHER_RECV_TIMEOUT_MS >= 1, "DMQ_REMOTE_DISPATCHER_RECV_TIMEOUT_MS must be at least 1");

    /// @brief How often RemoteDispatcher's network thread checks for ACK timeouts.
    /// Override via DMQ_REMOTE_DISPATCHER_POLL_INTERVAL_MS.
    inline constexpr std::chrono::milliseconds REMOTE_DISPATCHER_POLL_INTERVAL{DMQ_REMOTE_DISPATCHER_POLL_INTERVAL_MS};
    static_assert(DMQ_REMOTE_DISPATCHER_POLL_INTERVAL_MS >= 1, "DMQ_REMOTE_DISPATCHER_POLL_INTERVAL_MS must be at least 1");

    /// @brief How long RemoteDispatcher's receive thread waits after a failed
    /// Receive(). Override via DMQ_REMOTE_DISPATCHER_RECV_RETRY_MS.
    inline constexpr std::chrono::milliseconds REMOTE_DISPATCHER_RECV_RETRY{DMQ_REMOTE_DISPATCHER_RECV_RETRY_MS};
    static_assert(DMQ_REMOTE_DISPATCHER_RECV_RETRY_MS >= 1, "DMQ_REMOTE_DISPATCHER_RECV_RETRY_MS must be at least 1");

    /// @brief How long NetworkNode::Stop() and LinkNode::Stop() wait for a
    /// Stop() (or a NetworkNode's Start() or AddPeer()) running on another
    /// thread before giving up (reported).
    /// Override via DMQ_NODE_STOP_WAIT_TIMEOUT in DelegateMQConfig.h.
    inline constexpr std::chrono::milliseconds NODE_STOP_WAIT_TIMEOUT{DMQ_NODE_STOP_WAIT_TIMEOUT};
    static_assert(DMQ_NODE_STOP_WAIT_TIMEOUT >= 0, "DMQ_NODE_STOP_WAIT_TIMEOUT must not be negative");

    // --- RESOURCE LIMITS & SBO CONFIGURATION ---

    /// @brief Max timers processed in one tick without heap allocation.
    /// Override via DMQ_MAX_TIMER_EXPIRED in delegatemqconfig.h.
    inline constexpr size_t MAX_TIMER_EXPIRED = DMQ_MAX_TIMER_EXPIRED;

    /// @brief Default number of posts a dmq::util::IsrDelegate holds until
    /// IsrDelegates::ProcessAll() takes them. Override via DMQ_ISR_DELEGATE_QUEUE_SIZE
    /// in DelegateMQConfig.h.
    inline constexpr size_t ISR_DELEGATE_QUEUE_SIZE = DMQ_ISR_DELEGATE_QUEUE_SIZE;

    /// @brief Signal Small-Buffer Optimization (SBO) count.
    /// Signals with <= this many subscribers are invoked heap-free.
    /// Override via DMQ_SIGNAL_SBO_COUNT in delegatemqconfig.h.
    inline constexpr size_t SIGNAL_SBO_COUNT = DMQ_SIGNAL_SBO_COUNT;

    /// @brief Default internal queue size (maxQueueSize == 0) for the RTOS
    /// dmq::os::Thread ports, where the backing queue primitive requires a
    /// fixed capacity at creation.
    /// Override via DMQ_DEFAULT_QUEUE_SIZE in delegatemqconfig.h.
    inline constexpr size_t DEFAULT_QUEUE_SIZE = DMQ_DEFAULT_QUEUE_SIZE;

    /// @brief Stack size of each dmq::os::Thread on the RTOS ports, in each
    /// port's native unit (FreeRTOS: words, for dynamically allocated stacks;
    /// the others: bytes).
    /// Override via DMQ_FREERTOS_STACK_WORDS, DMQ_THREADX_STACK_BYTES,
    /// DMQ_ZEPHYR_STACK_BYTES, DMQ_CMSIS_RTOS2_STACK_BYTES and
    /// DMQ_NUTTX_STACK_BYTES in delegatemqconfig.h.
    inline constexpr uint32_t FREERTOS_STACK_WORDS = DMQ_FREERTOS_STACK_WORDS;
    inline constexpr size_t THREADX_STACK_BYTES = DMQ_THREADX_STACK_BYTES;
    inline constexpr size_t ZEPHYR_STACK_BYTES = DMQ_ZEPHYR_STACK_BYTES;
    inline constexpr size_t CMSIS_RTOS2_STACK_BYTES = DMQ_CMSIS_RTOS2_STACK_BYTES;
    inline constexpr size_t NUTTX_STACK_BYTES = DMQ_NUTTX_STACK_BYTES;

    /// @brief What Thread::GetStackSize() and GetStackFreeMin() return when the
    /// port can't tell: the desktop ports, and RTOS builds without the kernel
    /// option that tracks stack use (see each port's GetStackFreeMin()).
    /// Never a real size, and never 0, which would read as an overflow.
    inline constexpr uint32_t STACK_UNKNOWN = 0xFFFFFFFFu;

    /// @brief Default dmq::os::Thread priority on the RTOS ports: FreeRTOS (-1:
    /// configMAX_PRIORITIES - 2), CMSIS-RTOS2 (an osPriority_t value), ThreadX,
    /// Zephyr (passed to K_PRIO_PREEMPT()) and NuttX (SCHED_FIFO).
    /// SetThreadPriority() overrides it per thread.
    /// Override via DMQ_FREERTOS_THREAD_PRIORITY, DMQ_CMSIS_RTOS2_THREAD_PRIORITY,
    /// DMQ_THREADX_THREAD_PRIORITY, DMQ_ZEPHYR_THREAD_PRIORITY and
    /// DMQ_NUTTX_THREAD_PRIORITY in delegatemqconfig.h.
    inline constexpr int FREERTOS_THREAD_PRIORITY = DMQ_FREERTOS_THREAD_PRIORITY;
    inline constexpr int CMSIS_RTOS2_THREAD_PRIORITY = DMQ_CMSIS_RTOS2_THREAD_PRIORITY;
    inline constexpr int THREADX_THREAD_PRIORITY = DMQ_THREADX_THREAD_PRIORITY;
    inline constexpr int ZEPHYR_THREAD_PRIORITY = DMQ_ZEPHYR_THREAD_PRIORITY;
    inline constexpr int NUTTX_THREAD_PRIORITY = DMQ_NUTTX_THREAD_PRIORITY;

    /// @brief The most detailed log level compiled in (0 none, 1 errors,
    /// 2 warnings, 3 info, 4 debug) and the longest log line in bytes with the
    /// NUL (extras/util/Log.h).
    /// Override via DMQ_LOG_LEVEL and DMQ_LOG_LINE_SIZE in delegatemqconfig.h.
    inline constexpr int LOG_LEVEL = DMQ_LOG_LEVEL;
    inline constexpr size_t LOG_LINE_SIZE = DMQ_LOG_LINE_SIZE;
    static_assert(DMQ_LOG_LINE_SIZE >= 2, "DMQ_LOG_LINE_SIZE must be at least 2 (one character and the NUL)");

    /// @brief RTOS per-task re-entrancy table capacity for dmq::ReportError()
    /// (extras/util/Error.h). Override via DMQ_MAX_ACTIVE_ERROR_HANDLERS in
    /// DelegateMQConfig.h.
    inline constexpr size_t MAX_ACTIVE_ERROR_HANDLERS = DMQ_MAX_ACTIVE_ERROR_HANDLERS;
    static_assert(DMQ_MAX_ACTIVE_ERROR_HANDLERS >= 1, "DMQ_MAX_ACTIVE_ERROR_HANDLERS must be at least 1");

    /// @brief Per-thread in-flight table capacity for dmq::util::ReplyScope
    /// (extras/util/ReplyToCaller.h). Override via DMQ_REPLY_SCOPE_MAX_THREADS in
    /// delegatemqconfig.h.
    inline constexpr size_t REPLY_SCOPE_MAX_THREADS = DMQ_REPLY_SCOPE_MAX_THREADS;
    static_assert(DMQ_REPLY_SCOPE_MAX_THREADS >= 1, "DMQ_REPLY_SCOPE_MAX_THREADS must be at least 1");

    /// @brief Native priority of each dmq::os::ThreadPriority band on the RTOS
    /// ports, least urgent first (IDLE ... TIME_CRITICAL); PRIORITY_BAND_AUTO
    /// lets the port place that band itself. Desktop ports ignore these.
    /// Override via DMQ_PRIORITY_BAND_IDLE ... DMQ_PRIORITY_BAND_TIME_CRITICAL
    /// in delegatemqconfig.h.
    inline constexpr int PRIORITY_BAND_AUTO = DMQ_PRIORITY_BAND_AUTO;
    inline constexpr int PRIORITY_BANDS[7] = {
        DMQ_PRIORITY_BAND_IDLE, DMQ_PRIORITY_BAND_LOWEST, DMQ_PRIORITY_BAND_BELOW_NORMAL,
        DMQ_PRIORITY_BAND_NORMAL, DMQ_PRIORITY_BAND_ABOVE_NORMAL, DMQ_PRIORITY_BAND_HIGHEST,
        DMQ_PRIORITY_BAND_TIME_CRITICAL };

    /// @brief Fallback queue size (maxQueueSize == 0) for the desktop
    /// stdlib/Win32 Thread ports only, which back their queue with a plain
    /// std::deque and would otherwise grow without bound if the destination
    /// thread is dead/stuck. A high-water-mark safety net, not a throughput
    /// limiter -- large enough to never interfere with normal desktop bursts.
    /// Override via DMQ_THREAD_DESKTOP_QUEUE_SIZE in delegatemqconfig.h.
    inline constexpr size_t THREAD_DESKTOP_QUEUE_SIZE = DMQ_THREAD_DESKTOP_QUEUE_SIZE;

    /// @brief Max number of threads dmq::util::ThreadMonitor tracks.
    /// Override via DMQ_MAX_MONITOR_THREADS in delegatemqconfig.h.
    inline constexpr size_t MAX_MONITOR_THREADS = DMQ_MAX_MONITOR_THREADS;
    /// @brief Same as MAX_MONITOR_THREADS.
    inline constexpr size_t MAX_WATCHDOG_THREADS = MAX_MONITOR_THREADS;

    /// @brief How often ThreadMonitor publishes. Override via DMQ_THREAD_MONITOR_PERIOD_MS.
    inline constexpr std::chrono::milliseconds THREAD_MONITOR_PERIOD{DMQ_THREAD_MONITOR_PERIOD_MS};
    static_assert(DMQ_THREAD_MONITOR_PERIOD_MS > 0, "DMQ_THREAD_MONITOR_PERIOD_MS must be greater than zero");
    /// @brief ThreadMonitor's thread queue size. Override via DMQ_THREAD_MONITOR_QUEUE_SIZE.
    inline constexpr size_t THREAD_MONITOR_QUEUE_SIZE = DMQ_THREAD_MONITOR_QUEUE_SIZE;

    /// @brief A watched thread's queue wait (and Qt's heartbeat timer) is its
    /// watchdog timeout divided by this.
    /// Override via DMQ_WATCHDOG_HEARTBEAT_DIVISOR in delegatemqconfig.h.
    inline constexpr int WATCHDOG_HEARTBEAT_DIVISOR = DMQ_WATCHDOG_HEARTBEAT_DIVISOR;
    static_assert(WATCHDOG_HEARTBEAT_DIVISOR >= 2, "DMQ_WATCHDOG_HEARTBEAT_DIVISOR must be at least 2");

    /// @brief The tick the desktop ports use for the shortest watchdog timeout
    /// (WATCHDOG_HEARTBEAT_DIVISOR + 2 ticks). RTOS ports use their kernel tick.
    /// Override via DMQ_WATCHDOG_DESKTOP_TICK_MS in delegatemqconfig.h.
    inline constexpr std::chrono::milliseconds WATCHDOG_DESKTOP_TICK{DMQ_WATCHDOG_DESKTOP_TICK_MS};
    static_assert(DMQ_WATCHDOG_DESKTOP_TICK_MS >= 1, "DMQ_WATCHDOG_DESKTOP_TICK_MS must be at least 1");

    /// @brief Seconds the Linux default FaultHandler() waits for Enter before it
    /// ends the process, only when stdin is a terminal; 0: no wait.
    /// Override via DMQ_FAULT_EXIT_WAIT_SEC in delegatemqconfig.h.
    inline constexpr uint32_t FAULT_EXIT_WAIT_SEC = DMQ_FAULT_EXIT_WAIT_SEC;
    static_assert(DMQ_FAULT_EXIT_WAIT_SEC >= 0 && DMQ_FAULT_EXIT_WAIT_SEC <= 86400, "DMQ_FAULT_EXIT_WAIT_SEC must be 0 to 86400 seconds");

    /// @brief Max threads registered for ThisThread::GetCurrent() at once on RTOS
    /// ports (see port/os/common/CurrentThreadStorage.h). Exceeding it faults.
    /// Override via DMQ_MAX_CURRENT_THREADS in delegatemqconfig.h.
    inline constexpr size_t MAX_CURRENT_THREADS = DMQ_MAX_CURRENT_THREADS;

    /// @brief Max number of remote Participants the DataBus can hold without heap allocation.
    /// Override via DMQ_MAX_PARTICIPANTS in delegatemqconfig.h.
    inline constexpr size_t MAX_PARTICIPANTS = DMQ_MAX_PARTICIPANTS;

    /// @brief Most entries xalloc_get_pool_stats() can fill: the fixed-block
    /// allocator's block sizes (11 static pools with DMQ_XALLOCATOR_STATIC_POOLS,
    /// else DMQ_XALLOCATOR_MAX_ALLOCATORS). Size an XallocPoolStats array with it.
#if defined(DMQ_XALLOCATOR_STATIC_POOLS)
    inline constexpr size_t XALLOC_MAX_POOLS = 11;
#else
    inline constexpr size_t XALLOC_MAX_POOLS = DMQ_XALLOCATOR_MAX_ALLOCATORS;
#endif

    /// @brief serialize (msg_serialize.h) limits: max string length, max container
    /// element count and max nesting depth of serialize::I objects.
    /// Override via DMQ_SERIALIZE_MAX_STRING_SIZE, DMQ_SERIALIZE_MAX_CONTAINER_SIZE
    /// and DMQ_SERIALIZE_MAX_NESTING in delegatemqconfig.h.
    inline constexpr uint16_t SERIALIZE_MAX_STRING_SIZE = DMQ_SERIALIZE_MAX_STRING_SIZE;
    inline constexpr uint16_t SERIALIZE_MAX_CONTAINER_SIZE = DMQ_SERIALIZE_MAX_CONTAINER_SIZE;
    inline constexpr size_t SERIALIZE_MAX_NESTING = DMQ_SERIALIZE_MAX_NESTING;
    static_assert(DMQ_SERIALIZE_MAX_STRING_SIZE <= 65535 && DMQ_SERIALIZE_MAX_CONTAINER_SIZE <= 65535,
        "serialize length fields are 16 bits");
    static_assert(DMQ_SERIALIZE_MAX_NESTING >= 1, "DMQ_SERIALIZE_MAX_NESTING must be at least 1");

    /// @brief Default max remote peers per NetworkNode instance (fixed allocation).
    /// Override via DMQ_NETWORK_NODE_MAX_PEERS in delegatemqconfig.h, or per-instantiation
    /// via NetworkNode's MaxPeers template parameter.
    inline constexpr size_t NETWORK_NODE_MAX_PEERS = DMQ_NETWORK_NODE_MAX_PEERS;

    /// @brief Default max in- or out-topics per NetworkNode/LinkNode instance (fixed allocation).
    /// Override via DMQ_NETWORK_NODE_MAX_TOPICS in delegatemqconfig.h, or per-instantiation
    /// via the MaxTopics template parameter.
    inline constexpr size_t NETWORK_NODE_MAX_TOPICS = DMQ_NETWORK_NODE_MAX_TOPICS;

    /// @brief Interval (ms) between TransportMonitor::Process() sweeps in NetworkNode.
    /// Override via DMQ_NETWORK_NODE_MONITOR_PERIOD_MS in delegatemqconfig.h.
    inline constexpr uint32_t NETWORK_NODE_MONITOR_PERIOD_MS = DMQ_NETWORK_NODE_MONITOR_PERIOD_MS;
    static_assert(DMQ_NETWORK_NODE_MONITOR_PERIOD_MS >= 1,
                  "DMQ_NETWORK_NODE_MONITOR_PERIOD_MS must be at least 1");

    /// @brief Default NetworkNode::Start() receive-thread watchdog timeout (ms); 0 = none.
    /// Override via DMQ_NETWORK_NODE_WATCHDOG_MS in delegatemqconfig.h, or per Start() call.
    inline constexpr uint32_t NETWORK_NODE_WATCHDOG_MS = DMQ_NETWORK_NODE_WATCHDOG_MS;
    // On the uint32_t constant: a negative macro value wraps past the limit
    static_assert(NETWORK_NODE_WATCHDOG_MS <= 0x3FFFFFFFu,
                  "DMQ_NETWORK_NODE_WATCHDOG_MS must be 0 (none) to 0x3FFFFFFF (dmq::os::WATCHDOG_MAX_TIMEOUT_MS)");

    /// @brief Default NetworkNode::Start() receive poll interval (ms).
    /// Override via DMQ_NETWORK_NODE_TICK_PERIOD_MS in delegatemqconfig.h, or per Start() call.
    inline constexpr uint32_t NETWORK_NODE_TICK_PERIOD_MS = DMQ_NETWORK_NODE_TICK_PERIOD_MS;
    static_assert(DMQ_NETWORK_NODE_TICK_PERIOD_MS >= 1,
                  "DMQ_NETWORK_NODE_TICK_PERIOD_MS must be at least 1");

    /// @brief NetworkNode receive thread's message queue capacity (FullPolicy::FAULT).
    /// Override via DMQ_NETWORK_NODE_QUEUE_SIZE in delegatemqconfig.h.
    inline constexpr size_t NETWORK_NODE_QUEUE_SIZE = DMQ_NETWORK_NODE_QUEUE_SIZE;
    static_assert(DMQ_NETWORK_NODE_QUEUE_SIZE >= 1,
                  "DMQ_NETWORK_NODE_QUEUE_SIZE must be at least 1");

    /// @brief Default interval (ms) between TransportMonitor::Process() and ServiceLink
    /// timeout sweeps in LinkNode. Override via DMQ_LINK_NODE_MONITOR_PERIOD_MS in
    /// delegatemqconfig.h, or per Start() call.
    inline constexpr uint32_t LINK_NODE_MONITOR_PERIOD_MS = DMQ_LINK_NODE_MONITOR_PERIOD_MS;
    static_assert(DMQ_LINK_NODE_MONITOR_PERIOD_MS >= 1,
                  "DMQ_LINK_NODE_MONITOR_PERIOD_MS must be at least 1");

    /// @brief Default receive poll interval (ms) in LinkNode RecvMode::INTERNAL_THREAD.
    /// Override via DMQ_LINK_NODE_RECV_POLL_PERIOD_MS in delegatemqconfig.h, or per
    /// Start() call.
    inline constexpr uint32_t LINK_NODE_RECV_POLL_PERIOD_MS = DMQ_LINK_NODE_RECV_POLL_PERIOD_MS;
    static_assert(DMQ_LINK_NODE_RECV_POLL_PERIOD_MS >= 1,
                  "DMQ_LINK_NODE_RECV_POLL_PERIOD_MS must be at least 1");

    /// @brief ServiceLink: requests in flight at once per link (fixed table).
    /// Override via DMQ_SERVICE_MAX_PENDING in delegatemqconfig.h.
    inline constexpr size_t SERVICE_MAX_PENDING = DMQ_SERVICE_MAX_PENDING;

    /// @brief ServiceLink: services per link (AddService()).
    /// Override via DMQ_SERVICE_MAX_SERVICES in delegatemqconfig.h.
    inline constexpr size_t SERVICE_MAX_SERVICES = DMQ_SERVICE_MAX_SERVICES;

    /// @brief ServiceLink: routes per link (AddRoute(), one per peer).
    /// Override via DMQ_SERVICE_MAX_ROUTES in delegatemqconfig.h.
    inline constexpr size_t SERVICE_MAX_ROUTES = DMQ_SERVICE_MAX_ROUTES;

    /// @brief Default SpyReporter send queue size (messages waiting to go to dmq-spy).
    /// Override via DMQ_SPY_REPORTER_QUEUE_SIZE in delegatemqconfig.h, or per
    /// instance via SpyReporter's constructor.
    inline constexpr size_t SPY_REPORTER_QUEUE_SIZE = DMQ_SPY_REPORTER_QUEUE_SIZE;

    /// @brief Default NodeReporter send queue size.
    /// Override via DMQ_NODE_REPORTER_QUEUE_SIZE in delegatemqconfig.h, or per
    /// instance via NodeReporter's constructor.
    inline constexpr size_t NODE_REPORTER_QUEUE_SIZE = DMQ_NODE_REPORTER_QUEUE_SIZE;

    /// @brief Signal connections NodeReporter::Watch() can hold.
    /// Override via DMQ_NODE_REPORTER_MAX_WATCHES in delegatemqconfig.h.
    inline constexpr size_t NODE_REPORTER_MAX_WATCHES = DMQ_NODE_REPORTER_MAX_WATCHES;

    /// @brief Default NodeReporter heartbeat period.
    /// Override via DMQ_NODE_REPORTER_HEARTBEAT_MS in delegatemqconfig.h, or per
    /// instance via NodeReporter::Start().
    inline constexpr std::chrono::milliseconds NODE_REPORTER_HEARTBEAT{DMQ_NODE_REPORTER_HEARTBEAT_MS};

    /// @brief Max messages drained per NetworkNode::ReceiverThread() tick.
    /// Override via DMQ_NETWORK_NODE_MAX_WORK in delegatemqconfig.h.
    inline constexpr int NETWORK_NODE_MAX_WORK = DMQ_NETWORK_NODE_MAX_WORK;

    /// @brief Default number of retries before RetryMonitor gives up on an unacknowledged message.
    /// Override via DMQ_RETRY_MONITOR_MAX_RETRIES in delegatemqconfig.h, or per-call via
    /// RetryMonitor's maxRetries constructor/Init() parameter.
    inline constexpr int RETRY_MONITOR_MAX_RETRIES = DMQ_RETRY_MONITOR_MAX_RETRIES;

    /// @brief Default per-message ACK timeout for TransportMonitor.
    /// Override via DMQ_TRANSPORT_MONITOR_TIMEOUT_SEC in delegatemqconfig.h, or per-instance
    /// via TransportMonitor's timeout constructor parameter.
    inline constexpr Duration TRANSPORT_MONITOR_TIMEOUT = std::chrono::seconds(DMQ_TRANSPORT_MONITOR_TIMEOUT_SEC);

    /// @brief How long a received sequence number counts toward duplicate detection.
    /// Override via DMQ_SEQ_HISTORY_EXPIRY_MS in delegatemqconfig.h.
    inline constexpr Duration SEQ_HISTORY_EXPIRY = std::chrono::milliseconds(DMQ_SEQ_HISTORY_EXPIRY_MS);

    /// @brief Duplicate-detection history depth per sender and remote ID
    /// (dmq::util::DuplicateFilter).
    /// Override via DMQ_SEQ_HISTORY_SIZE in delegatemqconfig.h.
    inline constexpr size_t SEQ_HISTORY_SIZE = DMQ_SEQ_HISTORY_SIZE;
    static_assert(DMQ_SEQ_HISTORY_SIZE >= 1, "DMQ_SEQ_HISTORY_SIZE must be at least 1");

    /// @brief Duplicate-detection histories per receiver (dmq::util::DuplicateFilter),
    /// one per (sender node ID, remote ID). Override via DMQ_SEQ_HISTORY_MAX_KEYS in
    /// delegatemqconfig.h.
    inline constexpr size_t SEQ_HISTORY_MAX_KEYS = DMQ_SEQ_HISTORY_MAX_KEYS;
    static_assert(DMQ_SEQ_HISTORY_MAX_KEYS >= 1, "DMQ_SEQ_HISTORY_MAX_KEYS must be at least 1");

    /// @brief Default node ID sent in every DmqHeader (0 = unset).
    /// Override via DMQ_NODE_ID in delegatemqconfig.h.
    static_assert(DMQ_NODE_ID >= 0 && DMQ_NODE_ID <= 255, "DMQ_NODE_ID must be 0-255");
    inline constexpr uint8_t NODE_ID = DMQ_NODE_ID;

    /// @brief Max number of pending messages the TransportMonitor can track.
    /// Override via DMQ_TRANSPORT_MONITOR_MAX_PENDING in delegatemqconfig.h.
    inline constexpr size_t MAX_TRANSPORT_MONITOR_PENDING = DMQ_TRANSPORT_MONITOR_MAX_PENDING;

    /// @brief Expired messages TransportMonitor::Process() handles per pass.
    /// Override via DMQ_TRANSPORT_MONITOR_BATCH_SIZE in delegatemqconfig.h.
    inline constexpr size_t TRANSPORT_MONITOR_BATCH_SIZE = DMQ_TRANSPORT_MONITOR_BATCH_SIZE;
    static_assert(DMQ_TRANSPORT_MONITOR_BATCH_SIZE >= 1, "DMQ_TRANSPORT_MONITOR_BATCH_SIZE must be at least 1");

    /// @brief Largest serialized message (payload bytes) a dmq::ByteWriter holds;
    /// writing past it fails (ERR_MESSAGE_TOO_LARGE). Override via
    /// DMQ_MAX_MESSAGE_SIZE in delegatemqconfig.h.
    inline constexpr size_t MAX_MESSAGE_SIZE = DMQ_MAX_MESSAGE_SIZE;
    static_assert(MAX_MESSAGE_SIZE > 0 && MAX_MESSAGE_SIZE <= 65535,
        "DMQ_MAX_MESSAGE_SIZE: 1 to 65535 (the message header's length is 16 bits)");

    /// @brief UDP transports: datagram buffer size (embedded ones) and receive
    /// timeouts (all).
    /// Override via DMQ_UDP_BUFFER_SIZE / DMQ_UDP_PUB_RECV_TIMEOUT_MS /
    /// DMQ_UDP_SUB_RECV_TIMEOUT_MS in delegatemqconfig.h.
    inline constexpr size_t UDP_BUFFER_SIZE = DMQ_UDP_BUFFER_SIZE;
    inline constexpr std::chrono::milliseconds UDP_PUB_RECV_TIMEOUT{ DMQ_UDP_PUB_RECV_TIMEOUT_MS };
    inline constexpr std::chrono::milliseconds UDP_SUB_RECV_TIMEOUT{ DMQ_UDP_SUB_RECV_TIMEOUT_MS };
    // 65507: the largest IPv4 UDP payload (65535 less the IP and UDP
    // headers); a datagram's size also fits lwIP's u16_t netbuf length
    static_assert(DMQ_UDP_BUFFER_SIZE > 10 && DMQ_UDP_BUFFER_SIZE <= 65507,
        "DMQ_UDP_BUFFER_SIZE must exceed the 10-byte DmqHeader and fit one IPv4 UDP datagram (65507 bytes)");

    /// @brief TCP transports (ArmLwipTcpTransport, ZephyrTcpTransport,
    /// NetXTcpTransport, LinuxTcpTransport, Win32TcpTransport): frame buffer size (header + payload), max simultaneous
    /// SERVER clients (fixed-size array, zero heap), default Receive() timeout
    /// (wait for a frame to start), and the longest a started frame may stall
    /// before the connection is dropped. Override via DMQ_TCP_BUFFER_SIZE /
    /// DMQ_TCP_MAX_CLIENTS / DMQ_TCP_RECV_TIMEOUT_MS / DMQ_TCP_FRAME_TIMEOUT_MS
    /// in DelegateMQConfig.h.
    inline constexpr size_t TCP_BUFFER_SIZE = DMQ_TCP_BUFFER_SIZE;
    inline constexpr size_t TCP_MAX_CLIENTS = DMQ_TCP_MAX_CLIENTS;
    inline constexpr std::chrono::milliseconds TCP_RECV_TIMEOUT{ DMQ_TCP_RECV_TIMEOUT_MS };
    inline constexpr std::chrono::milliseconds TCP_FRAME_TIMEOUT{ DMQ_TCP_FRAME_TIMEOUT_MS };
    /// @brief TCP send window wait before the peer is treated as dead (DMQ_TCP_SEND_TIMEOUT_MS).
    inline constexpr std::chrono::milliseconds TCP_SEND_TIMEOUT{ DMQ_TCP_SEND_TIMEOUT_MS };
    /// @brief TCP keepalive (DMQ_TCP_KEEPALIVE_IDLE_S, 0 = off; _INTERVAL_S; _COUNT).
    inline constexpr int TCP_KEEPALIVE_IDLE_S = DMQ_TCP_KEEPALIVE_IDLE_S;
    inline constexpr int TCP_KEEPALIVE_INTERVAL_S = DMQ_TCP_KEEPALIVE_INTERVAL_S;
    inline constexpr int TCP_KEEPALIVE_COUNT = DMQ_TCP_KEEPALIVE_COUNT;
    static_assert(DMQ_TCP_BUFFER_SIZE > 10 && DMQ_TCP_BUFFER_SIZE <= 65545,
        "DMQ_TCP_BUFFER_SIZE must exceed the 10-byte DmqHeader and fit 16-bit payload length");
    static_assert(DMQ_TCP_MAX_CLIENTS >= 1,
        "DMQ_TCP_MAX_CLIENTS must be at least 1");

    /// @brief NetX transports: datagrams queued per NetXUdpTransport socket
    /// (DMQ_NETX_UDP_QUEUE_MAX), connections queued on a NetXTcpTransport
    /// SERVER's port (DMQ_NETX_TCP_LISTEN_QUEUE), and a NetXTcpTransport
    /// CLIENT's connect timeout (DMQ_NETX_TCP_CONNECT_TIMEOUT_MS).
    inline constexpr unsigned NETX_UDP_QUEUE_MAX = DMQ_NETX_UDP_QUEUE_MAX;
    inline constexpr unsigned NETX_TCP_LISTEN_QUEUE = DMQ_NETX_TCP_LISTEN_QUEUE;
    inline constexpr std::chrono::milliseconds NETX_TCP_CONNECT_TIMEOUT{ DMQ_NETX_TCP_CONNECT_TIMEOUT_MS };
    static_assert(DMQ_NETX_UDP_QUEUE_MAX >= 1 && DMQ_NETX_TCP_LISTEN_QUEUE >= 1,
        "DMQ_NETX_UDP_QUEUE_MAX and DMQ_NETX_TCP_LISTEN_QUEUE must be at least 1");
    static_assert(DMQ_NETX_TCP_CONNECT_TIMEOUT_MS >= 1,
        "DMQ_NETX_TCP_CONNECT_TIMEOUT_MS must be at least 1 (0 would make Create() fail at once)");

    /// @brief Framed stream (UART) transport sizes and timeouts.
    /// Override via DMQ_UART_RX_RING_SIZE / DMQ_UART_MAX_PAYLOAD /
    /// DMQ_UART_TX_TIMEOUT_MS / DMQ_UART_FRAME_TIMEOUT_MS /
    /// DMQ_UART_RECV_TIMEOUT_MS in delegatemqconfig.h.
    inline constexpr size_t UART_RX_RING_SIZE = DMQ_UART_RX_RING_SIZE;
    inline constexpr size_t UART_MAX_PAYLOAD = DMQ_UART_MAX_PAYLOAD;
    inline constexpr std::chrono::milliseconds UART_TX_TIMEOUT{ DMQ_UART_TX_TIMEOUT_MS };
    inline constexpr std::chrono::milliseconds UART_FRAME_TIMEOUT{ DMQ_UART_FRAME_TIMEOUT_MS };
    inline constexpr std::chrono::milliseconds UART_RECV_TIMEOUT{ DMQ_UART_RECV_TIMEOUT_MS };

    /// @brief SerialTransport's max payload per frame. Override via
    /// DMQ_SERIAL_MAX_PAYLOAD in delegatemqconfig.h.
    inline constexpr size_t SERIAL_MAX_PAYLOAD = DMQ_SERIAL_MAX_PAYLOAD;

    /// @brief Shared-memory ring transport (ShmRingTransport) defaults: slots per
    /// direction, max payload per message, and the receive wait with a doorbell.
    /// Override via DMQ_SHM_SLOT_COUNT / DMQ_SHM_MAX_PAYLOAD /
    /// DMQ_SHM_RECV_TIMEOUT_MS in delegatemqconfig.h.
    inline constexpr size_t SHM_SLOT_COUNT = DMQ_SHM_SLOT_COUNT;
    inline constexpr size_t SHM_MAX_PAYLOAD = DMQ_SHM_MAX_PAYLOAD;
    inline constexpr std::chrono::milliseconds SHM_RECV_TIMEOUT{ DMQ_SHM_RECV_TIMEOUT_MS };

    /// @brief OpenAMP / Linux RPMsg transport defaults: max payload per datagram
    /// (512 - 16 RPMsg hdr - 10 DmqHeader = 486), MCU RX ring slots (power of 2),
    /// and Receive() timeout.
    /// Override via DMQ_RPMSG_MAX_PAYLOAD / DMQ_RPMSG_RX_SLOTS /
    /// DMQ_RPMSG_RECV_TIMEOUT_MS in DelegateMQConfig.h.
    inline constexpr size_t RPMSG_MAX_PAYLOAD = DMQ_RPMSG_MAX_PAYLOAD;
    inline constexpr size_t RPMSG_RX_SLOTS = DMQ_RPMSG_RX_SLOTS;
    inline constexpr std::chrono::milliseconds RPMSG_RECV_TIMEOUT{ DMQ_RPMSG_RECV_TIMEOUT_MS };
    /// @brief LinuxRpmsgTransport::Send()'s wait for room in a full vring.
    /// Override via DMQ_RPMSG_SEND_TIMEOUT_MS.
    inline constexpr std::chrono::milliseconds RPMSG_SEND_TIMEOUT{ DMQ_RPMSG_SEND_TIMEOUT_MS };
    static_assert(DMQ_RPMSG_SEND_TIMEOUT_MS >= 0, "DMQ_RPMSG_SEND_TIMEOUT_MS must not be negative");
    static_assert(DMQ_RPMSG_MAX_PAYLOAD > 0 && DMQ_RPMSG_MAX_PAYLOAD <= 65535,
        "DMQ_RPMSG_MAX_PAYLOAD must be 1 to 65535");
    static_assert(DMQ_RPMSG_RX_SLOTS >= 2 && (DMQ_RPMSG_RX_SLOTS & (DMQ_RPMSG_RX_SLOTS - 1)) == 0,
        "DMQ_RPMSG_RX_SLOTS must be a power of 2, at least 2");

    /// @brief CAN / ISO-TP transport defaults (ISO 15765-2 over Classic CAN or CAN-FD).
    /// Override via DMQ_CAN_* in DelegateMQConfig.h.
    inline constexpr size_t CAN_MAX_PAYLOAD = DMQ_CAN_MAX_PAYLOAD;
    inline constexpr std::chrono::milliseconds CAN_RECV_TIMEOUT{ DMQ_CAN_RECV_TIMEOUT_MS };
    inline constexpr uint32_t CAN_FC_TIMEOUT_MS = DMQ_CAN_FC_TIMEOUT_MS;
    inline constexpr uint32_t CAN_CF_TIMEOUT_MS = DMQ_CAN_CF_TIMEOUT_MS;
    inline constexpr uint8_t CAN_BLOCK_SIZE = DMQ_CAN_BLOCK_SIZE;
    inline constexpr uint8_t CAN_STMIN_MS = DMQ_CAN_STMIN_MS;
    /// Completed messages IsoTpTransport holds for Receive() (DMQ_CAN_RX_QUEUE_DEPTH).
    inline constexpr size_t CAN_RX_QUEUE_DEPTH = DMQ_CAN_RX_QUEUE_DEPTH;
    static_assert(DMQ_CAN_RX_QUEUE_DEPTH >= 2,
        "DMQ_CAN_RX_QUEUE_DEPTH must be at least 2 (Send() and Receive() can each complete a message)");
    static_assert(DMQ_CAN_MAX_PAYLOAD > 0 && DMQ_CAN_MAX_PAYLOAD <= 4085,
        "DMQ_CAN_MAX_PAYLOAD must be 1 to 4085 (4095 - 10-byte DmqHeader)");
    // Narrowed to uint8_t above: out of range would wrap silently (256 -> 0,
    // an unlimited block size)
    static_assert(DMQ_CAN_BLOCK_SIZE >= 0 && DMQ_CAN_BLOCK_SIZE <= 255,
        "DMQ_CAN_BLOCK_SIZE must be 0 (no limit) to 255");
    static_assert(DMQ_CAN_STMIN_MS >= 0 && DMQ_CAN_STMIN_MS <= 127,
        "DMQ_CAN_STMIN_MS must be 0 to 127 ms (the ISO-TP STmin millisecond range)");
    /// ISO-TP N_WFTmax default (DMQ_CAN_MAX_WAIT_FRAMES).
    inline constexpr uint8_t CAN_MAX_WAIT_FRAMES = DMQ_CAN_MAX_WAIT_FRAMES;
    static_assert(DMQ_CAN_MAX_WAIT_FRAMES >= 0 && DMQ_CAN_MAX_WAIT_FRAMES <= 255,
        "DMQ_CAN_MAX_WAIT_FRAMES must be 0 to 255");
    /// CAN adapter TX mailbox wait, ms (DMQ_CAN_TX_TIMEOUT_MS).
    inline constexpr uint32_t CAN_TX_TIMEOUT_MS = DMQ_CAN_TX_TIMEOUT_MS;
    /// RX ring slots per CAN adapter / demux endpoint (DMQ_CAN_RX_SLOTS).
    inline constexpr size_t CAN_RX_SLOTS = DMQ_CAN_RX_SLOTS;
    static_assert(DMQ_CAN_RX_SLOTS >= 2 && (DMQ_CAN_RX_SLOTS & (DMQ_CAN_RX_SLOTS - 1)) == 0,
        "DMQ_CAN_RX_SLOTS must be a power of 2, at least 2");

    // --- MUTEX / LOCK SELECTION ---
    // dmq::Mutex is recursive on ThreadX and Zephyr, CMSIS-RTOS2 on Zephyr
    // included (the kernel mutex always is), and not on the other ports or
    // kernels: code that locks it twice on one thread
    // works there and deadlocks elsewhere. Relock only a dmq::RecursiveMutex.
#if defined(DMQ_THREAD_STDLIB) || defined(DMQ_THREAD_WIN32) || defined(DMQ_THREAD_QT) || defined(DMQ_THREAD_POSIX)
    // Windows / Linux / macOS / Qt / POSIX
    using Mutex = std::mutex;
    using RecursiveMutex = std::recursive_mutex;
    // No ISR concept reachable from userspace on desktop OSes, and
    // Timer::ProcessTimers() is always driven from an ordinary thread here
    // in practice -- CriticalSection is just RecursiveMutex. See
    // ThreadXCriticalSection.h for what a "real" ISR-safe implementation
    // looks like on a port where it matters.
    using CriticalSection = RecursiveMutex;
    using ConditionVariable = std::condition_variable;
    template<typename T> using LockGuard = std::lock_guard<T>;
    template<typename T> using UniqueLock = std::unique_lock<T>;
    #define DMQ_HAS_CV
    #define DMQ_HAS_SEMAPHORE  // generic dmq::Semaphore (delegate/Semaphore.h) needs a real ConditionVariable

#elif defined(DMQ_THREAD_FREERTOS)
    // Use the custom FreeRTOS wrapper
    using Mutex = dmq::os::FreeRTOSMutex;
    using RecursiveMutex = dmq::os::FreeRTOSRecursiveMutex;
    // ISR-safe on real ARM Cortex-M FreeRTOS ports (auto-detects context via
    // xPortIsInsideInterrupt() and selects taskENTER_CRITICAL[_FROM_ISR]
    // accordingly); on the desktop simulator ports (POSIX/Win32) it is
    // task-context-only, since there is no real hardware interrupt to
    // detect there. See FreeRTOSCriticalSection.h for the detection details
    // and the __arm__/__ARM_ARCH scoping assumption.
    using CriticalSection = dmq::os::FreeRTOSCriticalSection;
    using ConditionVariable = dmq::os::FreeRTOSConditionVariable;
    template<typename T> using LockGuard = PortableLockGuard<T>;
    template<typename T> using UniqueLock = std::unique_lock<T>;
    #define DMQ_HAS_CV
    // dmq::Semaphore: FreeRTOS's own binary semaphore (FreeRTOSSemaphore.h),
    // not the generic ConditionVariable + Mutex class in delegate/Semaphore.h.
    // Every async-wait call creates one: one kernel object in static storage
    // instead of two from the heap, and no mutex locking in Wait()/Signal().
    using Semaphore = dmq::os::FreeRTOSSemaphore;
    #define DMQ_HAS_SEMAPHORE
    #define DMQ_HAS_NATIVE_SEMAPHORE   // delegate/Semaphore.h: don't define the generic class

#elif defined(DMQ_THREAD_THREADX)
    // Use the custom ThreadX wrapper
    using Mutex = dmq::os::ThreadXMutex;
    using RecursiveMutex = dmq::os::ThreadXRecursiveMutex;
    // Genuinely ISR-safe (interrupt masking, not a TX_MUTEX) -- see
    // ThreadXCriticalSection.h for why a real OS mutex can never be made
    // to work here, and for the narrow-use-only warnings that apply to it.
    using CriticalSection = dmq::os::ThreadXCriticalSection;
    using ConditionVariable = dmq::os::ThreadXConditionVariable;
    template<typename T> using LockGuard = PortableLockGuard<T>;
    template<typename T> using UniqueLock = std::unique_lock<T>;
    #define DMQ_HAS_CV
    // dmq::Semaphore: one native TX_SEMAPHORE (ThreadXSemaphore.h), not the
    // generic ConditionVariable + Mutex class in delegate/Semaphore.h. Every
    // async-wait call creates one: one kernel object instead of two, and no
    // mutex locking in Wait()/Signal().
    using Semaphore = dmq::os::ThreadXSemaphore;
    #define DMQ_HAS_SEMAPHORE
    #define DMQ_HAS_NATIVE_SEMAPHORE   // delegate/Semaphore.h: don't define the generic class

#elif defined(DMQ_THREAD_ZEPHYR)
    // Use the custom Zephyr wrapper
    using Mutex = dmq::os::ZephyrMutex;
    using RecursiveMutex = dmq::os::ZephyrRecursiveMutex;
    // ISR-safe (irq_lock()/irq_unlock(key), not a k_mutex) -- see
    // ZephyrCriticalSection.h.
    using CriticalSection = dmq::os::ZephyrCriticalSection;
    // No dmq::ConditionVariable port for Zephyr (no DMQ_HAS_CV), but
    // dmq::Semaphore is available via Zephyr's own native k_sem instead of
    // the generic condvar+mutex implementation -- see ZephyrSemaphore.h and
    // delegate/Semaphore.h. This is what makes DelegateAsyncWait available
    // here.
    using Semaphore = dmq::os::ZephyrSemaphore;
    #define DMQ_HAS_SEMAPHORE
    template<typename T> using LockGuard = PortableLockGuard<T>;

#elif defined(DMQ_THREAD_CMSIS_RTOS2)
    using Mutex = dmq::os::CmsisRtos2Mutex;
    using RecursiveMutex = dmq::os::CmsisRtos2RecursiveMutex;
    // ISR-safe (__disable_irq()/__enable_irq() via CMSIS-Core, bypassing
    // osMutex entirely) -- see CmsisRtos2CriticalSection.h. Verified on a
    // Cortex-M3 under QEMU (os/cmsis-rtos2, Zephyr mps2/an385), from
    // thread and ISR context.
    using CriticalSection = dmq::os::CmsisRtos2CriticalSection;
    // No dmq::ConditionVariable port for CMSIS-RTOS2 (no DMQ_HAS_CV, and no
    // native condvar primitive to build one from), but dmq::Semaphore is
    // available via osSemaphore directly instead -- see
    // CmsisRtos2Semaphore.h and delegate/Semaphore.h. This is what makes
    // DelegateAsyncWait available here.
    using Semaphore = dmq::os::CmsisRtos2Semaphore;
    #define DMQ_HAS_SEMAPHORE
    template<typename T> using LockGuard = PortableLockGuard<T>;

#elif defined(DMQ_THREAD_NUTTX)
    // Use the custom NuttX wrapper (NuttX implements real POSIX
    // pthread_mutex_t, unlike the bespoke kernel-object wrappers the other
    // RTOS ports need).
    using Mutex = dmq::os::NuttXMutex;
    using RecursiveMutex = dmq::os::NuttXRecursiveMutex;
    // ISR-safe (enter_critical_section()/leave_critical_section(): masks
    // interrupts and, under CONFIG_SMP, also takes the global lock, so it holds
    // across cores; not a pthread_mutex_t) -- see NuttXCriticalSection.h,
    // including its FLAT-vs-PROTECTED/KERNEL-build caveat.
    using CriticalSection = dmq::os::NuttXCriticalSection;
    // No dmq::ConditionVariable port for NuttX (no DMQ_HAS_CV) -- not
    // because NuttX lacks pthread_cond_t (it has a real one), but because
    // dmq::Semaphore is available via NuttX's own native sem_t instead of
    // the generic condvar+mutex implementation -- see NuttXSemaphore.h and
    // delegate/Semaphore.h. This is what makes DelegateAsyncWait available
    // here.
    using Semaphore = dmq::os::NuttXSemaphore;
    #define DMQ_HAS_SEMAPHORE
    template<typename T> using LockGuard = PortableLockGuard<T>;

#else
    // Bare metal has no threads, so no locking is required.
    // NullMutex satisfies BasicLockable; PortableLockGuard compiles to nothing meaningful.
    struct NullMutex {
        void lock() {}
        bool try_lock() { return true; }
        void unlock() {}
    };
    using Mutex = NullMutex;
    using RecursiveMutex = NullMutex;
    // Unlike Mutex/RecursiveMutex above, NullMutex would NOT be correct here:
    // bare metal still has real hardware ISRs that can preempt the main
    // loop, even with no RTOS/threads. dmq::os::BareMetalCriticalSection
    // does real interrupt masking (save/disable/restore PRIMASK), the same
    // technique BareMetalClock.h already uses.
    using CriticalSection = dmq::os::BareMetalCriticalSection;
    template<typename T> using LockGuard = PortableLockGuard<T>;
    // No DMQ_HAS_SEMAPHORE — no RTOS means no native semaphore primitive to
    // build one from either; Semaphore and DelegateAsyncWait are unavailable
    // on bare metal.
#endif
}

// Thread-safe immortal singleton helpers (depend on CriticalSection, LockGuard, ThisThread)
#include "delegate-mq/delegate/Immortal.h"
// Read-modify-write on a std::atomic without atomic RMW instructions (Cortex-M0)
#include "delegate-mq/delegate/LockedAtomic.h"

// Detect if exceptions are disabled at the compiler level
#if !defined(__cpp_exceptions)
    #ifndef DMQ_ASSERTS
        #define DMQ_ASSERTS  // Force asserts if exceptions are off
    #endif
#endif

// @TODO: Select the desired software fault handling: DMQ_ASSERTS (faults through
// FaultHandler()) or exceptions (see Port.cmake). Don't edit these macros: to
// record a fault before the default handler halts, set dmq::util::SetFaultHook();
// to replace the handler, define DMQ_CUSTOM_FAULT_HANDLER and provide
// FaultHandler(). See "Capturing the Failure" in docs/PORTING.md.
#ifdef DMQ_ASSERTS
    #include "delegate-mq/extras/util/Fault.h"
    // Use assert error handling (FaultHandler())
    #define BAD_ALLOC() DMQ_ASSERT()
#else
    #include "delegate-mq/extras/util/Fault.h"
    #include <new>
    // Use exception error handling
    #define BAD_ALLOC() throw std::bad_alloc()
#endif

// @TODO: Select the desired heap allocation (see Port.cmake).
// If DMQ_ASSERTS defined above, consider defining DMQ_ALLOCATOR to prevent
// std::list usage within delegate library from throwing a std::bad_alloc
// exception. The std_allocator calls assert if out of memory.
// DMQ_ALLOCATOR selects the fixed-block allocator (docs/BUILD.md). For no heap
// use after startup, also define DMQ_XALLOCATOR_STATIC_POOLS and size the
// pools (DMQ_XALLOC_POOL_<size>): see "No Heap After Startup" in docs/SAFETY.md.
#ifdef DMQ_ALLOCATOR
    // Use stl_allocator fixed-block allocator for dynamic storage allocation
    #include "delegate-mq/extras/allocator/xstring.h"
    #include "delegate-mq/extras/allocator/xlist.h"
    #include "delegate-mq/extras/allocator/xmap.h"
    #include "delegate-mq/extras/allocator/xset.h"
    #include "delegate-mq/extras/allocator/xqueue.h"
    #include "delegate-mq/extras/allocator/stl_allocator.h"
    #include "delegate-mq/extras/allocator/xnew.h"
    #include "delegate-mq/extras/allocator/xmake_shared.h"
#else
    #include <string>
    #include <list>
    #include <map>
    #include <set>
    #include <queue>
    #include <deque>
    #include <memory>
    #include <utility>

    // Not using xallocator; define as nothing
    #undef XALLOCATOR
    #define XALLOCATOR

    namespace dmq {
        // Use default std::allocator for dynamic storage allocation
        template <typename T>
        using stl_allocator = std::allocator<T>;

        // An alias, like xmap/xset here and xlist under DMQ_ALLOCATOR, so code
        // overloaded on std::list (e.g. msg_serialize.h) accepts it in both builds.
        template <typename T, typename Alloc = stl_allocator<T>>
        using xlist = std::list<T, Alloc>;

        typedef std::string xstring;

        // Fallback xmake_shared — uses std::make_shared when fixed-block allocator is disabled
        template <typename T, typename... Args>
        inline std::shared_ptr<T> xmake_shared(Args&&... args)
        {
            return std::make_shared<T>(std::forward<Args>(args)...);
        }

        // Fallback xnew/xdelete — use standard new/delete when fixed-block allocator is disabled
        template<typename T, typename... Args>
        inline T* xnew(Args&&... args) {
            return new(std::nothrow) T(std::forward<Args>(args)...);
        }

        template<typename T>
        inline void xdelete(T* p) {
            delete p;
        }

        // Fallback xmap/xmultimap — use std::map when fixed-block allocator is disabled
        template <typename Key, typename Value, typename Alloc = stl_allocator<std::pair<const Key, Value>>>
        using xmap = std::map<Key, Value, std::less<Key>, Alloc>;

        template <typename Key, typename Value, typename Alloc = stl_allocator<std::pair<const Key, Value>>>
        using xmultimap = std::multimap<Key, Value, std::less<Key>, Alloc>;

        // Fallback xset/xmultiset — use std::set when fixed-block allocator is disabled
        template <typename Key, typename Compare = std::less<Key>, typename Alloc = stl_allocator<Key>>
        using xset = std::set<Key, Compare, Alloc>;

        template <typename Key, typename Compare = std::less<Key>, typename Alloc = stl_allocator<Key>>
        using xmultiset = std::multiset<Key, Compare, Alloc>;

        // Fallback xqueue — use std::queue when fixed-block allocator is disabled
        template <typename T, typename Container = std::deque<T, stl_allocator<T>>>
        using xqueue = std::queue<T, Container>;
    }
#endif

// Logging: dmq::Log(), DMQ_LOG_ERR/WRN/INF/DBG and dmq::SetLogHandler(), on
// every port (extras/util/Log.h). With DMQ_LOG (spdlog, desktop) the handler
// starts as spdlog.
#include "delegate-mq/extras/util/Log.h"

// Global recoverable error hook: dmq::SetErrorHandler() / dmq::ReportError(),
// POD ErrorEvent on every port with no subsystem dependencies (extras/util/Error.h).
#include "delegate-mq/extras/util/Error.h"

// @TODO: Select the desired template optimization level.
// Enable DMQ_FORCE_OPTIMIZE_DEBUG in your build system (e.g. CMake) to force
// the compiler to aggressively inline and optimize DelegateMQ templates even
// during unoptimized Debug builds. This significantly reduces code bloat and
// call stack depth for variadic template unpacking without losing the ability
// to step-debug your application code.
//
// NOTE: This feature relies on GCC/Clang-specific pragmas. MSVC's #pragma optimize
// cannot elevate optimizations above the command-line (/Od) baseline and is mostly
// deprecated for x64 targets. Thus, this macro is a silent no-op on MSVC Windows builds.
// For GCC/Clang, this uses -Os (optimize for size) to maximize flash savings.
#ifdef DMQ_FORCE_OPTIMIZE_DEBUG
    #if defined(__GNUC__) || defined(__clang__)
        #define DMQ_OPTIMIZE_ON \
            _Pragma("GCC push_options") \
            _Pragma("GCC optimize (\"Os\")")
        #define DMQ_OPTIMIZE_OFF \
            _Pragma("GCC pop_options")
    #else
        #define DMQ_OPTIMIZE_ON
        #define DMQ_OPTIMIZE_OFF
    #endif
#else
    #define DMQ_OPTIMIZE_ON
    #define DMQ_OPTIMIZE_OFF
#endif

// dmq::ByteWriter / dmq::ByteReader: the byte buffers serializers write into and
// read from, and transports send and receive. Included last: they store an
// xstring (above). Library code gets them here, not from their own headers.
#include "ByteWriter.h"
#include "ByteReader.h"

#endif // DMQ_DELEGATE_OPT_H
