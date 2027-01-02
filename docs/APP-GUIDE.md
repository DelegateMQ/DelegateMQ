# Application Guide

Rules and patterns for writing an application **with** DelegateMQ. It's short on purpose: it lists what an application must get right and points to the detailed docs for the rest. Written for developers and for coding agents (Claude Code and others) that generate application code.

Claude Code users can install the `delegatemq` plugin, which points Claude at this guide in your project's copy of DelegateMQ and applies its main rules. From a terminal: `claude plugin install delegatemq --marketplace DelegateMQ/DelegateMQ`. Inside a Claude Code session: `/plugin marketplace add DelegateMQ/DelegateMQ`, then `/plugin install delegatemq@delegatemq`. Other agents read the same skill, `plugins/delegatemq/skills/delegatemq/SKILL.md`: see [Coding Agents](../README.md#coding-agents) for the setup.

[CLAUDE.md](../CLAUDE.md) holds the rules for changing the library itself (`src/delegate-mq/`). Most of them **don't** apply to application code. See [Library Rules That Don't Apply](#library-rules-that-dont-apply-to-application-code).

## Start From the Nearest Sample

Most applications are a small step from an existing sample. Copy its structure, CMake file and shutdown sequence, then change it.

| You want | Start from |
|---|---|
| Async delegates and signals between threads, one process | `example/sample-code/` (`ActiveObject.cpp`, `SysDataNoLock.cpp`), `delegate_app` |
| DataBus pub/sub between threads in one process (no transport, no serializer) | `example/sample-projects/databus/local` |
| DataBus pub/sub between processes on a PC (UDP) | `example/sample-projects/databus/basic` |
| Two DelegateMQ apps over a specific transport and serializer | `example/sample-projects/transport/serializer`, built for the transport and serializer you choose (`-DSAMPLE_TRANSPORT=zeromq -DSAMPLE_SERIALIZER=msgpack`) |
| Client/server with managers, alarms and point-to-point RPC (`RemoteDispatcher`) | `example/sample-projects/system-architecture/full` (or `no-deps`, without external libraries) |
| DataBus gateway relaying between two different links | `example/sample-projects/databus/relay` |
| One publisher to many subscribers over UDP multicast | `example/sample-projects/databus/multicast` |
| DataBus topics exposed to MQTT tools as JSON | `example/sample-projects/databus/mqtt-gateway` |
| FreeRTOS, runnable on a PC | `example/sample-projects/os/freertos`, `databus/freertos` |
| Zephyr, ThreadX, NuttX, CMSIS-RTOS2, runnable on a PC | `os/zephyr`, `os/threadx`, `os/nuttx`, `os/cmsis-rtos2` |
| Bare metal, runnable in QEMU | `bare-metal/qemu` (Cortex-M4, Cortex-M0, Cortex-M3/ATfE and RISC-V targets) |
| MCU firmware plus a PC GUI over serial | `example/pumptron` (STM32F4 + FTXUI; also runs on a FreeRTOS simulator) |
| Several nodes (GUI, controller, safety) on one DataBus | `example/cellutron` |
| A sampling node on an MCU (threads per core, timer-driven network thread, touch interrupt, watchdogs) and a PC client over UDP | `example/sensor-node` (ESP32-S3; also desktop, ThreadX and Zephyr builds) |
| Python or C# peers | `example/sample-interop`, `example/sample-projects/databus/interop` |

The RTOS and bare-metal samples run on a desktop (POSIX/Win32 simulators, `native_sim`, NuttX `sim`, QEMU), so you can build, run and fix code before it reaches a board.

## Setup

- **CMake:** set `DMQ_*` options, add DelegateMQ with `FetchContent` or `add_subdirectory`, then `target_link_libraries(app PRIVATE DelegateMQ::DelegateMQ)`.
- **Without CMake:** add `src` to the include path, copy `delegate/DelegateMQConfig_Template.h` to your project as `DelegateMQConfig.h`, select ports there, and compile `src/DelegateMQ.cpp`.
- Include `"delegate-mq/DelegateMQ.h"`. Every library header is included with the `delegate-mq/` prefix (`"delegate-mq/port/transport/shm-ring/ShmRingTransport.h"`), from the include root `src`.
- Pick one OS port (`DMQ_THREAD_*`), and a serializer and transport only if you go remote. Third-party ports need `DMQ_DEPS_DIR`.
- Use the same options in every file. Keep them in `DelegateMQConfig.h` or project-wide `-D` flags.
- RTTI is optional (`-fno-rtti` defines `DMQ_NO_RTTI`), but every file that includes DelegateMQ must use the same setting: the two builds lay out classes differently. Without RTTI, a delegate made from a `std::function` object equals only its own copies; keep it to remove it.
- On RTOS and bare metal, set `DMQ_ALLOCATOR` and `DMQ_ASSERTS`, and build with `-Os`/`-O2` or `DMQ_FORCE_OPTIMIZE_DEBUG` (unoptimized templates use a lot of stack and flash). If nothing may use the heap once running, add static pools (`DMQ_XALLOCATOR_STATIC_POOLS`); see [No Heap After Startup](SAFETY.md#no-heap-after-startup-static-pools).
- **Windows DLLs:** DelegateMQ's singletons (`DataBus`, `Timer`, `ThreadMonitor`, `xallocator`) live in inline/header-defined static storage. On Windows, each DLL gets its own separate instance unless DelegateMQ is linked statically into one binary or a single shared instance is exported across the DLL boundary.

Details: [BUILD](BUILD.md).

## Threads

The core library creates no threads of its own; opt-in link and reporter helpers (`NetworkNode`, `LinkNode`, `RemoteDispatcher`, `SpyReporter`, `NodeReporter`) create explicit threads that are exposed for priority/stack/watchdog setup. Each `dmq::os::Thread` is one worker with a message queue:

```cpp
dmq::os::Thread m_thread{"Worker"};                 // name, queue size, FullPolicy, ...
m_thread.CreateThread(std::chrono::seconds(2));     // optional watchdog timeout
auto d = dmq::MakeDelegate(this, &Worker::Handle, m_thread);       // fire and forget
d(arg);
auto w = dmq::MakeDelegate(this, &Worker::Get, m_thread, dmq::WAIT_INFINITE);
int v = w();                                        // blocks for the return value
```

- **Queue full:** the default `FullPolicy::FAULT` halts. For a thread fed by a fast or untrusted source, choose `DROP` (with `SetDroppedHandler()`) or `TIMEOUT`.
- **Arguments are copied** into the message. The data behind pointer and reference arguments is copied too, so out-parameters only work with blocking calls (`WAIT_INFINITE` or a timeout).
- **Blocking calls with a timeout can fail.** Check `IsSuccess()` on the delegate before using the return value, or call `AsyncInvoke()`, which returns a `std::optional`. A timed-out call is abandoned, not run later.
- **Use `WAIT_INFINITE` with care.** It waits 1000 hours: if the target thread is stuck, has exited, or is itself waiting on the caller, the caller hangs with no error. Prefer a timeout sized to the work (a few seconds at shutdown) and handle the failure; keep `WAIT_INFINITE` for calls that must not return before the target has run, such as one whose arguments point at the caller's stack. A blocking call made on its own target thread fails at once (`IsSuccess()` is `false`) and reports `ThreadError::WOULD_DEADLOCK`.
- **Non-blocking cross-thread request/response (C++17, no coroutines):** when the caller must not block waiting for a reply, use `dmq::util::ReplyToCaller`, `dmq::util::ReplyScope`, and `dmq::util::AsyncRequest()` (`extras/util/ReplyToCaller.h`, included via `DelegateMQ.h`). `ReplyToCaller` captures `ThisThread::GetCurrent()` so the reply runs back on the caller's thread; store a `ReplyScope` member and cancel/destroy it before stopping the caller thread.
- **Latest-value coalescing (`KEEP_LAST(1)`):** for high-rate producers feeding a slower worker (UI, logger, control loop), use `dmq::util::LatestDelegate<void(T)>` / `MakeLatestDelegate(...)` (or `DataBus::SubscribeLatest<T>()` for DataBus topics) so at most one wake-up message is queued and the consumer always gets the freshest snapshot, including the final value after a burst stops.
- **Priority:** `d.SetPriority(dmq::Priority::URGENT)` puts that delegate's messages ahead of `NORMAL` ones. Within a priority, order is FIFO.
- **Thread priority:** `m_thread.SetPriority(dmq::os::ThreadPriority::ABOVE_NORMAL)` works on every port, with no `#ifdef`: each port maps the seven bands (`IDLE` ... `TIME_CRITICAL`) to its kernel's numbers. `SetPriority(band, +1)` puts a thread one level above the others in its band. A project places the bands with `DMQ_PRIORITY_BAND_*` in its config; `SetThreadPriority()` still takes a port's native number. See [Thread Priority and Latency](PORTING.md#thread-priority-and-latency).
- **Exit:** `ExitThread()` runs everything queued by default (`ExitPolicy::DRAIN`). `ExitPolicy::DISCARD` drops the queue and cancels blocked senders instead.
- **Synchronized start:** to hold several threads until the whole system is wired, give each a `dmq::os::StartGate` with `SetStartGate(&gate)` before `CreateThread()`, then `gate.Open()`. Not available on bare metal.
- **Handlers must return.** A handler that loops forever (`while (true) { ...; Sleep(); }`) blocks `ExitThread()`, and a `Thread`'s destructor calls `ExitThread()`, so the program hangs at exit. Loop on a stop flag that shutdown clears, or use a `Timer`.
- **Watchdog:** if a thread has a watchdog timeout, something must call `dmq::os::Thread::WatchdogCheckAll()` periodically, from a task, never from an ISR. On hardware, feed the MCU's watchdog right after it returns, in the same task and nowhere else; see [Hardware Watchdog](PORTING.md#hardware-watchdog).
- **Don't delete a `Thread` from one of its own handlers.**

## Connections Must Be Stored

`Signal::Connect()` and every `DataBus::Subscribe*()` return a `[[nodiscard]]` `dmq::ScopedConnection`. If you discard it, the subscription ends at once, with no callbacks and no error.

```cpp
m_conn = signal.Connect(dmq::MakeDelegate(this, &X::OnEvent, m_thread));   // member: lives with X
```

Store each connection in a member (or a container of them). Destroying it, or calling `Disconnect()`, ends the subscription.

A slot connected **without** a thread runs synchronously on whichever thread emits the signal. If that's a network or timer thread, the slot blocks it and runs at its priority. Pass a thread to `MakeDelegate` unless the slot is short and safe on every emitting thread.

## Timers

`dmq::util::Timer` only fires when something calls `dmq::util::Timer::ProcessTimers()` periodically:

```cpp
m_timerConn = m_timer.OnExpired.Connect(dmq::util::MakeTimerDelegate(this, &X::OnTick, m_thread));
m_timer.Start(std::chrono::milliseconds(100));
```

- Connect timers with `MakeTimerDelegate`, not `MakeDelegate`. It allows at most one tick in flight, so a slow handler can't flood the queue.
- **One-shot (a timeout, a retry, debounce):** use `dmq::util::OneShotTimer`, one member instead of a `Timer`, a `ScopedConnection` and a delegate:

```cpp
dmq::util::OneShotTimer m_retry{ &m_thread };               // callback runs on m_thread
m_retry.Start(200ms, dmq::MakeDelegate(this, &X::Retry));   // once, in 200 ms
m_retry.Start(200ms);                                       // again before it fires: restarts (debounce)
m_retry.Stop();
```

  After `Stop()` or a restart, the earlier expiry never runs the callback, even if it was already queued to the thread, so the callback needs no "is this still current?" check (a plain `Timer`'s queued callback would still run). Destroying it stops it. It still needs `ProcessTimers()`.
- Call `ProcessTimers()` from a dedicated loop or task on desktop and RTOS ports. Only on bare metal may it run in a hardware ISR, and then: connect or disconnect a timer's `OnExpired` only while that timer is stopped (the subscriber list has no lock on bare metal), keep each timer to at most `DMQ_SIGNAL_SBO_COUNT` (8) subscribers (more allocate inside the ISR), and keep synchronous callbacks ISR-safe. If that doesn't fit, call it from the main loop instead. See "Bare Metal: ProcessTimers() in an ISR" in `Timer.h`. It must never block, so never connect a `DelegateAsyncWait` to `OnExpired`.
- **Low power or precise timing:** instead of a fixed period, the loop can wait for `Timer::GetNextExpiry()`, woken early by `Timer::SetScheduleChangedHandler()` when a `Start()` adds a sooner deadline. Timers then fire on time and the CPU can sleep in between (tickless idle, `WFI`). See "Event-driven processing" in [llms.txt](../llms.txt).

- **A periodic loop in its own thread** (a control loop, sensor sampling): sleep until an absolute time, not for a period, or the loop slips by its own run time every pass:

```cpp
auto next = dmq::Clock::now();
for (;;) {
    Sample();
    next += std::chrono::milliseconds(10);
    dmq::ThisThread::sleep_until(next);   // not sleep_for(10 ms)
}
```

- **Measuring a short span** (a callback's run time): use `dmq::HighResClock`, not `dmq::Clock`. On an RTOS `dmq::Clock` is the tick (often 1 ms), so a span under a tick reads 0. `HighResClock` time points are a different type from `dmq::TimePoint`: use them only for durations.

Details: the Timer and MakeTimerDelegate sections of [llms.txt](../llms.txt).

## Interrupts

An ISR must not call an async delegate, a `Signal` or the DataBus: they allocate and take mutexes. Post through `dmq::util::IsrDelegate` instead. `Post()` in the ISR only copies the arguments into a fixed ring; `IsrDelegates::ProcessAll()`, from a task or the main loop, makes the call, which can be async to any thread:

```cpp
dmq::util::IsrDelegate<void(uint32_t)> onButton(dmq::MakeDelegate(&ButtonHandler, m_thread));

extern "C" void EXTI0_IRQHandler() { onButton.Post(ReadPins()); }   // ISR: copy only
dmq::util::IsrDelegates::ProcessAll();                              // task or main loop
```

- Give the target thread `FullPolicy::DROP`: a full queue must not fault from a burst of interrupts.
- A full ring drops the post and counts it (`GetDroppedCount()`); size it for the worst burst between `ProcessAll()` calls.
- To call `ProcessAll()` as soon as something is posted, set a post handler (`IsrDelegates::SetPostHandler()`) that wakes the task, e.g. with `xSemaphoreGiveFromISR()`.

Details: the IsrDelegate section of [llms.txt](../llms.txt).

**Bulk data** (DMA, ADC, CAN, audio): one post per value is too slow. Push blocks into a `dmq::util::SpscRing<T, N>`, lock-free and allocation-free, and wake the consumer separately:

```cpp
dmq::util::SpscRing<int16_t, 1024> g_samples;      // one producer, one consumer; N a power of 2
dmq::Semaphore g_dataReady;

void DMA_IRQHandler() { g_samples.PushN(half, 256); g_dataReady.Signal(); }   // ISR
// consumer thread: g_dataReady.Wait(...); while (size_t n = g_samples.PopN(buf, 256)) Process(buf, n);
```

- One producer (an ISR or one thread) and one consumer; `T` trivially copyable. No lock and no read-modify-write atomics, so it works on a Cortex-M0.
- A full ring drops what doesn't fit and counts it (`GetDroppedCount()`): size it for the longest the consumer can fall behind.

**Counting resources** (N DMA buffers, N connection slots): `dmq::CountingSemaphore pool(N, N)` on each port's native semaphore. `Wait()` takes one, `Signal()` gives one back (from an interrupt too, on the RTOS ports) and returns false if the count was already at its maximum. `dmq::Semaphore` stays binary: `Signal()` on an already signaled one returns false.

## Failure Capture

The default fault and watchdog handlers print and halt. To record a failure first (a log in RAM that survives the reset, a core dump, which thread hung and where), set hooks at startup:

```cpp
dmq::SetErrorHandler(&OnRecoverableError);  // runtime errors across DelegateMQ subsystems
dmq::util::SetFaultHook(&OnFault);          // a failed DMQ_ASSERT: file and line (noreturn)
dmq::os::SetWatchdogHook(&OnHungThread);    // each hung thread, before the watchdog fault (noreturn)
```

- **Recoverable errors (`dmq::SetErrorHandler`, `extras/util/Error.h`):** a single plain function pointer receiving a POD `dmq::ErrorEvent` (`source`, `code`, `aux`, `id`, `seq`, `name`) for runtime errors across DataBus, Participant, DelegateRemote, RemoteDispatcher, TransportMonitor, RetryMonitor, ServiceLink, OS thread queue drops, Timer overruns, transports (named in `name`; `code` from that transport's own error list, or the shared `TransportError`: a TCP server dropping one client, a failed `accept()`, a dropped receive frame), and reporters. Zero heap/mutex and safe on Cortex-M0/bare metal; fires outside internal locks alongside local signals with a re-entrancy guard (`thread_local` on desktop; up to `DMQ_MAX_ACTIVE_ERROR_HANDLERS` — default 8 — concurrent RTOS tasks plus one ISR/pre-scheduler slot, with excess or recursive calls counted in `dmq::GetErrorSkippedCount()`). Events are **unlatched** and **layered**: rate-limit hot-path events such as `TimerError::FELL_BEHIND` (common on desktop OSes) rather than logging unconditionally, and do not sum raw counts across sources as distinct lost messages (one failure can report one event per layer it crosses). With no handler set, events are counted (`dmq::GetErrorUnhandledCount()`) and the first one is logged. Interrupt-side drops (a full `IsrDelegate` ring, an `IsrByteStream` overflow, a full CAN receive ring, a controller overrun) are counted in the interrupt and reported later from task context (`ProcessAll()`, the transport's `Receive()`, and for CAN `IsoTpTransport`'s `Receive()`/`Send()` through `ICanBus::TakeFault()`), aux = how many since the last report. A post to a thread that isn't running is `THREAD/NOT_RUNNING`; messages a thread discards at exit are one `THREAD/DISCARDED` (aux = how many). A `NetworkNode` or `LinkNode` whose timer tick stopped arriving (no `Timer::ProcessTimers()` caller) reports `TIMER/NOT_DRIVEN` once per stall. A failed ACK send is `TRANSPORT_ERR_ACK_FAILED` on the receiving side; a failing heartbeat `RELIABILITY/HEARTBEAT_FAILED`, once per failing stretch. A node `Stop()` that gave up waiting for another thread's `Stop()` (`DMQ_NODE_STOP_WAIT_TIMEOUT`, 5 s) reports `RELIABILITY/STOP_WAIT_TIMEOUT`: don't destroy the node then. Not sent to this hook: `GetLogTruncatedCount()` and `SpyLogSink::GetSkipped()` (counters), `OnDuplicateDropped` (its own signal) and `NetworkNode::AddPeer()` setup failures (`false`). `RELIABILITY/DELIVERY_FAILED` is one message (`id`, `seq`); `RELIABILITY/DISCARDED` is a batch a node dropped at stop or peer removal (`aux` = how many). `NetworkNode` and `LinkNode` name their monitors after the peer. On bare metal (`DMQ_THREAD_NONE`), if `Timer::ProcessTimers()` is driven from a hardware ISR, `ErrorSource::TIMER` events arrive in interrupt context — the handler must be ISR-safe for `TIMER` events in that setup (same caveat as `Log.h`).
- **Hung library waits (`THREAD/WAIT_HUNG`):** the waits the library can't give up on (a `CreateThread()` waiting for its start handler, an `ExitThread()` waiting for the thread to end, a component's `Stop()` or `Detach()` waiting for calls in progress) fault after `DMQ_HANG_TIMEOUT_MS` (30 s) without progress, instead of hanging. The limit restarts whenever the other side finishes a message, so an `ExitPolicy::DRAIN` of many slow handlers never faults. Before the fault the error handler gets `ThreadError::WAIT_HUNG` with `aux` = the `dmq::HangWait` (`START`, `EXIT_SIGNAL`, `IDLE_WAIT`, ...; `dmq::HangWaitName()`) and `name` = the thread or component, and the fault hook gets the file and line of the wait. The usual causes: a handler that never returns, or one waiting on the thread calling `ExitThread()`. Set it to `0` to wait forever, as before. A blocking call the application makes (`WAIT_INFINITE`) isn't covered.
- **Fatal hooks (`SetFaultHook`, `SetWatchdogHook`):** only record — no allocation, locks, delegates, signals or DataBus, and no waiting on threads. A hardware watchdog keeps counting while they run. The watchdog hook runs in the checker task, so it reads the hung thread's saved context through `info.thread.GetThreadId()`. Details and a FreeRTOS example: [Capturing the Failure](PORTING.md#capturing-the-failure-watchdog-and-fault-hooks).

## Shutdown and Object Lifetime

Most mistakes happen here. An async delegate bound with a raw `this` keeps a plain pointer. The rule is:

**No call may reach an object once its destruction starts.** That needs two things:

1. **Queued messages run or are cancelled first.** If the object owns its target thread, its destructor or `Stop()` calls `m_thread.ExitThread()` explicitly, before any member is destroyed. The default `ExitPolicy::DRAIN` runs what's queued while the object is still whole.
2. **Nothing new arrives.** Every subscription feeding the object is disconnected, and every thread that emits to it (network receive threads, the timer thread, other workers) is stopped, before the object is destroyed. `Disconnect()` doesn't wait for an emit already running on another thread: that emit can still dispatch once after `Disconnect()` returns ([SIGNALS](SIGNALS.md#disconnect-and-calls-already-in-progress)).

### A complete component

Copy this shape for a component with its own thread, a subscription and a timer:

```cpp
class MyService {
public:
    MyService() : m_thread("MyService") {}
    ~MyService() { Stop(); }   // explicit: see "Member order" below

    void Start() {
        m_thread.CreateThread();
        m_dataConn = dmq::databus::DataBus::Subscribe<SensorMsg>(
            "sensor/data", dmq::MakeDelegate(this, &MyService::OnData), &m_thread);
        m_timerConn = m_timer.OnExpired.Connect(
            dmq::util::MakeTimerDelegate(this, &MyService::OnTick, m_thread));
        m_timer.Start(std::chrono::milliseconds(100));
    }

    void Stop() {
        m_timer.Stop();
        m_timerConn.Disconnect();
        m_dataConn.Disconnect();
        m_thread.ExitThread();   // drains queued messages while every member is still alive
    }

private:
    void OnData(const SensorMsg& msg) { /* runs on m_thread */ }
    void OnTick() { /* runs on m_thread */ }

    dmq::os::Thread m_thread;
    dmq::util::Timer m_timer;
    dmq::ScopedConnection m_dataConn;
    dmq::ScopedConnection m_timerConn;
    std::vector<int> m_data;     // used by the handlers
};
```

This is safe with a raw `this` only if its emitters are stopped before it's destroyed (the next section). The destructor calls `Stop()` again after an explicit `Stop()`, as the samples do.

**Member order:** always call `ExitThread()` explicitly in the destructor or `Stop()`; don't rely on `~Thread()`. Members are destroyed in reverse declaration order, so `m_data`, declared after `m_thread`, would be destroyed *before* `~Thread()` drains the queue, and a queued handler would touch a destroyed member.

### Shutdown order

Stop the sources first and the sinks last:

```cpp
// in main(), before returning
dmq::util::ThreadMonitor::Disable();   // if ThreadMonitor::Enable() was called
app.Stop();                 // per component: stop timers, Disconnect(), ExitThread()
network.Stop();             // network receive thread: no more inbound publishes
timerLoopRunning = false;   // ProcessTimers() loop
timerThread.join();         // or ExitThread()
// return: static and stack objects are now destroyed with nothing emitting to them
```

`DataBus` and `ThreadMonitor` are immortal singletons (never destroyed at process exit), so static `ScopedConnection` destructors cannot race against a destroyed `DataBus`; however, `~ThreadMonitor()` does not run at exit, so always call `ThreadMonitor::Disable()` before `main()` returns if you enabled it.

If you drive `Participant::ProcessIncoming()` directly (outside `NetworkNode`), call `participant.SetStopping(true)` before closing the transport so the final interrupted `Receive()` does not report a spurious `ERR_TRANSPORT_RECEIVE`. For a `Participant` you publish through yourself (added with `DataBus::AddParticipant()`), call `participant.StopSending()` with no lock held before closing its transport: a `Publish()` racing the shutdown then sends nothing instead of writing to a closing transport.

The samples follow this order. Pumptron's `System::Shutdown()` and the sender/receiver samples' `Stop()` plus `main` are good references.

### Which binding to use

| Subscriber | Bind with | Why |
|---|---|---|
| Singleton or static, with emitters stopped before `main` returns | raw `this` | Never destroyed while anything emits to it |
| Object in an RTOS task that never ends | raw `this` | Never destroyed |
| Object that owns its thread, with a `Stop()` called before destruction as above | raw `this` | Shutdown order covers both conditions |
| Object created and destroyed **while the system runs** (session, connection handler, UI panel, plugin) | `std::shared_ptr`: `MakeDelegate(sp, &X::F, thread)`, targeting a **long-lived shared thread** | Becomes `DelegateMemberAsyncSp`, which holds a `weak_ptr` and skips the call if the object has gone. The thread must outlive the object (see below) |
| Blocking call (`WAIT_INFINITE` or a timeout) | raw `this` | The caller waits; a timed-out call is abandoned, not run later |

**The `weak_ptr` protects the object, not the thread.** The delegate holds its target thread as a raw `IThread*`, and an emit calls `DispatchDelegate()` on that thread before the `weak_ptr` is checked on dequeue. If the object owns the thread as a member and is destroyed while other threads still emit, a late emit dispatches to a destroyed `Thread`. For objects created and destroyed at runtime, dispatch to a thread that outlives them (a shared worker or the UI thread), not to a `dmq::os::Thread` member of their own.

The `shared_ptr` form doesn't stop a call that's already running, since that call holds a strong reference until it returns. If a handler must not run at all after a stop, gate it with a flag as well. `MakeTimerDelegate` and `DataBus::Subscribe` accept the `shared_ptr` form too: pass `MakeDelegate(sp, &X::F)` to `Subscribe` along with the thread pointer.

Details: [DETAILS: Object Lifetime](DETAILS.md#object-lifetime-and-async-delegates).

## DataBus

Use DataBus to distribute data by topic: sensor values, status, state that whoever is interested should get. For "did this specific call land?", use [Remote RPC](#remote-rpc).

```cpp
m_conn = dmq::databus::DataBus::Subscribe<Temp>("sensor/temp",
             dmq::MakeDelegate(this, &X::OnTemp), &m_thread);   // handler takes const Temp&
dmq::databus::DataBus::Publish<Temp>("sensor/temp", t);
```

- **Pass the thread to `Subscribe`, not to `MakeDelegate`.** `DataBus::Subscribe` takes a synchronous delegate (`MakeDelegate(this, &X::F)`, two arguments) plus the thread as a pointer (`&m_thread`). This differs from `Signal::Connect`, where the thread goes into `MakeDelegate` by reference. Passing the thread to both sends every message through the queue twice.
- **Handler signature is `void(const T&)`.** `void(T)` compiles but misses the fast path and is wrapped in a `std::function`, which may allocate. `void(T&)` doesn't compile.
- **One C++ type per topic.** Publishing a different type on the same topic faults at runtime. Keep topic names and types in one shared header, as the samples' `common/` folders do.
- **Tests:** call `DataBus::ResetForTesting()` at the start of each test.
- **Ordering:** one publisher to one subscriber is in order. With several publishers, or a retried `RELIABLE` message, a newer value can arrive before an older one. If order matters, put a sequence number in the message.

### QoS

Pass a `dmq::databus::QoS` as the fourth `Subscribe` argument:

| Field | Effect |
|---|---|
| `lastValueCache = true` | A new subscriber gets the latest value at once |
| `lifespan` | With the last-value cache: don't deliver a cached value older than this |
| `minSeparation` | Rate-limit this subscriber only; faster publishes are dropped for it |

- **The cached value can arrive late.** With a thread, a subscriber may get a fresh live value and then the older cached one. If that matters, stamp a sequence number at publish and drop stale ones with `dmq::util::MonotonicGuard<uint32_t>::IsNewer(msg.seq)`.
- **Deadline:** `dmq::databus::DeadlineSubscription<T>(topic, deadline, handler, onMissed, &m_thread)` calls `onMissed` when a publisher goes silent. It is built on `Timer`, so it only fires if something calls `ProcessTimers()`. It can't be copied or moved; hold it in a `std::optional` or `unique_ptr` member and destroy it in `Stop()`.

Details: [DATABUS](DATABUS.md), [TUTORIAL](TUTORIAL.md).

## Remote DataBus

The same `Publish`/`Subscribe` code reaches other processes and boards once a `NetworkNode` (UDP-style transports) is added. Local subscribers don't change.

```cpp
dmq::serialization::Serializer<void(SensorMsg)> m_serSensor;   // outlives the node
dmq::databus::NetworkNode<dmq::transport::LinuxUdpTransport> m_network;

m_network.Start("Controller", 5011);                           // listen port; starts its receive thread
m_failConn = m_network.OnDeliveryFailed.Connect(dmq::MakeDelegate(this, &X::OnDeliveryFailed, m_thread));
m_network.Send<SensorMsg>("sensor/data", RID_SENSOR, m_serSensor, dmq::databus::Reliability::RELIABLE);
m_network.Receive<CmdMsg>("cmd/run", RID_CMD, m_serCmd);
m_network.AddPeer("GUI", "127.0.0.1", 5010);
// shutdown: m_network.Stop() before the subscribers are destroyed
```

- **It needs `ProcessTimers()`.** `NetworkNode` polls its transport from a `Timer` tick on its own thread, so nothing is received and no retries happen unless something calls `Timer::ProcessTimers()` (see [Timers](#timers)). If the tick stops arriving for `DMQ_TIMER_STALL_TIMEOUT` (2 s, and at least 4 tick periods), the node logs an error and reports `TIMER/NOT_DRIVEN` through `dmq::SetErrorHandler()` (aux = milliseconds silent, name = the node), once per stall. The check runs from the node thread's idle handler; `DMQ_TIMER_STALL_TIMEOUT=0` turns it off. `LinkNode` does the same for its send thread's monitor tick.
- **Topics, remote IDs and serializers are shared.** Every node uses the same topic name, `DelegateRemoteId` and message type for a topic. Keep them in one header used by all nodes (the samples' `common/` folders). A missing `Send`/`Receive` registration fails silently: nothing is sent or received.
- **Serializers must outlive the node.** `Send`/`Receive` keep a reference.
- **Reliability is per topic, chosen in `Send`.** `UNRELIABLE` (default) is fire-and-forget. `RELIABLE` adds ACK and retry over UDP or serial. A `TIMEOUT` status (`OnPeerSendStatus`) means a retry is coming; `OnDeliveryFailed` means the retries ran out. Handle them differently.
- **Subscribe to the status signals:** `DataBus::SubscribeError` for serialize and dispatch errors, and the `NetworkNode` signals `OnDeliveryFailed`, `OnPeerSendStatus`, `OnPeerCapExceeded`, `OnPeerPendingExceeded`. They fire on the network thread, so connect them with a thread or keep the handler short.
- **Capacity:** each peer uses two of the process-wide `DMQ_MAX_PARTICIPANTS` (default 8). Raise it for nodes with more than a few peers or links.
- **Relaying:** a node only delivers received topics locally. To forward one out another link (a gateway), receive it with `dmq::databus::Delivery::RELAY` and `Send` it on the other link. Never send it back out the link it came in on. See [Relay Nodes](DATABUS.md#relay-nodes).
- **Dynamic peers & reconnects:** `NetworkNode::RemovePeer(name)` frees a peer's participants, `ServiceLink` route (immediately completing pending requests to that peer with `RequestStatus::NO_ROUTE`), socket, and fixed slot for reuse by subsequent `AddPeer()` calls (peer names must be unique). `LinkNode` is restartable after `Stop()`: re-open `GetTransport().Create(...)` and call `Start()` again — topics and `Services()` registrations are preserved automatically.
- **Point-to-point links (UART, shared memory, RPMsg):** `NetworkNode` fits multi-peer UDP-style transports. For any single-peer full-duplex transport with `SetTransportMonitor()` and `Close()` (`SerialTransport`, `Stm32UartTransport`, `ShmRingTransport`/`Win32ShmTransport`/`LinuxShmTransport`, `OpenAmpRpmsgTransport`/`LinuxRpmsgTransport`), use `dmq::databus::LinkNode<Transport>` (`extras/databus/LinkNode.h`), which has the same `Send()`/`Receive()`/`Services()` API and status signals plus three receive modes: `RecvMode::INTERNAL_BLOCKING` (its receive thread sleeps in the transport's `Receive()` until data arrives: event-driven, the choice on an RTOS; the transport needs a finite receive timeout, or `Stop()` hangs on a silent link), `INTERNAL_THREAD` (a 5 ms timer drives `Poll()`, for transports whose `Receive()` returns at once) and `EXTERNAL_POLL` (your task calls `Poll()`, which returns `-1` when not running; `Stop()` waits for a `Poll()` in progress, so here too the transport needs a finite receive timeout). See [From interrupt to task](PORTING.md#from-interrupt-to-task).
- **Link state and reconnecting (`LinkNode`):** `OnLinkStateChanged(peer, up)` and `IsLinkUp()` report the link. Up means the transport reports its peer connected (TCP transports' `IsConnected()`; others count as connected) and, with `SetHeartbeat(interval, timeout)`, that something arrived within the timeout. Heartbeats detect a peer that went silent without closing (powered off, cable pulled, Wi-Fi lost), on any transport: enable them on both ends. `SetReconnect(reopen, retryInterval)` calls your `reopen` (which re-runs the transport's `Create()`) while the link is down; topics, services and pending retries carry over. Use it on the connecting side, not on a TCP server. While a TCP transport reports itself disconnected, its receive errors don't reach `DataBus::SubscribeError`; the state change is reported once instead. Verified on an ESP32-S3 (`transport/tcp-mcu` test 8).
- **Peer state (`NetworkNode`):** `SetHeartbeat(interval, timeout)` sends each peer a heartbeat; `OnPeerStateChanged(peer, up)` and `IsPeerUp(name)` report each peer, up while it acknowledges something within the timeout. UDP has no connection, so this is the only way to notice a pulled cable or a dead peer before reliable messages run out of retries. Enable it on every node of the network. Events fire on the node's thread. With the cable out every send fails too, so rate-limit what your `SetErrorHandler` handler prints (see Pumptron's H755 gateway). Verified on a NUCLEO-H755 (Pumptron, Ethernet cable pulled and replugged).
- **Bare `Participant`:** `NetworkNode` wraps `Participant` plus a receive thread. Using `Participant` directly means calling `ProcessIncoming()` in a loop yourself; see [Remote Integration](DATABUS.md#remote-integration).

## Remote RPC

Use `dmq::rpc::RemoteDispatcher` with `dmq::RemoteChannel` for point-to-point calls to one endpoint, when the caller needs to know the call arrived (commands, request/acknowledge). It has no topics and no fan-out.

```cpp
// in a NetworkMgr-style class that owns the transport
m_dispatcher.SetCloseHandler(dmq::MakeDelegate(this, &NetworkMgr::CloseTransports));
m_transport.Create(...);
m_dispatcher.Attach(m_transport, m_transport);
m_cmdChannel.emplace(m_dispatcher.GetSendTransport(), m_cmdSer);
m_cmdChannel->Bind(this, &NetworkMgr::OnCommand, CMD_MSG_ID);   // receive side
m_dispatcher.RegisterEndpoint(CMD_MSG_ID, *m_cmdChannel);
m_dispatcher.Start();

(*m_cmdChannel)(cmd);                                           // fire and forget
bool acked = m_dispatcher.RemoteInvokeWait(*m_cmdChannel, cmd); // blocks until ACK or timeout
```

- **Receive handlers run on the dispatcher's network thread.** Keep them short and pass the message on to your own thread or a `Signal`, as `system-architecture/full`'s `NetworkMgr` does. The lifetime rules above apply: stop the dispatcher before destroying anything its handlers reach.
- **Call `Stop()` in the owning class's destructor.** The dispatcher is usually declared first (other members use its `TransportMonitor`), so it is destroyed last: its own destructor's `Stop()` would run the close handler on transports and channels already destroyed. Don't call `Stop()` from a handler (the dispatcher's own threads): it faults.
- **Lifecycle:** `Attach()` creates the network thread, `Start()` the receive thread, `Stop()` ends both; single use (`Start()` after `Stop()` faults). On an MCU give them stacks first: `GetThread().SetStackMem()` before `Attach()`, `GetRecvThread().SetStackMem()` before `Start()`. The network thread's queue (`DMQ_REMOTE_DISPATCHER_QUEUE_SIZE`, 25) faults when full.
- **One endpoint per id.** `RegisterEndpoint()` faults on a duplicate, reserved (0, 65535) or null id; `UnregisterEndpoint(id)` before destroying a channel the dispatcher outlives.
- **`RemoteInvokeWait` blocks the caller** until the remote ACKs or the wait limit passes (about 9.4 s with the defaults, covering all retries). `false` means it wasn't acknowledged. Use `RemoteInvokeWaitFor(channel, timeout, args...)` for a shorter limit; then `false` can also mean "not ACKed yet". Don't call it from a thread that must stay responsive (UI, timers, a watchdogged thread with a short timeout).
- **Message IDs, argument types and serializers must match** on both ends. Keep the IDs in one shared header.
- **Reliability is per connection.** For UDP or serial, wrap the transport in `ReliableTransport` with a `RetryMonitor` and call `AttachRetryMonitor()` after `Attach()` (required with a `RetryMonitor`). Skip both for transports that are already reliable (TCP, ZeroMQ): `RemoteInvokeWait()` still waits for the ACK, as long as the channels are built on `GetSendTransport()`.
- **Status signals:** `OnError`, `OnStatus` (`TIMEOUT` = retrying) and `OnDeliveryFailed` (gave up), and on the receiving side `OnDuplicateDropped` (a retry already delivered). Connect them like the DataBus ones.
- **Shutdown:** `m_dispatcher.Stop()` calls the close handler and joins the receive thread. Call it before the objects its handlers forward to are destroyed.
- **One peer per dispatcher.** For several peers, hold several dispatchers, or use the Remote DataBus.

Details: [extras/rpc](../src/delegate-mq/extras/rpc/README.md), [DETAILS: Remote Delegates](DETAILS.md#remote-delegates).

## Diagnostics and Interop

- **Watch the bus:** link `SpyBridge` (`tools/bridge/spy`) and register a stringifier per topic with `DataBus::RegisterStringifier<T>(topic, func)`, then run `dmq-spy` (build with `DMQ_TOOLS=ON`). `NodeBridge` feeds `dmq-monitor` and `dmq-thread`. These are desktop tools; the bridges send UDP from the node.
- **Log:** write `DMQ_LOG_ERR/WRN/INF/DBG("Tag", "fmt", ...)` instead of `printf()`, and pick where lines go once at startup with `dmq::SetLogHandler()`: `dmq::log::StdioSink`, `EspLogSink`, `ZephyrSink` or `NuttXSink` (`extras/util/LogSinks.h`), or your own function. The library's own messages use the same handler. `dmq::databus::SpyLogSink::Attach(spy, &dmq::log::StdioSink)` also sends every line to `dmq-spy` (topic `log/<level>/<tag>`), where `--log` captures it to disk. Not from an interrupt. See [Logging](DETAILS.md#logging).
- **MQTT and JSON:** declare topics once with `JsonTopics::Expose<T>()` / `Accept<T>()` and link `MqttBridge`. Don't write per-topic bridge code. See `databus/mqtt-gateway`.
- **Python and C#:** peers use `interop/python` or `interop/csharp` over the `DmqInterop` C API. Messages crossing languages use MessagePack (`MSGPACK_DEFINE` on the C++ type), with the same topic names and remote IDs on both sides.

Details: [TOOLS](../tools/TOOLS.md), [INTEROP](INTEROP.md).

## Pitfalls

Mistakes that compile (or used to) and then misbehave quietly. Each was hit while building a real application.

- **No `Timer::ProcessTimers()` driver.** `NetworkNode` and `LinkNode` receive, ACK and retry from `Timer` ticks, and a `Timer` fires only when the application calls `ProcessTimers()`. Without it a node sends its first frame and then does nothing: nothing is received, retried or failed. The node now reports `TIMER/NOT_DRIVEN` after `DMQ_TIMER_STALL_TIMEOUT` (2 s); call `ProcessTimers()` from a loop or task (see [Timers](#timers)).
- **`char*` arguments in async calls.** A non-blocking async call copies its arguments for the target thread, and a pointer argument's *pointee* is copied: one object. For a `const char*` that's the first character, not the string, so the target reads garbage. This no longer compiles (a `static_assert` says so); take `std::string` (or `dmq::xstring`). An async-wait call passes the pointer itself while the caller waits, so `const char*` is fine there. If one character by pointer is really what you mean, define `DMQ_ALLOW_ASYNC_CHAR_PTR`.
- **Arguments are copied, one way.** Pointer and reference arguments of a non-blocking async call point at the copy, so a handler's changes don't reach the caller: use async-wait for out-parameters. A `std::shared_ptr` argument copies the pointer, so the object is shared. C arrays decay to pointers: pass a `std::array`, `std::vector` or struct.
- **An async call can outlive its target.** A queued call to an object bound by raw `this` runs even if the object was destroyed meanwhile. Bind objects created and destroyed at runtime with `std::shared_ptr` (the call is skipped once the object is gone), and follow the [shutdown order](#shutdown-order): stop the emitters, then exit the thread, then destroy the object.
- **Polling a UDP SUB socket stalls the thread.** `Receive()` waits up to the socket's receive timeout when nothing arrives: 2 s for a SUB socket (`DMQ_UDP_SUB_RECV_TIMEOUT_MS`), so its thread can check for exit. A thread that also does other work (a timer, a loop draining ACKs, `Participant::ProcessIncoming()` from a tick) stalls 2 s on every idle poll. Call the transport's `SetRecvTimeout()` with a few milliseconds after `Create()`, or 0 to check once without waiting (every UDP and TCP transport).
- **A TCP frame that stalls part way drops the connection.** TCP has no resync point after a partial frame, so a TCP transport that waits too long for the rest of one closes the link. Every TCP transport (`Win32TcpTransport`, `LinuxTcpTransport` and the MCU ones, `ArmLwipTcpTransport`, `ZephyrTcpTransport`, `NetXTcpTransport`) gives a started frame `DMQ_TCP_FRAME_TIMEOUT_MS` (2 s), whatever `SetRecvTimeout()` is, and logs why it drops a connection. Keep that bound well above the network's pauses: Wi-Fi can pause a stream for 100 ms or more, and a 50 ms bound dropped an ESP32-S3 link mid-burst. A NetX TCP server also answers a connection only while its `Receive()` is polled, so start polling before peers connect. With no frame coming, `Receive()` returns after `DMQ_TCP_RECV_TIMEOUT_MS` (100 ms; `SetRecvTimeout()` changes it, 0 checks once): a loop that does other work between calls runs that often when idle. The desktop ones hold two message-sized buffers (about 131 KB): create them on the heap or as statics.
- **A NetX TCP server holds one peer, and the newest wins.** `NetXTcpTransport`'s `SERVER` is 1:1. A peer that connects while another is connected replaces it (logged, `GetTakeoverCount()`), so a device that lost power or Wi-Fi gets back in even though its old connection never closed. Two devices aimed at the same NetX server take the link from each other: give each its own port, or use lwIP/Zephyr (`DMQ_TCP_MAX_CLIENTS` peers).
- **Zephyr counts sockets against `CONFIG_ZVFS_OPEN_MAX`.** A `ZephyrTcpTransport` server needs 1 + `DMQ_TCP_MAX_CLIENTS` descriptors (5 by default) plus the application's own; Zephyr's default is 4. Short of that, a peer stays in the listen queue and the log shows `accept failed` every 100 ms. Raise `CONFIG_ZVFS_OPEN_MAX` (the `transport/zephyr-udp` sample uses 10).
- **A dead peer goes unnoticed without a heartbeat.** A peer that loses power or its cable sends no FIN: a TCP connection looks open until a send fails, which can take minutes, and UART, CAN and shared memory have no connection to lose at all. Reliable messages time out and are retried, unreliable ones vanish. `LinkNode::SetHeartbeat()` on both ends reports the link down within the timeout (`OnLinkStateChanged`); `SetReconnect()` brings a client back. `NetworkNode::SetHeartbeat()` does the same per peer (`OnPeerStateChanged`). A heartbeat is a frame with id `0xFFFA`, which a peer that isn't a `LinkNode` or `NetworkNode` (or is an older build) reports as `ERR_NO_DISPATCHER` (`UnknownRemoteId:65530`).
- **Senders left at node ID 0 share one duplicate history.** A `Participant`, `RemoteDispatcher` or the interop DLL keys its filter on (node ID, remote ID), and every sender numbers from 0. Two clients at node ID 0 calling the same id on one server send the same numbers, so one's real messages are dropped as the other's retries. Give each sender a unique `DMQ_NODE_ID` (1-255) or `DmqInterop_SetNodeId()`.
- **Your own receive loop can run a retried message twice.** A DataBus `Participant` (and the `NetworkNode` and `LinkNode` built on it), a `RemoteDispatcher` and the interop (Python/C#) DLL filter duplicates. With a `RetryMonitor` on the sender, a message whose ACK was lost is sent again with the same sequence number; a loop that calls `Receive()` and invokes a plain remote delegate or `RemoteChannel` itself delivers it again. Check each header with a `dmq::util::DuplicateFilter` (`extras/util/DuplicateFilter.h`) before invoking, or make the handler idempotent ("set the speed to 5", not "add 5").
- **A restarted sender's messages are dropped as duplicates.** A `Participant` or `RemoteDispatcher` (and the interop DLL) drops a message whose sequence number it saw from the same sender recently: that's how retries are filtered. A sender that restarts numbers from the start again, so for the history window its new messages look like retries. Set `SetSeqHistoryExpiry()` (on the `Participant` or `RemoteDispatcher`) to the sender's retry window ((retries + 1) × ACK timeout), no longer; subscribe to `OnDuplicateDropped` (or read `DuplicatesDropped()`) to see drops (the interop DLL logs each at WRN); and give messages that must survive a restart their own session or sequence field (`example/sensor-node`'s `MessageBase`, checked with `MonotonicGuard`).
- **A fast reliable topic can be handled twice.** The duplicate history holds the last `DMQ_SEQ_HISTORY_SIZE` (8) numbers per sender and remote ID. A retry after a lost ACK is caught only if fewer than 8 newer messages on that ID arrived since the original: about 4 msg/s per ID at the default 2 s ACK timeout. Above that, raise `DMQ_SEQ_HISTORY_SIZE` to at least msg/s × ACK timeout. Each receiver (`Participant`, `RemoteDispatcher`, the interop DLL) also keeps at most `DMQ_SEQ_HISTORY_MAX_KEYS` (64) histories, one per sender and remote ID: past that it evicts the one heard from least recently, and reports `ERR_CAPACITY_EXCEEDED` if that one was still inside the expiry window.
- **`dmq::Mutex` is recursive on some ports only.** On ThreadX and Zephyr the kernel mutex is always recursive, and so is CMSIS-RTOS2's on Zephyr (built on `k_mutex`), so locking a `dmq::Mutex` twice on the same thread works there; on FreeRTOS, other CMSIS-RTOS2 kernels, NuttX and the desktop ports it deadlocks (or faults). Code that relocks needs `dmq::RecursiveMutex`; test it on a port where `dmq::Mutex` isn't recursive.
- **Stack sizes on ESP-IDF are bytes.** `FreeRTOSThread`'s stack size (`DMQ_FREERTOS_STACK_WORDS`, `SetStackMem()`) counts `StackType_t` units: words on mainline FreeRTOS, bytes on ESP-IDF. 4096 is a 16 KB stack on an STM32 and 4 KB on an ESP32.
- **A blocking request/reply call can wait on the wrong thread.** `ServiceLink::Request()` (`NetworkNode::Services()`) blocks until the reply or its timeout. On the link's receive thread it returns `WOULD_DEADLOCK` (the reply could never arrive), and on a GUI or watchdog-monitored thread a slow peer stalls it: use `RequestAsync()` there. A server handler that takes long belongs on its own thread (`Serve(..., &thread)`), or it holds up everything else the link receives. A request sent again after a `TIMEOUT` runs the server's handler again: make commands set a state, not toggle one. With several requesters on one server, give each node an ID (`DmqHeader::SetLocalNodeId()`, `AddPeer(..., nodeId)`); an ambiguous reply route fails with `NO_ROUTE`.
- **A thread on a static stack can't delete its own `Thread`.** With `SetStackMem()` (every RTOS port) the thread runs on memory the application owns: `ExitThread()` from another thread ends it, and the stack can be reused when that returns (on FreeRTOS and CMSIS-RTOS2 the thread never ends itself, it parks until then). A thread may still exit itself from its callback; the next `CreateThread()` or the destructor, from another thread, ends it. Deleting the `Thread` from its own callback faults. For no FreeRTOS heap at all (`configSUPPORT_DYNAMIC_ALLOCATION = 0`), give every thread `SetStackMem()` and `SetQueueMem()`; see [SAFETY.md](SAFETY.md#no-heap-after-startup-static-pools). With static pools on FreeRTOS, the port's mutexes are inside their objects, so blocks holding one are a size larger: measure the pools on the target.
- **Check `CreateThread()`'s result on an RTOS.** It returns `false` when the kernel is out of memory for the thread or its queue (logged; nothing is left half created, so it can be called again). Posts to a thread that isn't running, or is exiting, return `false` and report `THREAD/NOT_RUNNING` rather than fault. Don't delete a `Thread` from its own callback on ThreadX, Zephyr or NuttX (it faults): call `ExitThread()` there and delete the object from another thread.
- **One `std::cout` brings back all of iostreams.** DelegateMQ's library code uses no iostreams, but a single `std::cout`, `std::stringstream` or `<<` to a stream anywhere in the firmware links them all in, with their locale code: about 160 KB on an STM32F407 and 200 KB on an ESP32-S3. On an MCU, print with `printf` and format with `snprintf`.
- **Messages have a size cap.** A remote message larger than `DMQ_MAX_MESSAGE_SIZE` (65535; 4096 under `DMQ_ALLOCATOR`) isn't sent: the error handler gets `ERR_MESSAGE_TOO_LARGE`. Raise the cap in your config if you need to (at most 8181 under `DMQ_ALLOCATOR`), or split the data.
- **Shared memory has a start order, and a full ring fails the send.** With `ShmRingTransport` (and `Win32ShmTransport` / `LinuxShmTransport`), side A's `Create()` sets up the region and empties both rings: create side A first (side B's `Create()` fails until then, so retry it), and don't restart side A while side B is running. Build both sides with the same `DMQ_SHM_SLOT_COUNT` and `DMQ_SHM_MAX_PAYLOAD`; side B's `Create()` fails on a mismatch. `Send()` never waits: when the peer falls behind and its ring fills, or a message is larger than a slot, the send fails and the error handler gets `ERR_DISPATCH` with `SHM_ERR_RING_FULL` or `SHM_ERR_TOO_LARGE` as the aux code. Size the ring for your bursts, or retry. With a signal set, `Receive()` sleeps up to `DMQ_SHM_RECV_TIMEOUT_MS` (100 ms) on an empty ring; a thread that polls between other work, or a task under the FreeRTOS Windows/POSIX simulator, needs `SetRecvTimeout(0)`.
- **An async-wait delegate waits forever by default.** `MakeDelegate(func, thread, ...)` without a timeout, and the `Delegate*AsyncWait` classes, default to `WAIT_INFINITE` (1000 hours): a call to a thread that is stuck, has exited or is waiting on the caller blocks the caller with no error. `DMQ_HANG_TIMEOUT_MS` doesn't cover it: it bounds the library's own waits, not an application's call. Pass a timeout sized to the work and check `IsSuccess()`, or `AsyncInvoke()`'s `std::optional` (see [Threads](#threads)).
- **An `ExitThread()` that never returns now faults.** A thread whose handler never returns, or waits on the thread calling `ExitThread()`, used to hang that caller for good. After `DMQ_HANG_TIMEOUT_MS` (30 s) without a message finishing, it faults with `THREAD/WAIT_HUNG` naming the thread (see [Failure Capture](#failure-capture)). The exit handler gets a full limit of its own. A handler that runs longer than that on purpose (a firmware update, a long flash erase) needs a larger limit, or `0`.
- **A discarded connection disconnects at once.** See [Connections Must Be Stored](#connections-must-be-stored).
- **`arm-none-eabi-g++` + RTOS uses non-atomic `std::shared_ptr` unless the shim is applied globally.** The Arm GNU Toolchain builds `libstdc++` with `gthr-single`, so `std::shared_ptr` refcounts are non-atomic by default and corrupt under RTOS preemption. `DelegateOpt.h` enforces the fix at compile time (`#error`): call `dmq_enable_libstdcxx_atomics()` in CMake before defining targets (under PlatformIO, set `DMQ_THREAD_*` in `build_flags` so the `library.json` script applies it automatically), or pass `-D__GTHREADS=1` and `-I<dmq>/port/os/common/libstdcxx` to **every** C++ file in the image (GCC >= 11, Cortex-M3/M4/M7/M33). Verify the linked ELF with `arm-none-eabi-nm -C firmware.elf | grep "_Lock_policy)0"` (must print nothing). Note that `std::atomic_load(&sp)` / `std::atomic<std::shared_ptr<T>>` will fail to link against `_Sp_locker` on single-threaded `libstdc++.a`. See [PORTING.md](PORTING.md#embedded-systems).

## Library Rules That Don't Apply to Application Code

These [CLAUDE.md](../CLAUDE.md) rules exist because the library must build on every target. In application code, follow your own platform's constraints instead:

| Library rule | In application code |
|---|---|
| No `std::vector`, `std::string`, `std::map`; use `xlist`, `xstring`, `xmap` | Use whatever your platform allows. The `x*` types are available if you want fixed-block allocation |
| No capturing lambdas | Lambdas are fine. On constrained targets, keep captures small, since a large one can allocate inside `std::function` |
| No `try`/`catch`; use `BAD_ALLOC()` and `DMQ_ASSERT()` | Handle errors your own way. Exceptions are fine where your build enables them |
| `dmq::Mutex` and `dmq::os::Thread` instead of `std::mutex` and `std::thread` | On desktop, `std::` types are fine. On RTOS targets, the `dmq::` types are the portable option |
| Tunables as `DMQ_*` macros, self-guarding `.cpp` files, `DelegateOpt.h` | Not applicable |

Library *behaviour* does still apply: store connections, follow the shutdown order, keep `ProcessTimers()` out of ISRs on RTOS ports, reach threads from ISRs only through `IsrDelegate`, and never use `dmq::CriticalSection` as a general lock.

## Checklist

- [ ] Every `Connect()`/`Subscribe*()` result is stored.
- [ ] Every thread is created explicitly and exited explicitly in `Stop()` or the destructor, never left to `~Thread()`.
- [ ] `DataBus::Subscribe` gets a two-argument `MakeDelegate` plus `&m_thread`, and its handler takes `const T&`.
- [ ] Objects bound with `shared_ptr` dispatch to a thread that outlives them.
- [ ] No handler loops forever without a stop flag.
- [ ] Something calls `Timer::ProcessTimers()` (and `Thread::WatchdogCheckAll()` if watchdogs are on), from a task, not an RTOS ISR.
- [ ] A hardware watchdog, if used, is fed only right after `WatchdogCheckAll()` returns, never from an ISR or timer.
- [ ] Fault and watchdog hooks, if set, only record (no allocation, locks, delegates or waits) and finish before the hardware watchdog fires.
- [ ] ISRs reach threads only through `IsrDelegate::Post()`, never an async delegate, `Signal` or DataBus call.
- [ ] Every file that includes DelegateMQ uses the same RTTI setting (and the same `DMQ_*` options).
- [ ] A timer loop that sleeps on `Timer::GetNextExpiry()` sets `Timer::SetScheduleChangedHandler()`, so a sooner timer started meanwhile wakes it.
- [ ] Timers are connected with `MakeTimerDelegate`.
- [ ] Shutdown stops the emitters (network, timer loop, producers) before destroying subscribers.
- [ ] Objects created and destroyed at runtime are bound with `shared_ptr`.
- [ ] Each queue's `FullPolicy` is chosen on purpose for its source.
- [ ] DataBus topic names, types and remote IDs live in one shared header; error and delivery signals are subscribed.
- [ ] Every remote topic has a `Send` or `Receive` registration with a serializer that outlives the node.
- [ ] `TIMEOUT` (still retrying) and `OnDeliveryFailed` (gave up) are handled differently.
- [ ] RPC receive handlers hand work off to an application thread; `RemoteInvokeWait` isn't called from a thread that must stay responsive.
- [ ] `NetworkNode::Stop()` / `RemoteDispatcher::Stop()` run before the subscribers they feed are destroyed.
- [ ] Blocking calls with a timeout check `IsSuccess()` (or use `AsyncInvoke()`'s `std::optional`).
- [ ] A handler meant to run longer than `DMQ_HANG_TIMEOUT_MS` (30 s) has a larger limit set, or an `ExitThread()` waiting for it faults.
- [ ] Non-blocking async calls take `std::string`, not `const char*`; out-parameters use async-wait.
- [ ] A thread that polls a UDP SUB socket between other work sets a short `SetRecvTimeout()`.
- [ ] `SetSeqHistoryExpiry()` matches the sender's retry window, and `OnDuplicateDropped` is watched.
- [ ] MCU firmware prints with `printf`, not `std::cout` (see [Pitfalls](#pitfalls)).
