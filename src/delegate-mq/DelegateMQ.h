#ifndef DMQ_DELEGATE_MQ_H
#define DMQ_DELEGATE_MQ_H

/// @file DelegateMQ.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2025.
///
/// @brief A single-include header for the complete DelegateMQ library functionality.
///
/// @details
/// DelegateMQ is a robust C++ delegate library that enables invoking any callable function 
/// (synchronously or asynchronously) on a specific user-defined thread of control. It also 
/// supports remote function invocation over any transport protocol.
///
/// **Key Features:**
/// * **Universal Target Support:** Binds to free functions, class member functions, static functions, 
///   lambdas, and `std::function`.
/// * **Any Signature:** Handles any function signature with any number of arguments or return values.
/// * **Argument Safety:** Supports all argument types (value, pointer, pointer-to-pointer, reference) 
///   and safely marshals them across thread boundaries for asynchronous calls.
/// * **Thread Control:** Unlike `std::async` (which uses a random thread pool), DelegateMQ executes 
///   the target function on a *specific* destination thread you control.
/// * **Remote Invocation:** Capable of serializing arguments and invoking functions across network 
///   boundaries (UDP, TCP, ZeroMQ, etc.).
///
/// **Delegate Capabilities:**
/// A delegate instance behaves like a first-class object:
/// * **Copyable:** Can be copied freely.
/// * **Comparable:** Supports equality checks against other delegates or `nullptr`.
/// * **Assignable:** Can be reassigned at runtime.
/// * **Callable:** Invoked via `operator()`.
///
/// **Common Use Cases:**
/// * Asynchronous Method Invocation (AMI) on specific worker threads.
/// * Publish / Subscribe (Observer) patterns.
/// * Anonymous, thread-safe asynchronous callbacks.
/// * Event-Driven Programming architectures.
/// * Thread-Safe Asynchronous APIs.
/// * Active Object design patterns.
///
/// **Asynchronous Safety:**
/// Asynchronous variants automatically copy argument data into the event queue. This provides true 
/// 'fire and forget' functionality, ensuring that out-of-scope stack variables in the caller 
/// do not cause data races or corruption in the target thread.
///
/// **Error Handling:**
/// The `Async` and `AsyncWait` variants may throw `std::bad_alloc` if heap allocation fails during 
/// invocation. Alternatively, defining `DMQ_ASSERTS` switches error handling to assertions. 
/// All other delegate functions are `noexcept`.
///
/// **Documentation & Source:**
/// * Repository: https://github.com/DelegateMQ/DelegateMQ
/// * See `README.md`, `DETAILS.md`, and `EXAMPLES.md` for comprehensive guides.

// -----------------------------------------------------------------------------
// 0. Platform Configuration
// -----------------------------------------------------------------------------
#if defined(_WIN32) || defined(_WIN64)
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
#endif

// -----------------------------------------------------------------------------
// 1. Core Non-Thread-Safe Delegates
// (Always available: Bare Metal, FreeRTOS, Windows, Linux)
// -----------------------------------------------------------------------------
#include "delegate-mq/delegate/Delegate.h"
#include "delegate-mq/delegate/DelegateRemote.h"
#include "delegate-mq/delegate/MulticastDelegate.h"
#include "delegate-mq/delegate/UnicastDelegate.h"
#include "delegate-mq/delegate/Signal.h"

// -----------------------------------------------------------------------------
// 2. Thread-Safe Wrappers (Mutex Only)
// -----------------------------------------------------------------------------
// - FreeRTOS: Uses FreeRTOSRecursiveMutex
// - Bare Metal: Uses NullMutex
// - StdLib: Uses std::recursive_mutex
// Valid for any platform where a Mutex is defined in DelegateOpt.h
#if defined(DMQ_THREAD_STDLIB) || \
    defined(DMQ_THREAD_WIN32) || \
    defined(DMQ_THREAD_POSIX) || \
    defined(DMQ_THREAD_FREERTOS) || \
    defined(DMQ_THREAD_THREADX) || \
    defined(DMQ_THREAD_ZEPHYR) || \
    defined(DMQ_THREAD_CMSIS_RTOS2) || \
    defined(DMQ_THREAD_NUTTX) || \
    defined(DMQ_THREAD_QT) || \
    defined(DMQ_THREAD_NONE)
    #include "delegate-mq/delegate/MulticastDelegateSafe.h"
    #include "delegate-mq/delegate/UnicastDelegateSafe.h"
#endif

// -----------------------------------------------------------------------------
// 3. Asynchronous "Fire and Forget" Delegates
// -----------------------------------------------------------------------------
// - FreeRTOS: OK 
// - Bare Metal: OK (Requires you to implement IThread wrapper for Event Loop)
// - StdLib / Win32: OK
// Valid for any platform that implements the IThread interface
#if defined(DMQ_THREAD_STDLIB) || \
    defined(DMQ_THREAD_WIN32) || \
    defined(DMQ_THREAD_POSIX) || \
    defined(DMQ_THREAD_FREERTOS) || \
    defined(DMQ_THREAD_THREADX) || \
    defined(DMQ_THREAD_ZEPHYR) || \
    defined(DMQ_THREAD_CMSIS_RTOS2) || \
    defined(DMQ_THREAD_NUTTX) || \
    defined(DMQ_THREAD_QT)
    #include "delegate-mq/delegate/DelegateAsync.h"
#endif

// -----------------------------------------------------------------------------
// 4. Asynchronous "Blocking" Delegates (Wait for Result)
// -----------------------------------------------------------------------------
// Depends on Semaphore/Mutex and C++17 (std::optional).
// Valid for StdLib/Win32 (Windows/Linux), Qt, ThreadX, FreeRTOS (if C++17
// enabled), Zephyr, and CMSIS-RTOS2 -- the latter two via their native
// k_sem/osSemaphore-backed dmq::Semaphore, not the generic condvar+mutex
// implementation. DMQ_HAS_SEMAPHORE (DelegateOpt.h) is defined for exactly
// this set of ports, so it's used directly here instead of hand-copying the
// port list again.
#if defined(DMQ_HAS_SEMAPHORE)
    #include "delegate-mq/delegate/DelegateAsyncWait.h"
#endif

#if defined(DMQ_THREAD_STDLIB)
    #include "delegate-mq/port/os/stdlib/StdlibThread.h"
    #include "delegate-mq/port/os/common/ThreadMsg.h"
#elif defined(DMQ_THREAD_WIN32)
    #include "delegate-mq/port/os/win32/Win32Thread.h"
    #include "delegate-mq/port/os/common/ThreadMsg.h"
#elif defined(DMQ_THREAD_POSIX)
    #include "delegate-mq/port/os/posix/PosixThread.h"
    #include "delegate-mq/port/os/common/ThreadMsg.h"
#elif defined(DMQ_THREAD_FREERTOS)
    #include "delegate-mq/port/os/freertos/FreeRTOSThread.h"
    #include "delegate-mq/port/os/common/ThreadMsg.h"
#elif defined(DMQ_THREAD_THREADX)
    #include "delegate-mq/port/os/threadx/ThreadXThread.h"
    #include "delegate-mq/port/os/common/ThreadMsg.h"
#elif defined(DMQ_THREAD_ZEPHYR)
    #include "delegate-mq/port/os/zephyr/ZephyrThread.h"
    #include "delegate-mq/port/os/common/ThreadMsg.h"
#elif defined(DMQ_THREAD_CMSIS_RTOS2)
    #include "delegate-mq/port/os/cmsis-rtos2/CmsisRtos2Thread.h"
    #include "delegate-mq/port/os/common/ThreadMsg.h"
#elif defined(DMQ_THREAD_NUTTX)
    #include "delegate-mq/port/os/nuttx/NuttXThread.h"
    #include "delegate-mq/port/os/common/ThreadMsg.h"
#elif defined(DMQ_THREAD_QT)
    #include "delegate-mq/port/os/qt/QtThread.h"
    #include "delegate-mq/port/os/common/ThreadMsg.h"
#elif defined(DMQ_THREAD_NONE)
    // Bare metal: User must implement their own polling/interrupt logic
#else
    #warning "Thread implementation not found."
    #define DMQ_THREAD_NONE
#endif

#if !defined(DMQ_THREAD_NONE)
    #include "delegate-mq/port/os/common/WatchdogHook.h"   // dmq::os::SetWatchdogHook()
#endif

#if defined(DMQ_SERIALIZE_MSGPACK)
    #include "delegate-mq/port/serialize/msgpack/MsgpackSerializer.h"
    namespace dmq::serialization {
        template <class Sig>
        using Serializer = msgpack::Serializer<Sig>;
    }
#elif defined(DMQ_SERIALIZE_CEREAL)
    #include "delegate-mq/port/serialize/cereal/CerealSerializer.h"
    namespace dmq::serialization {
        template <class Sig>
        using Serializer = cereal::Serializer<Sig>;
    }
#elif defined(DMQ_SERIALIZE_BITSERY)
    #include "delegate-mq/port/serialize/bitsery/BitserySerializer.h"
    namespace dmq::serialization {
        template <class Sig>
        using Serializer = bitsery::Serializer<Sig>;
    }
#elif defined(DMQ_SERIALIZE_RAPIDJSON)
    #include "delegate-mq/port/serialize/rapidjson/RapidJsonSerializer.h"
    namespace dmq::serialization {
        template <class Sig>
        using Serializer = rapidjson::Serializer<Sig>;
    }
#elif defined(DMQ_SERIALIZE_SERIALIZE)
    #include "delegate-mq/port/serialize/serialize/DmqSerializer.h"
    namespace dmq::serialization {
        template <class Sig>
        using Serializer = serializer::Serializer<Sig>;
    }
#elif defined(DMQ_SERIALIZE_NONE)
    // Create a custom application-specific serializer
#else
    #warning "Serialize implementation not found."
#endif

// Raw-copy serializer, alongside whichever serializer is selected above: no
// dependencies, for peers that share an ABI (e.g. two cores over shared memory)
#include "delegate-mq/port/serialize/raw/RawSerializer.h"

#if defined(DMQ_TRANSPORT_ZEROMQ)
    #include "delegate-mq/extras/dispatcher/Dispatcher.h"
    #include "delegate-mq/port/transport/zeromq/ZeroMqTransport.h"
#elif defined(DMQ_TRANSPORT_NNG)
    #include "delegate-mq/extras/dispatcher/Dispatcher.h"
    #include "delegate-mq/port/transport/nng/NngTransport.h"
#elif defined(DMQ_TRANSPORT_WIN32_PIPE)
    #include "delegate-mq/extras/dispatcher/Dispatcher.h"
    #include "delegate-mq/port/transport/win32-pipe/Win32PipeTransport.h"
#elif defined(DMQ_TRANSPORT_WIN32_UDP)
    #include "delegate-mq/extras/dispatcher/Dispatcher.h"
    #include "delegate-mq/port/transport/win32-udp/Win32UdpTransport.h"
    #include "delegate-mq/port/transport/win32-udp/MulticastTransport.h"
#elif defined(DMQ_TRANSPORT_WIN32_TCP)
    #include "delegate-mq/extras/dispatcher/Dispatcher.h"
    #include "delegate-mq/port/transport/win32-tcp/Win32TcpTransport.h"
#elif defined(DMQ_TRANSPORT_LINUX_UDP)
    #include "delegate-mq/extras/dispatcher/Dispatcher.h"
    #include "delegate-mq/port/transport/linux-udp/LinuxUdpTransport.h"
    #include "delegate-mq/port/transport/linux-udp/MulticastTransport.h"
#elif defined(DMQ_TRANSPORT_LINUX_UDS)
    #include "delegate-mq/extras/dispatcher/Dispatcher.h"
    #include "delegate-mq/port/transport/linux-uds/LinuxUdsTransport.h"
#elif defined(DMQ_TRANSPORT_LINUX_TCP)
    #include "delegate-mq/extras/dispatcher/Dispatcher.h"
    #include "delegate-mq/port/transport/linux-tcp/LinuxTcpTransport.h"
#elif defined(DMQ_TRANSPORT_MQTT)
    #include "delegate-mq/extras/dispatcher/Dispatcher.h"
    #include "delegate-mq/port/transport/mqtt/MqttTransport.h"
#elif defined(DMQ_TRANSPORT_SERIAL_PORT)
    #include "delegate-mq/extras/dispatcher/Dispatcher.h"
    #include "delegate-mq/port/transport/serial/SerialTransport.h"
#elif defined(DMQ_TRANSPORT_ARM_LWIP_UDP)
    #include "delegate-mq/extras/dispatcher/Dispatcher.h"
    #include "delegate-mq/port/transport/arm-lwip-udp/ArmLwipUdpTransport.h"
#elif defined(DMQ_TRANSPORT_ARM_LWIP_NETCONN_UDP)
    #include "delegate-mq/extras/dispatcher/Dispatcher.h"
    #include "delegate-mq/port/transport/arm-lwip-netconn-udp/ArmLwipNetconnUdpTransport.h"
#elif defined(DMQ_TRANSPORT_ARM_LWIP_TCP)
    #include "delegate-mq/extras/dispatcher/Dispatcher.h"
    #include "delegate-mq/port/transport/arm-lwip-tcp/ArmLwipTcpTransport.h"
#elif defined(DMQ_TRANSPORT_THREADX_UDP)
    #include "delegate-mq/extras/dispatcher/Dispatcher.h"
    #include "delegate-mq/port/transport/netx-udp/NetXUdpTransport.h"
#elif defined(DMQ_TRANSPORT_THREADX_TCP)
    #include "delegate-mq/extras/dispatcher/Dispatcher.h"
    #include "delegate-mq/port/transport/netx-tcp/NetXTcpTransport.h"
#elif defined(DMQ_TRANSPORT_STM32_UART)
    #include "delegate-mq/extras/dispatcher/Dispatcher.h"
    #include "delegate-mq/port/transport/stm32-uart/Stm32UartTransport.h"
#elif defined(DMQ_TRANSPORT_ZEPHYR_UDP)
    #include "delegate-mq/extras/dispatcher/Dispatcher.h"
    #include "delegate-mq/port/transport/zephyr-udp/ZephyrUdpTransport.h"
#elif defined(DMQ_TRANSPORT_ZEPHYR_TCP)
    #include "delegate-mq/extras/dispatcher/Dispatcher.h"
    #include "delegate-mq/port/transport/zephyr-tcp/ZephyrTcpTransport.h"
#elif defined(DMQ_TRANSPORT_NONE)
    // No built-in transport. Include the interface and dispatcher so application code
    // can implement a custom ITransport and use RemoteChannel with a mock or stub.
    #include "delegate-mq/extras/dispatcher/Dispatcher.h"
    #include "delegate-mq/port/transport/common/ITransport.h"
#else
    #warning "Transport implementation not found."
#endif

// Include RemoteChannel whenever Dispatcher.h has been included (all transport
// configurations including NONE, where a mock ITransport can be supplied).
// RemoteChannel aggregates dispatcher, serializer, and stream into one object,
// mirroring how Thread aggregates async delegate wiring behind a single IThread.
#if defined(DMQ_TRANSPORT_ZEROMQ) || defined(DMQ_TRANSPORT_NNG) || \
    defined(DMQ_TRANSPORT_WIN32_PIPE) || defined(DMQ_TRANSPORT_WIN32_UDP) || \
    defined(DMQ_TRANSPORT_WIN32_TCP) || defined(DMQ_TRANSPORT_LINUX_UDP) || \
    defined(DMQ_TRANSPORT_LINUX_TCP) || defined(DMQ_TRANSPORT_LINUX_UDS) || \
    defined(DMQ_TRANSPORT_MQTT) || \
    defined(DMQ_TRANSPORT_SERIAL_PORT) || defined(DMQ_TRANSPORT_ARM_LWIP_UDP) || \
    defined(DMQ_TRANSPORT_ARM_LWIP_NETCONN_UDP) || defined(DMQ_TRANSPORT_ARM_LWIP_TCP) || \
    defined(DMQ_TRANSPORT_THREADX_UDP) || defined(DMQ_TRANSPORT_THREADX_TCP) || \
    defined(DMQ_TRANSPORT_STM32_UART) || defined(DMQ_TRANSPORT_ZEPHYR_UDP) || \
    defined(DMQ_TRANSPORT_ZEPHYR_TCP) || defined(DMQ_TRANSPORT_NONE)
    #include "delegate-mq/extras/dispatcher/RemoteChannel.h"
#endif

#include "delegate-mq/extras/util/Fault.h"
#include "delegate-mq/extras/util/ClockHelper.h"

// Timer only needs dmq::Clock/dmq::CriticalSection (both of which the
// bare-metal port -- BareMetalClock.h/BareMetalCriticalSection.h -- provides
// specifically so Timer::ProcessTimers() can be driven from a hardware ISR
// with no RTOS at all, e.g. a SysTick_Handler; see BareMetalCriticalSection.h's
// own doc comment). It has no dependency on dmq::os::Thread, so it's
// available even under DMQ_THREAD_NONE.
#include "delegate-mq/extras/util/Timer.h"

// IsrDelegate needs only dmq::CriticalSection too: every port, bare metal included
#include "delegate-mq/extras/util/IsrDelegate.h"

// SpscRing: lock-free single-producer/single-consumer ring, plain 32-bit
// atomic loads and stores only: every port, bare metal included
#include "delegate-mq/extras/util/SpscRing.h"

// DuplicateFilter: receive-side retry filter (xmap and dmq::Clock only): every port
#include "delegate-mq/extras/util/DuplicateFilter.h"

// TimerDelegate/AsyncInvoke/TransportMonitor/ThreadMonitor/RetryMonitor/
// ReliableTransport/RemoteDispatcher all take or operate on a dmq::IThread&
// (RetryMonitor/ReliableTransport indirectly, via TransportMonitor), which
// doesn't exist under DMQ_THREAD_NONE.
// RetryMonitor/ReliableTransport are listed explicitly here as first-class
// extras/util components usable directly with Participant/DataBus, independent
// of RemoteDispatcher -- the old NetworkEngine used to pull both in as a side
// effect of its own per-transport #include block, which any DelegateMQ.h
// consumer (not just RPC users) could end up silently depending on. That
// implicit path is gone now that RemoteDispatcher itself no longer knows about
// ReliableTransport (only RetryMonitor, for AttachRetryMonitor()'s signature),
// so both are pulled in explicitly instead. RemoteDispatcher itself no longer
// depends on which transport (if any) is selected -- it only ever sees
// dmq::transport::ITransport -- so unlike the old NetworkEngine it needs no
// DMQ_TRANSPORT_* guard here.
#if !defined(DMQ_THREAD_NONE)
    #include "delegate-mq/extras/util/TimerDelegate.h"
    #include "delegate-mq/extras/util/LatestDelegate.h"
    #include "delegate-mq/extras/util/ReplyToCaller.h"
    #include "delegate-mq/extras/util/OneShotTimer.h"
    #include "delegate-mq/extras/util/AsyncInvoke.h"
    #include "delegate-mq/extras/util/TransportMonitor.h"
    #include "delegate-mq/extras/util/ThreadMonitor.h"
    #include "delegate-mq/extras/util/RetryMonitor.h"
    #include "delegate-mq/extras/util/ReliableTransport.h"
    #include "delegate-mq/extras/rpc/RemoteDispatcher.h"
#endif

#if defined(DMQ_DATABUS)
    #include "delegate-mq/extras/databus/DataBus.h"
    #include "delegate-mq/extras/databus/Participant.h"
    #include "delegate-mq/extras/databus/DeadlineSubscription.h"
    #if defined(DMQ_HAS_THREADING)
        #include "delegate-mq/extras/databus/ServiceLink.h"     // request/reply on a DataBus link
    #endif
#endif

#if defined(DMQ_HAS_THREADING) && defined(DMQ_DATABUS) && defined(DMQ_DATABUS_TOOLS)
namespace dmq::util::detail {
    // Defined in ThreadMonitor.cpp; forward-declared here because ThreadMonitor.h
    // includes DelegateMQ.h before declaring class ThreadMonitor.
    void InitThreadMonitor();
} // namespace dmq::util::detail
#endif

namespace dmq {

/// @brief Optional, idempotent eager initialization of DelegateMQ's internal
/// locks and singletons.
///
/// Every library singleton and lock is already thread-safe on first use via
/// `dmq::detail::Immortal<T>` (even on `gthr-single` toolchains), so calling
/// `dmq::Init()` is optional. On embedded RTOS targets, calling it once at
/// startup eliminates lazy OS mutex creation and first-touch jitter on worker
/// tasks.
///
/// Must be called after the RTOS kernel is initialized (so OS mutexes can be
/// created):
/// - FreeRTOS: alongside task creation before `vTaskStartScheduler()` (after
///   peripheral/HAL init) or at the top of the startup task.
/// - ThreadX: inside `tx_application_define()`.
/// - CMSIS-RTOS2: after `osKernelInitialize()`.
/// - Zephyr / ESP-IDF / desktop / bare metal: at the start of `main()` /
///   `app_main()`.
inline void Init()
{
#if defined(DMQ_ALLOCATOR)
    dmq::detail::InitXallocator();
#endif
#if defined(DMQ_HAS_SEMAPHORE)
    (void)dmq::detail::AsyncWaitResultLock();
#endif
    dmq::util::InitTimestamps();
    dmq::util::Timer::Init();
    dmq::util::IsrDelegates::Init();
#if !defined(DMQ_THREAD_NONE)
    dmq::os::Thread::Init();
#endif
#if defined(DMQ_DATABUS)
    dmq::databus::DataBus::Init();
#endif
#if defined(DMQ_HAS_THREADING) && defined(DMQ_DATABUS) && defined(DMQ_DATABUS_TOOLS)
    dmq::util::detail::InitThreadMonitor();
#endif
}

} // namespace dmq

#endif
