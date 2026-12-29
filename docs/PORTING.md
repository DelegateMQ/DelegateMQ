# Porting Guide

Supported out of the box: Windows, Linux, POSIX, FreeRTOS, ThreadX, Zephyr, CMSIS-RTOS2, NuttX, Qt, and bare metal (ARM and RISC-V).

The OS ports (`src/delegate-mq/port/os`), transports (`port/transport`) and serializers (`port/serialize`) form the **DelegateMQ Abstraction Layer** (see the [layer diagram](../README.md#overview)). Porting means implementing an interface in that layer; nothing above it changes. A new port gets the same rule checks, tests and agent review as the built-in ones: see [Extending It Yourself](QUALITY.md#5-extending-it-yourself).

---

## Porting Checklist

1. **Search for `@TODO`** — marks the port-specific decisions in the source:

   | Where | Decision |
   | :--- | :--- |
   | `delegate/DelegateOpt.h` | Clock aliases; fault handling (`DMQ_ASSERTS` or exceptions); heap allocation (`DMQ_ALLOCATOR`, static pools); logging; template optimization |
   | `delegate/IThread.h`, `ISerializer.h`, `IDispatcher.h`, `port/transport/common/ITransport.h`, `ITransportMonitor.h` | Interfaces to implement for your own thread, serializer, dispatcher or transport |
   | `extras/util/Timer.h` | Where and when `ProcessTimers()` runs (step 6) |
   | `extras/allocator/xallocator.cpp` | `CHECK_ALIGNMENT`: turn on while porting to check block alignment |
   | `port/os/cmsis-rtos2/CmsisRtos2ThisThread.h`, `freertos/FreeRTOSThisThread.h` | Interrupt detection for `ThisThread::GetCurrent()` on cores the port doesn't detect yet ([Current Thread](#current-thread)) |

2. **Implement `dmq::IThread`** — needed for **asynchronous** delegates.
3. **A new OS or RTOS port** (only if none of `port/os/` fits): besides the thread, a port provides `Mutex`, `RecursiveMutex`, a semaphore (`dmq::Semaphore`: wrap the RTOS's own binary semaphore, as every RTOS port does, e.g. `FreeRTOSSemaphore.h`; each async-wait call creates and destroys one, so avoid the heap and extra locks there), a clock, the message queue its thread uses, a current-thread key ([Current Thread](#current-thread)) and `CriticalSection`. Copy the closest existing port under `port/os/<os>/` and add its `DMQ_THREAD_<OS>` selection to `DelegateOpt.h` and `Port.cmake`.
   - `CriticalSection` must use the OS's interrupt-masking primitive, never its mutex: `Timer::Start()`/`Stop()` take it from interrupts, where an RTOS mutex can't be taken. `port/os/threadx/ThreadXCriticalSection.h` is the reference.
4. **Implement `dmq::transport::ITransport`** — needed for **remote** delegates or a DataBus across processes/processors. `dmq::RemoteChannel` and DataBus `Participant` send through it; `dmq::Dispatcher` already implements `dmq::IDispatcher` on top of it.
   - Implement `dmq::ISerializer` only for a new serialization format, and `dmq::IDispatcher` only to bypass `ITransport`.
   - *Optional:* `dmq::util::TransportMonitor`, `RetryMonitor` and `ReliableTransport` add ACKs and retries over an unreliable transport.
   - See [Sample Projects](../example/sample-projects/README.md).
5. **Provide a clock** — `DelegateOpt.h` selects `dmq::Clock` per port: `std::chrono::steady_clock` on desktop, the port's own clock on an RTOS (e.g. `port/os/freertos/FreeRTOSClock.h`). Also `dmq::HighResClock` (a finer clock for timing short spans, e.g. a hardware cycle counter; the tick clock itself if there is none) and `ThisThread::sleep_until()` (the kernel's absolute delay, if it has one). `test/portable/ClockPortableTest.h` checks both.
6. **Call `dmq::util::Timer::ProcessTimers()` periodically** (main loop or a high-priority task), and `Thread::WatchdogCheckAll()` if you use [watchdogs](#watchdog-integration), feeding the MCU's [hardware watchdog](#hardware-watchdog) right after it. On an RTOS call it from a task, not an ISR (it takes OS mutexes). Only bare metal (`DMQ_THREAD_NONE`) may call it from a timer ISR, and then: connect or disconnect a timer's `OnExpired` only while that timer is stopped (a signal's subscriber list has no lock on bare metal), keep each timer to at most `DMQ_SIGNAL_SBO_COUNT` (8) subscribers (more allocate inside the ISR), and keep synchronous callbacks ISR-safe; otherwise call it from the main loop (see "Bare Metal: ProcessTimers() in an ISR" in `Timer.h`). For low power, a task can instead wait for `Timer::GetNextExpiry()` and call it only when a timer is due (see "Event-driven processing" in [llms.txt](../llms.txt)).
7. **Set build options** in `CMakeLists.txt`, e.g. `DMQ_ASSERTS`, `DMQ_ALLOCATOR` (fixed-block allocator instead of `new`/`delete`), `DMQ_FORCE_OPTIMIZE_DEBUG` (smaller debug templates). To tune constants (`DMQ_MAX_TIMER_EXPIRED`, `DMQ_DEFAULT_QUEUE_SIZE`, ...), copy `DelegateMQConfig_Template.h` into your project and set `-DDMQ_USER_CONFIG="DelegateMQConfig.h"`; defaults are in `delegate/DelegateMQConfig_Default.h`.
8. **Route faults** — to record a failure (a log, a core dump, the hung thread's PC) before the default handler halts, set `dmq::util::SetFaultHook()` and `dmq::os::SetWatchdogHook()` ([Capturing the Failure](#capturing-the-failure-watchdog-and-fault-hooks)). To replace the handlers entirely, define `DMQ_CUSTOM_FAULT_HANDLER` and provide `FaultHandler()` and `WatchdogHandler()`; don't edit `port/fault/Fault.cpp`.

---

## Embedded Systems

1. **Stack usage in debug builds.** At `-O0`, templates produce deep call stacks. Increase task stacks (e.g. 8 KB), build with `-O2`, or enable `-DDMQ_FORCE_OPTIMIZE_DEBUG=ON`.
2. **Non-blocking transport receive.** Blocking UART calls (e.g. `HAL_UART_Receive`) starve other tasks. Use an interrupt-driven ring buffer and have the receive task wait on a semaphore. The `boards/stm32-freertos` example shows this, plus static stacks and FreeRTOS configuration.
3. **From an interrupt to a thread.** An async delegate can't be invoked from an ISR: it allocates its message and takes the thread's mutex. Post through a `dmq::util::IsrDelegate` instead: `Post()` copies the arguments into a fixed ring under `CriticalSection`, and `IsrDelegates::ProcessAll()`, called from a task or the main loop, calls the target there (see `extras/util/IsrDelegate.h`).
4. **ESP-IDF.** Four things differ from mainline FreeRTOS: `StackType_t` is a byte, so `FreeRTOSThread` stack sizes (`DMQ_FREERTOS_STACK_WORDS`, `SetStackMem()`) are bytes (4096 = 4 KB, not 16 KB); `SetCoreAffinity()` takes one core or all of them (`xTaskCreatePinnedToCore()`); a task watchdog timeout only warns unless `CONFIG_ESP_TASK_WDT_PANIC=y` (see [Hardware Watchdog](#hardware-watchdog)); and include kernel headers through `port/os/freertos/FreeRTOSHeaders.h` (ESP-IDF puts them under `freertos/`). Use `lwIP` sockets through the `arm-lwip-udp` transport over Wi-Fi. On an ESP32-S3-DevKitC, flash through the native USB port if the CH343 UART port fails. See `example/sensor-node` and `boards/esp32s3-devkitc`.
5. **Transport buffer sizes.** UDP transports use `dmq::UDP_BUFFER_SIZE` (`DMQ_UDP_BUFFER_SIZE`, default 1500 bytes, sized to the Ethernet MTU so datagrams don't fragment); framed UART/serial uses `DMQ_UART_MAX_PAYLOAD` / `DMQ_UART_RX_RING_SIZE` (the PC's `SerialTransport`: `DMQ_SERIAL_MAX_PAYLOAD`), shared memory uses `DMQ_SHM_MAX_PAYLOAD`, and RPMsg uses `DMQ_RPMSG_MAX_PAYLOAD`. Lower them in `DelegateMQConfig.h` to save RAM or raise them where the link permits.
6. **Atomic `std::shared_ptr` refcounting on `arm-none-eabi-g++` + RTOS.** The Arm GNU Toolchain (including STM32CubeIDE and PlatformIO's `toolchain-gccarmnoneeabi`) ships `libstdc++` built with `--enable-threads=single` (`bits/gthr-single.h`), so `std::shared_ptr` and `std::weak_ptr` default to non-atomic `++`/`--` reference counting (`_S_single`). Under an RTOS, concurrent copies/destructions across tasks corrupt reference counts and can destroy live objects mid-flight (both inside DelegateMQ and in application code).
   - **Required fix (GCC >= 11, Cortex-M3/M4/M7/M33 with lock-free 32-bit `LDREX`/`STREX` atomics):**
     - **CMake:** call `dmq_enable_libstdcxx_atomics()` right after including `DelegateMQ.cmake` and **before** any `add_executable()`, `add_library()`, or `add_subdirectory()` that builds C++ sources. It probes the compiler for `gthr-single` (doing nothing on host/ESP-IDF/MSVC toolchains) and adds `-D__GTHREADS=1` and `src/delegate-mq/port/os/common/libstdcxx` (`<sys/single_threaded.h>`) directory-wide so **every** C++ translation unit in the image uses hardware atomic refcounts (`_S_atomic`).
     - **PlatformIO:** `library.json` registers `pio_atomic_shared_ptr.py`, which applies the same flags to the global build environment automatically when building an RTOS port with `arm-none-eabi-g++`. Set `DMQ_THREAD_*` (e.g. `-DDMQ_THREAD_FREERTOS`) in `build_flags` (not only in `DelegateMQConfig.h`) so the script can see it.
     - **Manual / STM32CubeIDE builds:** add `-D__GTHREADS=1` and `-I<dmq>/src/delegate-mq/port/os/common/libstdcxx` to the project-wide C++ compiler settings (not just DelegateMQ's files — a translation unit built without them links fine and still updates the same refcounts non-atomically).
   - **Compile-time guard and whole-image verification:** `DelegateOpt.h` fails with `#error` whenever `DMQ_HAS_THREADING` and `gthr-single` are both active without GCC >= 11, lock-free 32-bit atomics, `-D__GTHREADS=1`, and `DMQ_LIBSTDCXX_ATOMIC_SHIM` (defined by DelegateMQ's `<sys/single_threaded.h>`). To verify that no C++ translation unit in the linked firmware was missed, call `dmq_check_atomic_shared_ptr(<target>)` in CMake (runs `nm -C` as a `POST_BUILD` step and fails if any `_Lock_policy)0` symbol is present; no-op on non-`gthr-single` toolchains), or run `arm-none-eabi-nm -C firmware.elf | grep "_Lock_policy)0"` manually — it must print nothing.
   - **Unsupported / caveats:**
     - **GCC 9 / 10 (`arm-none-eabi-g++`):** `ext/atomicity.h` ignores `<sys/single_threaded.h>` and hardcodes `__gthread_active_p() == 0`; upgrade to GCC >= 11.
     - **Armv6-M (Cortex-M0/M0+, RP2040) + RTOS:** lacks `LDREX`/`STREX` (`__GCC_ATOMIC_INT_LOCK_FREE < 2`), so `_S_atomic` is unavailable; bare-metal (`DMQ_THREAD_NONE`) works normally.
     - **Single-threaded LLVM `libc++` (e.g. Arm Toolchain for Embedded / ATfE) + RTOS:** ATfE ships `libc++` built with `_LIBCPP_HAS_THREADS == 0`, which compiles `std::shared_ptr` refcounts as plain non-atomic `+= 1` / `-= 1`. `DelegateOpt.h` rejects single-threaded `libc++` under `DMQ_HAS_THREADING` with `#error`; bare-metal (`DMQ_THREAD_NONE`) works normally.
     - **Arduino IDE:** does not expose global C++ include/define overrides for `arm-none-eabi-g++` RTOS builds; use PlatformIO or CMake for STM32 + FreeRTOS.
     - **`std::atomic_load(&sp)` / `std::atomic<std::shared_ptr<T>>`:** with `-D__GTHREADS=1`, these call `_Sp_locker` symbols absent from single-threaded `libstdc++.a` and fail to link. DelegateMQ uses neither.
     - **ESP-IDF / desktop toolchains:** already build `libstdc++` with gthreads enabled and need no shim.
7. **Deterministic startup (`dmq::Init()`) and function-local statics on `gthr-single` toolchains.** `arm-none-eabi-g++` and `arm-zephyr-eabi-g++` ship `libsupc++` with single-threaded `__cxa_guard_acquire`/`__cxa_guard_release` (no mutex). DelegateMQ's own singletons and internal locks (`DataBus`, `ThreadMonitor`, `xallocator`, `Timer`, `IsrDelegates`, `DelegateAsyncWait`, OS `Thread` registries) avoid `__cxa_guard_*` via `dmq::detail::Immortal<T>`, so concurrent first use across RTOS tasks is safe out of the box.
   - **Optional `dmq::Init()`:** calling `dmq::Init()` once at startup eagerly constructs all enabled library singletons and locks so worker tasks incur zero lazy OS-mutex creation or first-touch jitter. It is idempotent and must run after the RTOS kernel is initialized: on FreeRTOS alongside task creation before `vTaskStartScheduler()` (after peripheral/HAL init) or at the top of the startup task; on ThreadX in `tx_application_define()`; on CMSIS-RTOS2 after `osKernelInitialize()`; on Zephyr/ESP-IDF at the start of `main()`/`app_main()`.
   - **Application code:** non-trivial function-local `static` objects in your own C++ code still use `libsupc++`'s single-threaded `__cxa_guard_*` on `gthr-single` toolchains. Either initialize them before starting worker tasks, or provide thread-safe `__cxa_guard_acquire`/`__cxa_guard_release` overrides in your BSP.
8. **Newlib `malloc` thread safety on FreeRTOS (`__malloc_lock` / `__malloc_unlock`).** `arm-none-eabi-gcc`'s newlib (`libc.a` / `libc_nano.a`) ships no-op malloc locks by default, so concurrent `new`/`malloc`/`printf` calls across FreeRTOS tasks can corrupt the newlib heap even when `DMQ_ALLOCATOR` handles DelegateMQ's own blocks. `FreeRTOSThread.cpp` supplies weak `__malloc_lock`/`__malloc_unlock` hooks backed by `vTaskSuspendAll()`/`xTaskResumeAll()` (guarded against pre-scheduler calls, skipped on ESP-IDF).
   - **Overrides & opt-out:** a BSP that defines strong `__malloc_lock`/`__malloc_unlock` overrides DelegateMQ's weak symbols automatically. If your BSP instead implements newlib's `__retarget_lock_*` hooks (or runs non-ESP32 multi-core FreeRTOS SMP where `vTaskSuspendAll()` only suspends one core), define `DMQ_NO_NEWLIB_MALLOC_LOCK` to omit DelegateMQ's weak hooks.

---

## Interfaces

### `dmq::IThread`

An asynchronous delegate sends its call to a target thread through `dmq::IThread`. Use a built-in `dmq::os::Thread`, or implement `IThread` on your project's own thread or event loop:

```cpp
class IThread
{
public:
    virtual ~IThread() = default;

    /// Called on the sender's thread. Queue msg to this thread; return false if not queued.
    virtual bool DispatchDelegate(std::shared_ptr<DelegateMsg> msg) = 0;

    /// Return true if the calling thread is this thread.
    virtual bool IsCurrentThread() = 0;

    /// Optional: refresh this thread's watchdog (dmq::ThisThread::ThreadCheck()).
    virtual void ThreadCheck() {}
};
```

A custom implementation needs:

1. **`DispatchDelegate()`** — post `msg` to your thread's queue (thread-safe).
2. **Invoke on your thread** — when your loop dequeues it, call `msg->GetInvoker()->Invoke(msg)` ([below](#receive-dmqdelegatemsg)).
3. **`IsCurrentThread()`** — compare the caller to your thread's ID.
4. **Cancel what you drop** — call `msg->Cancel()` on a queued message you'll never invoke, or a blocked sender waits out its timeout ([details](#dmqexitpolicy-shutdown)).
5. *Optional:* create a `dmq::CurrentThreadScope` at the top of your loop so `dmq::ThisThread::GetCurrent()` finds it ([Current Thread](#current-thread)).

Pass your object anywhere a thread is accepted, e.g. `dmq::MakeDelegate(&func, myThread)`.

#### Send `dmq::DelegateMsg`

Calling an asynchronous delegate builds a `dmq::DelegateMsg` and hands it to the target thread:

```cpp
auto thread = this->GetThread();
if (thread)
    thread->DispatchDelegate(msg);  // target thread later calls Invoke()
```

**Adding a new OS port.** Name the class `<Platform>Thread` in `port/os/<platform>/<Platform>Thread.h/.cpp` and end the header with `using Thread = <Platform>Thread;` in `namespace dmq::os`, so all code keeps using `dmq::os::Thread`. Use the shared `port/os/common/ThreadMsg.h` for queue messages (all ports but Qt); don't copy it. Give it `bool SetPriority(dmq::os::ThreadPriority band, int step = 0)`: describe the kernel's range as a `detail::PriorityBands` (`detail::SpreadPriorityBands(least, normal, most)`, or a table of named levels as on CMSIS-RTOS2) and pass `detail::PriorityToNative(bands, band, step)` to the port's native setter, which applies the config's `DMQ_PRIORITY_BAND_*` and checks the step (see [Thread Priority and Latency](#thread-priority-and-latency)).

Handle a full queue per `FullPolicy` (aliased into `dmq::os`). With a lockable queue (stdlib, Win32), check space before allocating; with an atomic RTOS queue (FreeRTOS, Zephyr, ...), allocate, send, and delete on failure.

Wrap a native queue API that takes more than a couple of calls in a small RAII class exposing `Create()`/`IsCreated()`/`Send(msg, highPriority, timeout)`/`Receive(timeout)`/`Size()`/`DrainAndDelete()`/`Destroy()`. It holds no policy: `FullPolicy`, timeouts, watchdog and stats stay in `<Platform>Thread.cpp`. Models: `FreeRTOSDelegateQueue.h`, `ThreadXDelegateQueue.h`, `CmsisRtos2DelegateQueue.h`; `ZephyrDelegateQueue.h` for a queue with no priority send.

```cpp
// stdlib / Win32 style — check under lock before allocating
bool StdlibThread::DispatchDelegate(std::shared_ptr<dmq::DelegateMsg> msg)
{
    std::unique_lock<std::mutex> lk(m_mutex);

    if (MAX_QUEUE_SIZE > 0 && m_queue.size() >= MAX_QUEUE_SIZE)
    {
        if (FULL_POLICY == FullPolicy::DROP)
            return false;  // discard — no allocation wasted

        if (FULL_POLICY == FullPolicy::FAULT)
        {
            DMQ_ASSERT_TRUE(false);
            return false;
        }

        // TIMEOUT: wait up to m_dispatchTimeout for the consumer to drain a slot
        bool hasSpace = m_cvNotFull.wait_for(lk, m_dispatchTimeout, [this]() {
            return m_queue.size() < MAX_QUEUE_SIZE || m_exit.load();
        });
        if (!hasSpace)
            return false;  // timed out — dropped
    }

    auto threadMsg = xmake_shared<ThreadMsg>(ThreadMsg::DISPATCH_DELEGATE, msg);
    m_queue.push(threadMsg);
    m_cv.notify_one();
    return true;
}

// RTOS style (e.g. FreeRTOS) — allocate first, let the queue wrapper enforce the limit
bool FreeRTOSThread::DispatchDelegate(std::shared_ptr<dmq::DelegateMsg> msg)
{
    ThreadMsg* threadMsg = new (std::nothrow) ThreadMsg(ThreadMsg::DISPATCH_DELEGATE, msg);
    if (!threadMsg) return false;

    // TIMEOUT waits up to m_dispatchTimeout; DROP and FAULT don't wait.
    // FreeRTOSToTicks() (FreeRTOSTicks.h) rounds up and saturates: every
    // port converts its timeouts through port/os/common/TickConversion.h
    TickType_t timeout = (FULL_POLICY == FullPolicy::TIMEOUT)
        ? FreeRTOSToTicks(m_dispatchTimeout)
        : 0;
    if (!m_queue.Send(threadMsg, msg->GetPriority() == dmq::Priority::URGENT, timeout))
    {
        delete threadMsg;  // queue full, dropped per policy
        return false;
    }
    return true;
}
```

#### Receive `dmq::DelegateMsg`

The target thread runs the call through the message's `dmq::IThreadInvoker` (implemented by the library):

```cpp
class IThreadInvoker
{
public:
    virtual ~IThreadInvoker() = default;

    /// Invoke the bound target function. Called on the destination thread.
    /// @return true if the function was invoked.
    virtual bool Invoke(std::shared_ptr<DelegateMsg> msg) = 0;
};
```

Your thread loop calls it for each dequeued message:

```cpp
void Thread::Process()
{
    // ...
            case ThreadMsg::DISPATCH_DELEGATE:
            {
                auto delegateMsg = msg->GetData();
                DMQ_ASSERT_TRUE(delegateMsg);

                auto invoker = delegateMsg->GetInvoker();
                DMQ_ASSERT_TRUE(invoker);

                bool success = invoker->Invoke(delegateMsg);
                DMQ_ASSERT_TRUE(success);
                break;
            }
    // ...
}
```

---

### `dmq::ISerializer`

Serializes remote delegate arguments into a `dmq::ByteWriter` (`Write()`, sender) and back from a `dmq::ByteReader` (`Read()`, receiver). On bad or missing data, call `os.setfail()` / `is.setfail()`; the remote delegate reports it as an error. Any format works, e.g. [MessagePack](https://msgpack.org/index.html); see `example/sample-projects`.

```cpp
template <class R>
struct ISerializer; // Not defined

template<class RetType, class... Args>
class ISerializer<RetType(Args...)>
{
public:
    /// Serialize args into os. Called by the sender.
    virtual ByteWriter& Write(ByteWriter& os, const Args&... args) = 0;

    /// Deserialize args from is. Called by the receiver.
    virtual ByteReader& Read(ByteReader& is, Args&... args) = 0;
};
```

---

### `dmq::IDispatcher`

Sends serialized argument bytes to a remote endpoint. `dmq::Dispatcher` implements it over any `ITransport`; implement it directly only to bypass `ITransport`. The receiver passes incoming bytes to `IRemoteInvoker::Invoke()`, which deserializes them and calls the target.

```cpp
class IDispatcher
{
public:
    virtual ~IDispatcher() = default;

    /// Send os.data() / os.size() to the remote system over any transport (UDP, TCP,
    /// serial, shared memory, ...), then empty os (os.reset()) for the next message.
    /// @param[in] id The delegate identifier shared by sender and receiver.
    virtual int Dispatch(ByteWriter& os, DelegateRemoteId id, uint16_t* outSeqNum = nullptr) = 0;
};
```

---

## Thread Implementations

Each OS port provides a `dmq::os::Thread` (`StdlibThread`, `Win32Thread`, `PosixThread`, `FreeRTOSThread`, `ThreadXThread`, `ZephyrThread`, `CmsisRtos2Thread`, `NuttXThread`, `QtThread`) with an event loop and the features below.

### Thread Priority and Latency

A dispatched delegate waits in the target thread's queue, so dispatch latency depends mostly on that thread's OS priority and scheduler wake-up time. Give time-critical work (commands, emergency stops) high-priority threads, general logic medium, and telemetry or logging low.

`SetPriority(band, step)` sets a thread's priority the same way on every port, before or after `CreateThread()`. The bands, least urgent first, are `dmq::os::ThreadPriority::IDLE`, `LOWEST`, `BELOW_NORMAL`, `NORMAL`, `ABOVE_NORMAL`, `HIGHEST` and `TIME_CRITICAL` (the Win32 names; `HIGH` and `LOW` are Arduino macros). Each port turns a band into its kernel's own number, whichever way the kernel counts:

```cpp
controlThread.SetPriority(dmq::os::ThreadPriority::ABOVE_NORMAL);
motorThread.SetPriority(dmq::os::ThreadPriority::HIGHEST, +1);   // just above other HIGHEST threads
logThread.SetPriority(dmq::os::ThreadPriority::BELOW_NORMAL);
```

| Port | Bands (IDLE ... TIME_CRITICAL) | A step of +1 |
| :--- | :--- | :--- |
| `FreeRTOSThread` | spread from `tskIDLE_PRIORITY` to `configMAX_PRIORITIES - 1` (7 levels: 0 to 6; 25 on ESP-IDF: 0, 4, 8, 12, 16, 20, 24) | one number higher |
| `ThreadXThread` | spread from `TX_MAX_PRIORITIES - 1` to 0 (32 levels: 31, 26, 21, 15, 10, 5, 0) | one number lower |
| `ZephyrThread` | the preemptible priorities, `K_LOWEST_APPLICATION_THREAD_PRIO` to `K_PRIO_PREEMPT(0)`; a step above `TIME_CRITICAL` may reach the cooperative ones (with `CONFIG_NUM_PREEMPT_PRIORITIES=0`, the bands span the cooperative ones) | one number lower |
| `CmsisRtos2Thread` | `osPriorityLow`, `osPriorityLow4`, `osPriorityBelowNormal`, `osPriorityNormal`, `osPriorityAboveNormal`, `osPriorityHigh`, `osPriorityRealtime` | the next named level (`osPriorityNormal1` ...) |
| `NuttXThread` | `SCHED_FIFO`, `SCHED_PRIORITY_MIN` to `SCHED_PRIORITY_MAX` with `NORMAL` at `SCHED_PRIORITY_DEFAULT` (1, 34, 67, 100, 151, 203, 255) | one number higher |
| `Win32Thread`, `StdlibThread` (Windows) | `THREAD_PRIORITY_IDLE` ... `THREAD_PRIORITY_TIME_CRITICAL` | ignored |
| `PosixThread`, `StdlibThread`, `QtThread` (Linux) | the thread's nice value, 19, 10, 5, 0, -5, -10, -20 | ignored |

- **A step stays within its band.** It orders threads inside a band without needing their numbers; one that would reach the next band's level, or pass the end of the range, faults (`DMQ_ASSERT`), so the bands keep their order. With few levels (FreeRTOS's 7) the bands use every level and a step has no room.
- **The project places the bands.** `DMQ_PRIORITY_BAND_IDLE` ... `DMQ_PRIORITY_BAND_TIME_CRITICAL` in `DelegateMQConfig.h` give a band's native number, e.g. to keep `HIGHEST` below an ESP-IDF Wi-Fi task or a vendor stack. Unset bands keep the port's spread. Bands out of order or outside the port's range fault on the first `SetPriority()`.
- **The native call stays.** `SetThreadPriority()` on each RTOS port takes the kernel's own number, for a thread that needs one exact level; whichever call comes last wins. Both return `false` when the kernel rejects the change on a running thread (CMSIS-RTOS2, ThreadX, NuttX), on FreeRTOS when the number is outside `0`..`configMAX_PRIORITIES-1`, and on Zephyr when it is outside the application priorities (`K_HIGHEST_APPLICATION_THREAD_PRIO`..`K_LOWEST_APPLICATION_THREAD_PRIO`); a rejected number is not kept. Before `CreateThread()` an accepted number is stored and they return `true`. A thread that never calls either keeps the port's default (`DMQ_THREADX_THREAD_PRIORITY` and the like), as before.
- **Desktop.** Raising a thread on Linux, also back to `NORMAL` after lowering it, needs `CAP_SYS_NICE` (or `RLIMIT_NICE`); without it `SetPriority()` on a running thread returns false and the thread keeps its priority. A band set before `CreateThread()` applies as the thread starts; if the OS refuses it then, the thread runs at its default priority and the refusal is reported as `THREAD/PRIORITY_REFUSED` (aux = the band) through `dmq::SetErrorHandler`. `SetPriority()` never stores a band it refused; a band refused at start stays stored, so each `CreateThread()` tries it again and reports again. macOS: any band but `NORMAL` returns false. The desktop ports ignore a step and the `DMQ_PRIORITY_BAND_*` values. `SetPriority()` may race `ExitThread()`: once the exit starts, it only stores the band for the next `CreateThread()`.
- **Tested** by `test/portable/PriorityPortableTest.h` on every port: the band arithmetic, every band set before and after `CreateThread()`, and on the single-core RTOS samples (FreeRTOS simulator, Zephyr, CMSIS-RTOS2, NuttX, and `os/freertos-bare-metal` on QEMU's Cortex-M3) that of two threads made ready together, the more urgent band runs first. The portable tests' consumer threads use `SetPriority(LOWEST)`, which replaced each sample's own priority numbers.

#### From interrupt to task

Every transport works in three layers: an interrupt (or the driver underneath) moves bytes, a task turns them into messages, and application threads use the messages. No layer busy-waits:

```text
interrupt / driver            link task                        application threads
──────────────────            ─────────                        ───────────────────
UART byte, DMA idle line ─►   ring ─give─► semaphore ─wakes─►  Receive(): frame, CRC, ACK ─►  DataBus subscribers,
CAN frame (FDCAN/bxCAN)                                                                       ServiceLink handlers
lwIP / NetX / Zephyr stack ─► socket or packet queue ─wakes─►  Receive()
                              Send() ─► TX interrupt or DMA ─► completion ─give─► Send() wakes
```

| Transport | What wakes `Receive()` | What `Send()` waits on |
| :--- | :--- | :--- |
| `Stm32UartTransport` | `Create()`: one interrupt per byte. `CreateDma()`: one per burst (idle line, half or full buffer). Either fills an `IsrByteStream` ring that gives a semaphore | the transmit-complete interrupt (`OnTxCplt()`), by interrupt or by DMA (a linked `hdmatx`) |
| `Esp32UartTransport`, `ZephyrUartTransport` | the vendor driver's interrupt-fed queue (Zephyr: or polled, without `CONFIG_UART_INTERRUPT_DRIVEN`) | the driver's TX queue; Zephyr `uart_poll_out()` busy-waits per byte |
| `IsoTpTransport` | the bus adapter: an interrupt-fed ring (`Stm32FdcanBus`/`Stm32BxcanBus` with `isrDriven`), the TWAI driver's queue, a SocketCAN `poll()` | Flow Control frames from the peer |
| TCP / UDP (lwIP, Zephyr, NetX, desktop) | the socket (the stack's own task did the interrupt-to-task step) | room in the TCP send window, at most `DMQ_TCP_SEND_TIMEOUT_MS` |
| `ShmRingTransport`, RPMsg | a doorbell (`IShmSignal`, e.g. HSEM) or the RPMsg callback giving a semaphore; without a signal, nothing (poll it) | never waits (a full ring fails the send); `LinuxRpmsgTransport` waits up to `DMQ_RPMSG_SEND_TIMEOUT_MS` |

Who calls `Receive()` is the last layer. `LinkNode` offers three ways:

| `RecvMode` | Receive thread | Idle cost | Use for |
| :--- | :--- | :--- | :--- |
| `INTERNAL_BLOCKING` | sleeps inside `Receive()` until data | none, beyond the transport's receive timeout | transports in the table above whose `Receive()` waits: the default choice on an RTOS |
| `INTERNAL_THREAD` | a timer posts a `Poll()` every `DMQ_LINK_NODE_RECV_POLL_PERIOD_MS` (5 ms) | a wake-up every 5 ms | transports whose `Receive()` returns at once (`ShmRingTransport` without a signal, any transport with `SetRecvTimeout(0)`); a receive thread that must also run other queued work or keep a watchdog |
| `EXTERNAL_POLL` | none: your task loops on `Poll()` | yours to choose | a task you already have, or one with its own stack, priority and watchdog |

Rules that keep the layers working:

- **Interrupts that call RTOS functions need a low enough priority.** On FreeRTOS for Cortex-M, the interrupt's NVIC priority number must be at or above `configLIBRARY_MAX_SYSCALL_INTERRUPT_PRIORITY` (lower urgency; 5 in the STM32 samples, whose UART, DMA and CAN interrupts use 6). One more urgent than that which gives a semaphore corrupts the kernel. Zephyr, ThreadX and CMSIS-RTOS2 have the same rule under their own names.
- **One producer per ring.** The UART and its DMA stream's interrupts feed one ring: give them the same preemption priority so neither interrupts the other. Likewise, only one interrupt per CAN bus adapter.
- **Pick the UART mode by line rate.** One interrupt per byte is about 11,500 interrupts a second at 115200 baud, which is fine. At 1 Mbaud and above, use `CreateDma()`: one interrupt per burst. Size the DMA buffer for the bytes between two events (the half-buffer event bounds it). On a Cortex-M7, keep it out of DTCM, 32-byte aligned and a multiple of 32 bytes.
- **Keep handlers short on the link task.** Work that takes time goes to its own thread (`Serve(..., &thread)`, `Subscribe(..., &thread)`), at its own priority.

#### Link threads and the network stack

A link's threads send through the network stack, so they belong **below** the stack's own tasks and above the application work that feeds them. An RTOS port's default priority is near the top (FreeRTOS: `configMAX_PRIORITIES - 2`), which puts a busy link level with, or above, the tasks it depends on:

| Platform | Network stack tasks | Port default for a `Thread` | `LinkNode` default (`NORMAL`) |
| :--- | :--- | :--- | :--- |
| ESP-IDF (25 levels) | lwIP `tcpip` 18 (`CONFIG_LWIP_TCPIP_TASK_PRIO`), Wi-Fi 23 | 23 | 12 |
| STM32 + FreeRTOS + lwIP, 7 levels (the H755 samples) | `TCPIP_THREAD_PRIO` 5 (`lwipopts.h`) | 5 | 3 |
| ThreadX + NetX Duo | the IP thread, at the priority passed to `nx_ip_create()` (often 1-3) | `DMQ_THREADX_THREAD_PRIORITY` | 15 of 32 |
| Zephyr | network RX/TX threads and work queue, cooperative or high preemptible | the port's default | the middle preemptible priority |

- **`LinkNode` sets its send and receive threads to `NORMAL` when constructed.** Call `GetSendThread()`/`GetRecvThread().SetPriority()` (or `SetThreadPriority()`) after constructing it to choose another; that call wins. `NetworkNode`, `RemoteDispatcher` and the reporters keep the port's default: set theirs the same way.
- **Handlers run at the link's priority.** DataBus subscribers given no thread (`Subscribe(..., nullptr)`) and `ServiceLink` handlers run on the link's receive thread. Keep them short, or give them their own thread (`Serve(..., &thread)`, `Subscribe(..., &thread)`), so a slow handler neither stalls the link nor runs above work it shouldn't.
- **Event-driven receive.** A transport whose `Receive()` sleeps on a semaphore or socket (`Stm32UartTransport`, `ShmRingTransport` with a signal, the TCP transports) costs nothing while idle under `RecvMode::EXTERNAL_POLL` with a task looping on `Poll()`. `INTERNAL_THREAD` instead wakes every `DMQ_LINK_NODE_RECV_POLL_PERIOD_MS` (5 ms).
- **Sending blocks the sending thread, boundedly.** `Stm32UartTransport` sleeps while the UART shifts a frame out (interrupt-driven, at most `DMQ_UART_TX_TIMEOUT_MS`); the MCU TCP transports wait at most `DMQ_TCP_SEND_TIMEOUT_MS` for the send window, then drop the connection; `IsoTpTransport` waits for Flow Control (`N_Bs`). A thread that must never wait sends through a link's send thread rather than calling the transport itself.

### Core Affinity

On a multicore CPU, `SetCoreAffinity(coreMask)`, called before `CreateThread()`, restricts a thread to a set of cores: bit 0 = core 0, bit 1 = core 1, ...; 0 (the default) = any core. A typical split puts time-critical work on one core and networking on another. Calls between threads on different cores are ordinary async delegates: on an SMP system (one OS, shared memory, such as the ESP32's two cores under ESP-IDF) they need no transport.

| Port | How |
| :--- | :--- |
| `StdlibThread`, `Win32Thread`, `PosixThread`, `QtThread` | The thread pins itself as it starts, before its start handler (`port/os/common/CoreAffinity.h`: `SetThreadAffinityMask()` on Windows, `pthread_setaffinity_np()` on Linux). macOS has no thread affinity: a non-zero mask faults there. |
| `FreeRTOSThread` | Chosen when the task is created. ESP-IDF: `xTaskCreatePinnedToCore()`, so the mask must name one core or all of them. FreeRTOS SMP (`configNUMBER_OF_CORES > 1`, `configUSE_CORE_AFFINITY = 1`): `xTaskCreateAffinitySet()` with the mask as is. Single core: only a mask that includes core 0. |
| `ThreadXThread` | ThreadX SMP (`TX_THREAD_SMP_MAX_CORES`): `tx_thread_smp_core_exclude()` with the other cores, before the thread first runs. Single core: only a mask that includes core 0. |
| `ZephyrThread` | With `CONFIG_SCHED_CPU_MASK`: the thread is created unstarted, given the mask (`k_thread_cpu_mask_clear()`/`_enable()`), then started. Without it: only a mask that includes CPU 0. |
| `CmsisRtos2Thread` | CMSIS-RTOS2 API 2.3 or later (`osThreadProcessor()` defined): `osThreadAttr_t::affinity_mask`, which a kernel without SMP may ignore. Older API: only a mask that includes core 0. |
| `NuttXThread` | `CONFIG_SMP`: `pthread_attr_setaffinity_np()` on the new thread. Otherwise: only a mask that includes core 0. |

Every thread port has it, so portable application code can call `SetCoreAffinity()` unconditionally: on a single core, 1 << 0 or 0 is always accepted.

Tested: pinning on Windows and Linux (a unit test asks a pinned thread which core runs it) and on ESP32 (`os/freertos-esp32` Test 8 under QEMU, `sensor-node` on an ESP32-S3). The multi-core paths of FreeRTOS SMP, ThreadX SMP, Zephyr, CMSIS-RTOS2 and NuttX follow each kernel's documented API but haven't run on a multi-core build yet; their single-core paths run in the test suite.

A mask the platform can't honor (a core that doesn't exist, a subset ESP-IDF can't express) faults (`DMQ_ASSERT`). `example/sensor-node` pins its threads and measures the cross-core round trip; `os/freertos-esp32`'s Test 8 checks pinning on both ESP32 cores.

### Message Queueing

`dmq::Priority::URGENT` messages run ahead of normal ones; each priority stays FIFO (Qt has no priority: one FIFO queue). NuttX uses one POSIX message queue, whose `mq_send()` priority does this natively. Every other port uses two queues (urgent and normal), always appends, and drains the urgent queue first:

- stdlib/Win32: two `std::deque`s and one condition variable. Qt: one `std::deque` (no priority) and a queued signal per message to wake the worker.
- Zephyr: two `k_msgq`s drained with `k_poll`, and a `k_sem` of free slots (`ZephyrDelegateQueue.h`).
- FreeRTOS, ThreadX, CMSIS-RTOS2: two native queues, a counting semaphore that wakes the receiver, and a second one that counts the free slots (`FreeRTOSDelegateQueue.h`).
- NuttX: one `mqd_t`, with the priority passed to `mq_send()` (`NuttXDelegateQueue.h`).

The queue size is the total across both priorities on every port: each lane can hold every message, but the free-slot count keeps the combined depth at the limit.

Don't push high-priority messages to the front of one queue (consecutive ones become LIFO), and don't rely on CMSIS-RTOS2's `msg_prio` (implementations, including Zephyr's, may ignore it).

#### dmq::FullPolicy (Back Pressure / Drop)

`dmq::FullPolicy` sets what `DispatchDelegate()` does when the queue is full. Default: `FAULT`. (Also available as `dmq::os::FullPolicy`.)

```cpp
// Fault on overflow — the thread must never lose messages
dmq::os::Thread cmdThread("CmdThread", /*maxQueueSize=*/50, dmq::FullPolicy::FAULT);

// Wait up to 2 s for a free slot, then warn and drop
dmq::os::Thread safetyThread("SafetyThread", /*maxQueueSize=*/50, dmq::FullPolicy::TIMEOUT);

// Drop stale samples rather than stall the publisher
dmq::os::Thread sensorThread("SensorThread", /*maxQueueSize=*/10, dmq::FullPolicy::DROP);
```

| Policy | Behavior | Use for |
| --- | --- | --- |
| `FAULT` *(default)* | Fault immediately | Overflow is a design error that must surface in testing |
| `TIMEOUT` | Wait up to `dispatchTimeout` (default `dmq::DEFAULT_DISPATCH_TIMEOUT`, 2 s), then warn and drop | Commands, state changes: deliver if possible, never block forever. Keep the timeout below the watchdog timeout |
| `DROP` | Discard and return at once | High-rate best-effort data (telemetry, display updates) |

`maxQueueSize = 0` (default) means the port's default size, not unbounded: `DMQ_DEFAULT_QUEUE_SIZE` (20) on RTOS ports, `DMQ_THREAD_DESKTOP_QUEUE_SIZE` (1000) on stdlib, Win32, POSIX and Qt. No queue is unbounded.

The policy applies to the whole thread. To mix drop-tolerant and loss-intolerant subscribers, use separate threads.

#### dmq::ExitPolicy (Shutdown)

`dmq::ExitPolicy` sets what `ExitThread()` does with queued messages. It's passed per call, so a thread can drain on normal shutdown and discard on an emergency stop. (Also available as `dmq::os::ExitPolicy`.)

```cpp
workerThread.ExitThread();                          // DRAIN (default)
workerThread.ExitThread(dmq::ExitPolicy::DISCARD);  // fast shutdown
```

- **`DRAIN`** *(default)*: run every queued message, then exit. `ExitThread()` returns when they've run.
- **`DISCARD`**: finish the running message; discard the rest.

Discarded messages are **canceled** (`DelegateMsg::Cancel()`): a sender blocked on one (e.g. `MakeDelegate(func, thread, WAIT_INFINITE)`) is released and sees the call fail. This covers every message dropped at exit.

A thread that exits itself (`ExitThread()` from its own handler) always discards, since its owner may already be gone.

With `DRAIN`, queued messages still run during shutdown, so call `ExitThread()` **before** destroying the objects they target, or use `DISCARD`.

**Custom `IThread`:** call `msg->Cancel()` on any queued message you drop without invoking (at exit, or on overflow after accepting it). `port/os/common/ThreadMsg.h` provides `CancelThreadMsg()` and `CancelAll()`.

### Start, Exit and Idle Handlers

Run application code on the worker thread at start, exit and idle:

```cpp
dmq::os::Thread worker("Worker");
worker.SetStartHandler(dmq::MakeDelegate([] { /* per-thread setup */ }));
worker.SetExitHandler(dmq::MakeDelegate([] { /* undo the setup */ }));
worker.SetIdleHandler(dmq::MakeDelegate([] { /* background work */ }), std::chrono::milliseconds(50));
worker.CreateThread();
```

- **Start**: runs before any message; `CreateThread()` returns after it. For per-thread setup (COM init, runtime attach, thread-locals, CPU affinity). On an RTOS, a thread created before the scheduler starts runs it when the scheduler starts, still before any message.
- **Exit**: runs after the last message on every exit path; `ExitThread()` returns after it. On a self-exit the `Thread` object may already be destroyed, so don't touch it.
- **Idle**: runs once the queue has been empty for the interval, then every interval while it stays empty ("quiet for N ms", not a fixed rate; use `dmq::util::Timer` for that). A queue that never empties doesn't starve it: after 2 intervals without a run, it runs between two messages. Default interval `DMQ_THREAD_IDLE_INTERVAL` (100 ms). Stops once `ExitThread()` is requested.

Set handlers only while the thread isn't running (setting one on a running thread faults). They run again on each `CreateThread()`.

**Hang limit:** `CreateThread()` waiting for the start handler and `ExitThread()` waiting for the thread fault after `DMQ_HANG_TIMEOUT_MS` (30 s) without progress, with `THREAD/WAIT_HUNG` naming the thread and the wait (`dmq::HangWait`). A finished message restarts the limit. A port bounds them with `port/os/common/HangGuard.h`: each native wait is timed (`HangStep()`, at most 1 s, which a 16-bit tick holds), loops against a `HangDeadline` fed the thread's message counter (a 32-bit plain store, no read-modify-write), and calls `DMQ_HUNG_WAIT(name, what)` once it expires, after releasing any lock it holds (the error and log handlers may lock). A bounded exit send that can't get in faults as `EXIT_SEND` rather than falling through to a second wait at the exit signal. `ThreadExitGuard` takes the counter too and advances it just before the exit handler, so the handler gets a full limit of its own (not on a self-exit that may have freed the `Thread`). Reference: `port/os/freertos/FreeRTOSThread.cpp`.

**Porting:** use `port/os/common/ThreadHooks.h`. `ThreadExitGuard` runs the exit handler on every return path (`Fire()` runs it early, e.g. before signalling `ExitThread()`); `ThreadIdleTimer` bounds each queue wait and tracks when idle is due. Reference: `port/os/stdlib/StdlibThread.cpp`.

### Start Gate (Synchronized Start)

A thread runs as soon as `CreateThread()` returns, so messages sent before other threads or subscriptions exist can be lost or reordered. An optional `dmq::os::StartGate` holds threads until one "go":

```cpp
dmq::os::StartGate gate;
sensors.SetStartGate(&gate);    // before CreateThread()
network.SetStartGate(&gate);
sensors.CreateThread();         // ready, holding at the gate
network.CreateThread();
// ... subscribe, connect; messages dispatched now wait in the queues ...
gate.Open();                    // every held thread starts together
```

- **Ready but held:** `CreateThread()` runs the start handler and returns, so others can dispatch to the thread; it runs nothing (not even high priority) until `Open()`. Keep start handlers to local setup.
- **No blocking calls to a held thread** before `Open()`: an async-wait delegate times out (or hangs with `WAIT_INFINITE`).
- **`Open()` is permanent** until `Close()`; threads created after it pass straight through. A gate never opened holds its threads until they exit.
- **Exit while held:** queued messages are canceled, as with `DISCARD`.
- **Watchdog** starts when the gate opens, as the thread's loop starts.
- **Lifetime:** the gate may be destroyed right after `Open()` (e.g. a local); destroying it while a thread is held faults. Call `SetStartGate(nullptr)` before re-creating a thread whose gate is gone. On an RTOS, construct it after the RTOS heap is available (not as a global) and don't destroy it before the scheduler starts.

On FreeRTOS, creating every thread before `vTaskStartScheduler()` gives the same effect at boot without a gate.

**Supported** on every thread port; not bare metal. `DMQ_HAS_START_GATE` (`delegate/DelegateSelect.h`) is defined where it exists. Example: `System::Initialize()` in `example/cellutron/controller/system/System.cpp`.

**Porting:** hold a `dmq::os::StartGateClient m_startGate` (`port/os/common/StartGate.h`):

- `SetStartGate()` → `m_startGate.Set(gate)`.
- `CreateThread()`: call `OnCreate()` before creating the thread, `OnCreateFailed()` if creation fails.
- Worker entry, after signalling `CreateThread()` and before the loop: if `Enabled()`, call `Wait(m_exit)`, then `Passed()`. `Wait()` returns `true` if opened (even with an exit pending, so `DRAIN` still runs), `false` if exiting while held; then return without running messages.
- `ExitThread()`: call `Wake()` after setting the exit flag.

References: `StdlibThread.cpp`; `FreeRTOSThread.cpp` for a port whose exit send can block on a full queue. Portable tests: `test/portable/` (`StartGatePortableTest.h`, and `PortableTests.h`, which every OS port sample runs).

### Watchdog Integration

Every `dmq::os::Thread` port supports an optional watchdog, enabled by passing a timeout:

```cpp
thread.CreateThread(std::chrono::seconds(2));  // fault if thread stalls > 2s
```

There's no timer or extra thread. The application calls the static `Thread::WatchdogCheckAll()` periodically (e.g. every 100 ms); `ProcessTimers()` doesn't. It checks each watched thread's heartbeat and calls `WatchdogHandler()` (fault by default) if it's older than the timeout.

Watching starts when the worker's loop starts, after its start handler and start gate. The loop stamps the heartbeat after every queue wait and before each message, idle handler and exit handler, so each gets the full timeout. With a watchdog set, its queue wait is at most timeout / `DMQ_WATCHDOG_HEARTBEAT_DIVISOR` (default 4; Qt uses a timer), so an idle thread still stamps it without any messages.

The timeout must be at least `DMQ_WATCHDOG_HEARTBEAT_DIVISOR + 2` kernel ticks (60 ms on a 100 Hz tick; the desktop ports use a 16 ms tick, `DMQ_WATCHDOG_DESKTOP_TICK_MS`, so 96 ms), and at most `dmq::os::WATCHDOG_MAX_TIMEOUT_MS` (about 12.4 days); outside that, or negative, `CreateThread()` faults. Zero or `std::nullopt` means no watchdog.

```
Application watchdog task (highest priority)
   │
   └─ Thread::WatchdogCheckAll() every ~100 ms
        └─ under the list lock, per registered thread: heartbeat older than timeout?
             └─ yes → watchdog hook, if set (every expired thread)
        └─ lock released; any expired → WatchdogHandler() once (never returns)

worker loop (watched from its start, after the start handler and gate)
   queue wait (at most timeout / divisor)      ← loops even when idle
   heartbeat = now                             ← after every wait
   process message (or the idle handler), loop back
```

**Porting:** a thread port holds a `dmq::os::detail::ThreadWatchdog m_watchdog` (`port/os/common/ThreadWatchdog.h`, whose header lists the calls): `Arm(detail::WatchdogTimeoutMs(timeout, tick))` in `CreateThread()` and `Disarm()` in `ExitThread()` and on a failed create, both under the watchdog list lock; `LoopStarted()` before the loop; `Beat()` after each queue wait and before each handler; `HeartbeatWait()` (through `ThreadIdleTimer::WaitTimeUs()` and the port's round-up tick conversion) as the longest queue wait; `ThreadCheck() override { m_watchdog.Beat(); }`. Its `WatchdogCheckAll()` feeds each thread whose `Expired()` is true to a `dmq::os::detail::WatchdogReport` (`port/os/common/WatchdogHook.h`) under the lock, then calls `Finish()` after releasing it. That's what calls the watchdog hook for every expired thread and `WatchdogHandler()` once. Reference: `StdlibThread.cpp`; an RTOS with kernel ticks: `FreeRTOSThread.cpp`.

#### Priority Requirement — Critical on Single-Core RTOS

On a single-core RTOS, a CPU-spinning thread starves lower-priority tasks, including the one calling `WatchdogCheckAll()`:

| Failure mode | `WatchdogCheckAll()` priority |
|:---|:---|
| Deadlocked thread | Any (it doesn't use CPU) |
| Idle thread | Any (its loop still cycles) |
| CPU-spinning runaway | **Higher** than the watched thread |

`WatchdogCheckAll()` takes an OS mutex, so it can't run in an ISR. Call it from the system's highest-priority task, which can also call `Timer::ProcessTimers()`:

```cpp
// FreeRTOS example: dedicated watchdog task at highest priority
void WatchdogTask(void*)
{
    while (true)
    {
        dmq::os::Thread::WatchdogCheckAll();
        vTaskDelay(pdMS_TO_TICKS(100));  // check every 100 ms
    }
}

// At startup — assign priority above all worker threads
xTaskCreate(WatchdogTask, "Watchdog", 512, nullptr, configMAX_PRIORITIES - 1, nullptr);
```

`example/cellutron` calls it from each node's main loop (stdlib, FreeRTOS and ThreadX).

#### Watchdog Limitations

1. **Long handlers trip it.** A handler running longer than the timeout fires the watchdog (the thread really is unresponsive). For legitimately long work, call `ThreadCheck()` inside the handler (`dmq::ThisThread::ThreadCheck()` from code that doesn't know its thread) or raise the timeout. `LinkNode::SetReconnect()`'s `reopen` runs on the send thread: give its connect a timeout shorter than the watchdog's, or call `dmq::ThisThread::ThreadCheck()` between attempts.
2. **The checker must stay alive.** If the `WatchdogCheckAll()` task stalls, nothing is checked. Run it at highest priority, and feed a hardware watchdog right after it returns (see [Hardware Watchdog](#hardware-watchdog)).
3. **Priority** — see the table above.

#### Hardware Watchdog

The software watchdog knows whether every watched thread is alive; a hardware watchdog (STM32 IWDG, the ESP-IDF task watchdog, nRF WDT) resets the MCU when it isn't fed in time. Feed the hardware watchdog right after `WatchdogCheckAll()` returns, and nowhere else:

```cpp
// FreeRTOS + STM32 HAL: the highest-priority task
void WatchdogTask(void*)
{
    for (;;)
    {
        dmq::os::Thread::WatchdogCheckAll();   // a hung thread: WatchdogHandler() never returns
        HAL_IWDG_Refresh(&hiwdg);              // reached only when every watched thread is alive
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}
```

No helper is needed: `WatchdogHandler()` is `[[noreturn]]`. When a thread hangs, the default handler prints `WATCHDOG EXPIRED: <thread>` and loops forever, the feed is never reached again, and the hardware watchdog resets the MCU. A custom handler (`DMQ_CUSTOM_FAULT_HANDLER`) must not return either: record what it needs (the thread name, in RAM that survives a reset or in flash), then loop or reset. Leaving the reset to the hardware watchdog gives one reset path and a reset-cause flag that says "watchdog".

The pair also catches what the software watchdog alone can't: the checker task itself stalling or starved, a dead scheduler, interrupts left disabled, a fault handler that spins.

**Rules:**

1. **Feed in one place only: after `WatchdogCheckAll()`.** Never from an ISR, SysTick, a timer callback or the idle hook: those keep running when every task is dead, and the hardware watchdog would then never fire.
2. **Timing.** With a check period P (100 ms above), a hardware timeout H and a thread watchdog timeout T: H must exceed P plus its worst-case jitter (H ≥ 3P is a comfortable margin). T doesn't constrain H. A hung thread resets the MCU within about T + P + H.
3. **Start it late, or keep startup short.** An IWDG can't be stopped once started. Start it once the watchdog task runs, or make sure everything before the first feed (flash erase, network bring-up) fits in H.
4. **Freeze it in the debugger.** A breakpoint stops the feed task but not the IWDG, so the board resets under the debugger. On STM32: `__HAL_DBGMCU_FREEZE_IWDG()` at startup.
5. **Low power.** The IWDG keeps counting in Stop mode and can't be turned off, so the CPU can't sleep longer than H without waking to feed it. The watchdog task wakes every P, and each watched thread loops every T / `DMQ_WATCHDOG_HEARTBEAT_DIVISOR` (4) even when idle; both bound how long tickless idle can sleep (see "Event-driven processing" in [llms.txt](../llms.txt)). For a battery device, choose long periods: an STM32 IWDG reaches about 32 s (LSI, prescaler 256).
6. **Read the reset cause at boot**, to log or report that a watchdog reset happened: STM32 `__HAL_RCC_GET_FLAG(RCC_FLAG_IWDGRST)`, then `__HAL_RCC_CLEAR_RESET_FLAGS()`; ESP-IDF `esp_reset_reason()` (`ESP_RST_TASK_WDT`, `ESP_RST_INT_WDT`, `ESP_RST_WDT`).

**The feed call per platform** (the application's, not DelegateMQ's: the library has no vendor HAL calls):

| Platform | Feed after `WatchdogCheckAll()` |
|---|---|
| STM32 HAL / LL | `HAL_IWDG_Refresh(&hiwdg)` / `LL_IWDG_ReloadCounter(IWDG)` |
| ESP-IDF | `esp_task_wdt_reset()`, after `esp_task_wdt_add(nullptr)` in the watchdog task. Set `CONFIG_ESP_TASK_WDT_PANIC=y`: without it, a task watchdog timeout only prints a warning. |
| nRF5 | `NRF_WDT->RR[0] = WDT_RR_RR_Reload;` |
| Zephyr | `wdt_feed(wdt_dev, channel_id)` |

```cpp
// ESP-IDF: the watchdog task feeds the task watchdog (TWDT)
void WatchdogTask(void*)
{
    esp_task_wdt_add(nullptr);
    for (;;)
    {
        dmq::os::Thread::WatchdogCheckAll();
        esp_task_wdt_reset();
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}
```

**Bare metal** (`DMQ_THREAD_NONE`) has no `Thread` and no `WatchdogCheckAll()`. Feed once per pass of the main loop, at its end, after the loop's own work; never from SysTick.

#### Capturing the Failure (Watchdog and Fault Hooks)

DelegateMQ captures nothing itself, but it calls two application hooks on the way down, so the application can record what it needs (a core dump, a log in RAM that survives the reset, the hung thread's program counter):

```cpp
dmq::os::SetWatchdogHook(&OnHungThread);        // WatchdogCheckAll(): once per hung thread
dmq::util::SetFaultHook(&OnFault);              // the default FaultHandler(): DMQ_ASSERT faults
```

**The watchdog hook** gets a `dmq::os::WatchdogInfo` for each hung thread: the `Thread` itself, its name, and how long it has been stalled (`stalledFor`). `WatchdogCheckAll()` reports every hung thread to the hook first, then calls `WatchdogHandler()` once, so a deadlock between two threads shows both. The hook runs in the task that calls `WatchdogCheckAll()`, not in the hung thread, so capturing the current context would only show the checker. Use the hung thread's OS handle, `info.thread.GetThreadId()` (`TaskHandle_t` on FreeRTOS, `TX_THREAD*` on ThreadX), to read its saved context instead. On a FreeRTOS Cortex-M3 or M0 port the program counter the task will resume at is in its stack frame:

```cpp
static void OnHungThread(const dmq::os::WatchdogInfo& info)
{
    // FreeRTOS ARM_CM3 port: the TCB starts with pxTopOfStack, where the context
    // switch saved r4-r11 below the exception frame (r0-r3, r12, lr, pc, xPSR).
    // (ARM_CM4F/CM7 ports also save EXC_RETURN, and the FPU registers when used.)
    const uint32_t* sp = *reinterpret_cast<uint32_t* const*>(info.thread.GetThreadId());
    g_noinit.hungPc = sp[8 + 6];     // addr2line -f -e firmware.elf <pc> gives the function
    g_noinit.hungLr = sp[8 + 5];     // its caller
    strncpy(g_noinit.hungName, info.threadName, sizeof(g_noinit.hungName) - 1);
}
```

`os/freertos-bare-metal`'s Test 16 runs this on a Cortex-M3: one thread blocked forever on a semaphore and one spinning, both reported, and the saved PCs resolve to `xQueueSemaphoreTake` and the spinning function. On ESP-IDF, a hook can start a core dump of every task instead (`esp_core_dump`, configured in menuconfig).

**The fault hook** gets the file and line of the failed `DMQ_ASSERT`. The default `FaultHandler()` calls it after printing and before halting. A watchdog expiry calls only the watchdog hook, not both (on desktop the default `WatchdogHandler()` ends through `DMQ_ASSERT()` for its stack traces, with the fault hook cleared first). A custom `FaultHandler()` (`DMQ_CUSTOM_FAULT_HANDLER`) owns the whole path; it can call `dmq::util::RunFaultHook(file, line)` to keep the hook.

**How the default handlers halt.** On an MCU (no ESP-IDF), `FaultHandler()` and `WatchdogHandler()` lock a `dmq::CriticalSection` and spin, so interrupts and other tasks stop running on the corrupted state while a debugger can still attach. That masks every maskable interrupt on bare metal, ThreadX, Zephyr, CMSIS-RTOS2 and NuttX; on FreeRTOS (`taskENTER_CRITICAL()`) the ones at or below `configMAX_SYSCALL_INTERRUPT_PRIORITY`. ESP-IDF ends in `abort()` (its panic path); Windows, Linux and macOS end the process. A fault inside the handler itself (in the hook, the log handler or the stack trace) stops at once. On Linux the handler doesn't catch `SIGTERM`, and waits for Enter before it ends only when stdin is a terminal, for `DMQ_FAULT_EXIT_WAIT_SEC` (60; 0: no wait).

**What a hook may do.** The system is failing, so:
- **Record, don't recover.** The fault that follows is the recovery (a reset). A hook can't cancel it.
- **No allocation, locks, delegates, signals or DataBus.** Write to buffers set aside in advance: a `.noinit` RAM section (kept across a reset), backup registers, or raw flash writes.
- **No creating, destroying or waiting on threads.** The watchdog hook runs while `WatchdogCheckAll()` holds the watchdog list lock, and the threads it would wait on may be the hung ones.
- **Be quick.** A hardware watchdog keeps counting: the hook must finish before it fires, which limits how much a flash write can store.
- A fault inside the fault hook doesn't call it again.

### Performance Monitoring

Under `DMQ_DATABUS_TOOLS`, each port reports queue and latency stats. A port needs:

1. **Enqueue time:** in `DispatchDelegate()`, call `SetEnqueueTime(Timer::GetNow())` on each new `ThreadMsg`.
2. **Latency:** in the loop, compute dispatch time minus enqueue time just before invoking.
3. **`SnapshotStats()`:** return windowed and all-time stats, then reset the window:

```cpp
#if defined(DMQ_DATABUS_TOOLS)
Thread::ThreadStats Thread::SnapshotStats()
{
    ThreadStats stats;
    stats.cpu_name = CPU_NAME;
    stats.thread_name = THREAD_NAME;

    std::unique_lock<std::mutex> lk(m_mutex);
    stats.queue_depth = m_queue.size();
    stats.queue_depth_max_window = m_queueDepthMaxWindow;
    stats.queue_depth_max_all = m_queueDepthMaxAll;
    stats.queue_size_limit = MAX_QUEUE_SIZE;

    // Windowed average and max latency
    if (m_latencyCountWindow > 0)
        stats.latency_avg_ms = (float)m_latencyTotalWindow.count() / m_latencyCountWindow;
    else
        stats.latency_avg_ms = 0;

    stats.latency_max_window_ms = (float)m_latencyMaxWindow.count();
    stats.latency_max_all_ms = (float)m_latencyMaxAll.count();
    stats.dispatch_count = m_dispatchCountAll;

    // Reset windowed counters
    m_queueDepthMaxWindow = stats.queue_depth;
    m_latencyTotalWindow = dmq::Duration(0);
    m_latencyCountWindow = 0;
    m_latencyMaxWindow = dmq::Duration(0);

    return stats;
}
#endif
```

Update the window counters on every dispatch and message under the same lock `SnapshotStats()` uses.

4. **Stack:** `GetStackSize()` and `GetStackFreeMin()` (the high-water mark: the least free stack the thread has had), both in bytes, filled into `stats.stack_size` and `stats.stack_free_min`. A port that can't tell returns `dmq::STACK_UNKNOWN` (the desktop ports do). Measure with the kernel's own API (FreeRTOS `uxTaskGetStackHighWaterMark()`, Zephyr `k_thread_stack_space_get()`, CMSIS-RTOS2 `osThreadGetStackSpace()`) or by scanning the fill pattern the kernel writes into a new stack (ThreadX). The thread's control block or stack may be freed while another thread asks, so wrap the measurement in `dmq::os::detail::StackWatermark` (`port/os/common/StackWatermark.h`): `Start()` after creating the thread, `Get()` for each query, and `Finish()` with a last reading before the memory can go away. That is on the thread itself just before it exits, if the kernel frees it on self-delete (FreeRTOS, CMSIS-RTOS2), or in `ExitThread()`'s cleanup before the free (ThreadX, Zephyr). `test/portable/StackPortableTest.h` checks a port; set `PortableTests::Options::realStacks` on real hardware or QEMU.

5. **Destructor:** call `NotifyThreadDestroyed(this)` (`port/os/common/ThreadHooks.h`) as the first statement of `~Thread()`, before `ExitThread()` and before the stats lock is destroyed. `ThreadMonitor` then stops polling a registered thread that is destroyed without `Deregister()`. It compiles to nothing without `DMQ_DATABUS_TOOLS`.

### Current Thread

`dmq::ThisThread::GetCurrent()` returns the `dmq::IThread` running the caller, or `nullptr` (main thread, ISR, or unregistered thread). Use it to capture the caller's thread and reply to it later.

Every `dmq::os::Thread` registers itself. A custom `IThread` creates a `dmq::CurrentThreadScope` at the top of its loop:

```cpp
void MyThread::Process()
{
    dmq::CurrentThreadScope currentScope(this);  // GetCurrent() == this until scope exit
    // ... message loop ...
}
```

Each port's `ThisThread` (`port/os/<os>/<Os>ThisThread.h`) derives its storage from `port/os/common/CurrentThreadStorage.h`:

| Port | Storage | ISR behavior |
|---|---|---|
| stdlib, Win32, Qt, POSIX | `ThreadLocalCurrentThread` (C++ `thread_local`) | N/A |
| FreeRTOS | `RegistryCurrentThread`, keyed by task handle | `nullptr` on ARM Cortex-M and ESP-IDF; other cores see TODOs below |
| ThreadX | `RegistryCurrentThread`, keyed by `tx_thread_identify()` | `nullptr` (the kernel's system state, on every ThreadX port) |
| Zephyr | `RegistryCurrentThread`, keyed by `k_current_get()` | `nullptr` (`k_is_in_isr()`) |
| CMSIS-RTOS2 | `RegistryCurrentThread`, keyed by `osThreadGetId()` | `nullptr` on ARM Cortex-M (IPSR); other cores see TODOs below |
| NuttX | `RegistryCurrentThread`, keyed by `pthread_self()` | `nullptr` (`up_interrupt_context()`) |
| Bare metal | `NoCurrentThread` (always `nullptr`) | N/A |

`RegistryCurrentThread` is a fixed table (no heap) with one slot per live registered thread, released on exit. More than `DMQ_MAX_CURRENT_THREADS` (default 16) at once faults; raise it in your `DelegateMQConfig.h`.

A new RTOS port supplies a key function (nonzero and unique per thread, 0 in an ISR) and derives `ThisThread` from `RegistryCurrentThread<KeyFunction, PortMutex>`.

**Porting TODOs** (tagged `@TODO`):

- **CMSIS-RTOS2 on a core other than Cortex-M** (`CmsisRtos2ThisThread.h`): on Cortex-M the key is 0 in an ISR (`__get_IPSR() != 0`, through CMSIS-Core). On another core (e.g. Cortex-A), extend `detail::IsInsideCmsisRtos2Interrupt()` in `CmsisRtos2CriticalSection.h`.
- **FreeRTOS on another non-ARM core** (`FreeRTOSThisThread.h`): ISR detection uses `xPortIsInsideInterrupt()` on Cortex-M and `xPortInIsrContext()` on ESP-IDF (ESP32 Xtensa and RISC-V). For another core (e.g. a non-ESP-IDF RISC-V port), extend `detail::IsInsideFreeRTOSInterrupt()` in `FreeRTOSCriticalSection.h`.

## Shared-Memory AMP & Cache Setup

For dual-core MCUs running separate firmware images (`ShmRingTransport`), the transport itself is OS- and hardware-agnostic. Three board-level pieces are still up to the BSP:

1. **Shared SRAM placement:** Place `ShmRingTransport::ControlBlock` in a RAM domain reachable by both cores at the exact same address via linker script (`NOLOAD`, so neither core's startup zeroes the other's live rings). On STM32H745/H755, that is **SRAM4** in D3 (`0x38000000`, 64 KB) — see `example/sample-projects/boards/stm32h755-nucleo/common/amp_shared.cpp` and the `cm7`/`cm4` `.ld` scripts.
2. **Data cache & MPU attributes (Cortex-M7):** A Cortex-M7 D-cache will hide ring head/tail and slot writes from a Cortex-M4 unless the shared region is configured **non-cacheable** in the M7 MPU (e.g. `MPU_TEX_LEVEL1`, `MPU_ACCESS_NOT_CACHEABLE`, `MPU_ACCESS_NOT_BUFFERABLE`, `MPU_ACCESS_SHAREABLE` — or `MPU_TEX_LEVEL0` + device/strongly-ordered, though Normal Non-Cacheable allows unaligned accesses). Configure the MPU *before* enabling `SCB_EnableDCache()`, and issue `__DSB()` after initializing shared memory before releasing the peer core.
3. **Cross-core doorbell (`IShmSignal`):** On STM32H7 dual-core MCUs, include `port/transport/shm-ring/Stm32HsemSignal.h` (*hardware-verified on NUCLEO-H755ZI-Q*). It uses `dmq::Semaphore` on RTOS ports (or a monotonic wake counter on bare metal) and owns neither `HSEMx_IRQHandler` nor `HAL_HSEM_FreeCallback` — forward both from the app to `OnFreeFromIsr(SemMask)` and keep the HSEM NVIC priority numerically `>= configMAX_SYSCALL_INTERRUPT_PRIORITY` on FreeRTOS.

For **Linux (Cortex-A) <-> MCU (Cortex-M)** AMP SoCs (STM32MP1/MP2, i.MX 8M/93, Zynq, TI AM62x), use the RPMsg transport pair instead of raw shared memory: `port/transport/openamp-rpmsg/OpenAmpRpmsgTransport.h` on the MCU and `port/transport/linux-rpmsg/LinuxRpmsgTransport.h` on Linux (*unit-tested via mock endpoint / `socketpair`; not yet hardware-validated*). On the MCU side, call `transport.Create(&ept)` **before** `rpmsg_create_ept()` so the internal semaphore is ready before any RX callback runs; default static RAM per MCU instance is ~9 KB (`DMQ_RPMSG_RX_SLOTS = 16`, `DMQ_RPMSG_MAX_PAYLOAD = 486` B for 512 B RPMsg buffers). Prefer `Reliability::UNRELIABLE` since VirtIO vrings do not drop frames in transit. Both transports send ACKs by default, like the other transports; call `SetSendTransport(nullptr)` when nothing on the other end waits for them.
