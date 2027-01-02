# DelegateMQ Reference (Library Map)

One-page map of everything in DelegateMQ: what each type does, where it lives, and when it is available.

- For *which* OS port, transport, serializer, or topology to pick, see [CHOOSING.md](CHOOSING.md).
- For build setup and CMake / `DelegateMQConfig.h` options, see [BUILD.md](BUILD.md).
- For application rules (ownership, threads, shutdown order), see [APP-GUIDE.md](APP-GUIDE.md).

Include `"delegate-mq/DelegateMQ.h"` to get everything enabled by your build options. Header paths below are under `delegate-mq/` (include `"delegate-mq/extras/util/Timer.h"`, with `src` on the include path). Headers marked **explicit include** below are included directly on demand (so they don't pull in unused code or dependencies).

---

## 1. Delegates & Signals

| Type / Helper | Namespace | What it does | Availability |
| :--- | :--- | :--- | :--- |
| `MakeDelegate(...)` | `dmq` | Factory for sync, async, async-wait, and remote delegates from free/static/member functions, `shared_ptr`, lambdas, or `std::function` | Always (`DelegateMQ.h`) |
| `UnicastDelegate<Sig>` / `UnicastDelegateSafe<Sig>` | `dmq` | Single-slot delegate container (plain / mutex-guarded) | Always |
| `MulticastDelegate<Sig>` / `MulticastDelegateSafe<Sig>` | `dmq` | Multi-slot broadcast container (`+=` / `-=`, plain / mutex-guarded) | Always |
| `Signal<Sig>` + `ScopedConnection` | `dmq` | Thread-safe pub/sub signal with RAII disconnect and small-buffer optimization (`DMQ_SIGNAL_SBO_COUNT`, zero-alloc emit) | Always |
| `DelegateAsync<Sig>` | `dmq` | Fire-and-forget call queued to a target `IThread` (copies arguments safely across threads) | Thread ports |
| `DelegateAsyncWait<Sig>` | `dmq` | Blocking cross-thread call returning a value (or timing out); uses `dmq::Semaphore` | `DMQ_HAS_SEMAPHORE` (all thread ports) |
| `DelegateRemote<Sig>` | `dmq` | Serializes arguments and sends them over an `ITransport` via `IDispatcher` | Any `DMQ_TRANSPORT_*` (incl. `NONE`) |

---

## 2. Threading, Timing & ISR

| Type / Helper | Namespace | What it does | Availability |
| :--- | :--- | :--- | :--- |
| `Thread` / `IThread` | `dmq::os` / `dmq` | Active-object worker thread with priority queues (`Priority::NORMAL`/`URGENT`), optional watchdog, stack high-water mark, idle handler, and custom `IThread` hook | Thread ports (`DMQ_THREAD_*`) |
| `AsyncInvoke(...)` | `dmq::util` | One-line blocking cross-thread invocation without storing a delegate; returns `std::optional<R>` (`bool` for `void`), empty if the call didn't run | Thread ports |
| `ReplyToCaller<void(Args...)>` + `ReplyScope` + `AsyncRequest(...)` | `dmq::util` | Non-blocking C++17 cross-thread request/response with no C++20 coroutines: captures caller `IThread` via `ThisThread::GetCurrent()`, bounces replies back automatically, and cancels pending replies safely via RAII `ReplyScope` | Thread ports (`DelegateMQ.h`) |
| `ThisThread::GetCurrent()` | `dmq` | Returns the running thread's `IThread*` (for reply-to-caller and `co_await` resume) | Thread ports |
| `ThisThread::ThreadCheck()` | `dmq` | Refreshes the running thread's watchdog from code that doesn't know its `Thread`; nothing off a worker thread | Thread ports |
| `FullPolicy` (`FAULT`, `DROP`, `TIMEOUT`) | `dmq::os` | Queue-full backpressure policy per thread, with `SetDroppedHandler()` | Thread ports |
| `ExitPolicy` (`DRAIN`, `DISCARD`) | `dmq::os` | Shutdown queue policy passed to `Thread::ExitThread()` | Thread ports |
| `StartGate` | `dmq::os` | Holds created threads at a barrier until wiring is complete, then `Open()` releases all at once | `DMQ_HAS_START_GATE` (thread ports) |
| `ThreadPriority` | `dmq::os` | Portable 7-band priority enum (`SetPriority(band, step)`) mapped onto each RTOS | Thread ports |
| `Timer` + `MakeTimerDelegate(...)` | `dmq::util` | Periodic/one-shot timer driven by `Timer::ProcessTimers()`; `MakeTimerDelegate` caps in-flight ticks to 1 | `Timer` always (incl. bare metal); `MakeTimerDelegate` on thread ports |
| `LatestDelegate<void(T)>` + `MakeLatestDelegate(...)` | `dmq::util` | Latest-value-only (`KEEP_LAST(1)`) coalescing async delegate: max 1 wake-up in flight, overwrites undelivered values (counted via `GetOverwrittenCount()`), rejects pointer/mutable-ref args at compile time | Thread ports (`DelegateMQ.h`) |
| `TickSupervisor` | `dmq::util` | Reports a timer tick that stopped arriving (`TIMER/NOT_DRIVEN`, after `DMQ_TIMER_STALL_TIMEOUT`); `NetworkNode` and `LinkNode` run one on their thread's idle handler | Thread ports (**explicit include:** `extras/util/TickSupervisor.h`) |
| `OneShotTimer` | `dmq::util` | Single-member thread-affine one-shot timer for debounce and timeouts; generation-checked so `Stop()` suppresses queued expiries | Thread ports |
| `IsrDelegate<Sig>` + `IsrDelegates` | `dmq::util` | Lock-free/critical-section ISR-to-thread (or bare-metal main loop) post queue with drop counting | Always (incl. bare metal) |
| `SpscRing<T, N>` | `dmq::util` | Lock-free single-producer/single-consumer ring (`Push`/`PushN`/`Pop`/`PopN`, drop counter); plain 32-bit atomics only (Cortex-M0 & RV32 safe) | Always (incl. bare metal) |
| `Semaphore` / `CountingSemaphore` | `dmq` | Portable binary and counting semaphores backed by each RTOS's native semaphore (ISR-safe `Signal()` on RTOS ports) | `DMQ_HAS_SEMAPHORE` (all thread ports) |
| `SetWatchdogHook(...)` | `dmq::os` | Captures hung thread info before `WatchdogHandler()` faults | Thread ports |

---

## 3. Remote RPC & DataBus (DDS Lite)

| Type / Helper | Namespace | What it does | Availability |
| :--- | :--- | :--- | :--- |
| `RemoteChannel<Sig>` | `dmq` | Aggregates `Dispatcher`, `ISerializer`, and `ByteWriter`/`ByteReader` for one remote call signature | Any `DMQ_TRANSPORT_*` |
| `RemoteDispatcher` | `dmq::rpc` | Owns a receive thread/loop, routes incoming frames by `DelegateRemoteId`, drops retried duplicates (`OnDuplicateDropped`, `SetSeqHistoryExpiry()`), integrates `RetryMonitor` | Thread ports |
| `DuplicateFilter` | `dmq::util` | Receive-side retry filter keyed on (sender node ID, remote ID, sequence number), used by `Participant`, `RemoteDispatcher` and the interop DLL; for an application's own receive loop (`extras/util/DuplicateFilter.h`) | Always |
| `DataBus` + `QoS` | `dmq::databus` | Process-wide typed topic pub/sub (`Publish`/`Subscribe`/`SubscribeLatest`/`SubscribeFilter`/`SubscribeError`/`ForwardParticipantErrors`); QoS: Last Value Cache, Lifespan, Min Separation | `DMQ_DATABUS` (default ON on desktop, opt-in on RTOS/bare metal) |
| `Participant` | `dmq::databus` | Bridges local `DataBus` topics over any `ITransport` with duplicate detection (`DMQ_SEQ_HISTORY_SIZE`), `Delivery::LOCAL`/`RELAY`, and `SetStopping()`/`StopSending()` for clean shutdown | `DMQ_DATABUS` |
| `NetworkNode<Transport>` | `dmq::databus` | Complete UDP/network DataBus node with dynamic peer management (`bool AddPeer()`, `bool RemovePeer()`, `GetPeerCount()`), reliability, health signals (`OnDeliveryFailed`, `OnPeerSendStatus`, `OnPeerCapExceeded`, `OnPeerPendingExceeded`, `OnDuplicateDropped`), and `Services()` | `DMQ_DATABUS` + thread ports (**explicit include:** `extras/databus/NetworkNode.h`) |
| `LinkNode<Transport>` | `dmq::databus` | Restartable single-peer full-duplex DataBus node for UART, shared-memory, or RPMsg transports implementing `SetTransportMonitor()` + `Close()` (`RecvMode::INTERNAL_THREAD` or `EXTERNAL_POLL` / `Poll()`, `IsRunning()`, same `Send()`/`Receive()`/`Services()` and health signals as `NetworkNode`, plus `OnSendDropped`) | `DMQ_DATABUS` + thread ports (**explicit include:** `extras/databus/LinkNode.h`) |
| `ServiceLink` + `RequestResult<T>` | `dmq::databus` | Confirmed request/reply RPC sharing a `Participant` link (`Request` blocking, `RequestAsync` non-blocking, `Serve`, `RequestStatus`) | `DMQ_DATABUS` + thread ports |
| `DeadlineSubscription<T>` | `dmq::databus` | Detects silent/stalled DataBus publishers via `Timer` | `DMQ_DATABUS` |
| `ReliableTransport` + `RetryMonitor` + `TransportMonitor` | `dmq::util` | Adds sequence numbers, ACK tracking, timeouts, and bounded retries over unreliable transports (UDP, UART, SHM) | Thread ports |
| `ShmRingTransport<Slots, MaxPayload>` + `Stm32HsemSignal` | `dmq::transport` | Header-only lock-free dual-ring shared-memory `ITransport` for dual-core AMP MCUs (`IShmSignal` doorbell, incl. hardware-verified `Stm32HsemSignal` for STM32H7) or IPC (`Win32ShmTransport` / `LinuxShmTransport`) | **Explicit include:** `port/transport/shm-ring/ShmRingTransport.h`, `Stm32HsemSignal.h` |
| `OpenAmpRpmsgTransport` / `LinuxRpmsgTransport` | `dmq::transport` | Header-only RPMsg `ITransport` pair for Linux (Cortex-A `/dev/rpmsgX`) <-> MCU (Cortex-M OpenAMP `rpmsg_endpoint`) AMP SoCs *(unit-tested; not yet hardware-validated)* | **Explicit include:** `port/transport/openamp-rpmsg/OpenAmpRpmsgTransport.h`, `port/transport/linux-rpmsg/LinuxRpmsgTransport.h` |
| `FramedStreamTransport` | `dmq::transport` | Length + CRC-16 framing over any byte stream (base for `SerialTransport` and `Stm32UartTransport`) | **Explicit include:** `port/transport/framed-stream/FramedStreamTransport.h` |
| `Serializer<Sig>` | `dmq::serialization` | Active serializer alias selected by `DMQ_SERIALIZE_*` (e.g. built-in `serializer::Serializer`, `msgpack::Serializer`, `cereal::Serializer`, `bitsery::Serializer`, `rapidjson::Serializer`) | Any `DMQ_SERIALIZE_*` (except `NONE`) |
| `raw::Serializer<Sig>` | `dmq::serialization::raw` | Zero-dependency raw byte copy serializer for trivially copyable types when both peers share an ABI | Always (`DelegateMQ.h`) |

---

## 4. Embedded, Memory & Faults

| Feature / Macro | What it does | Availability |
| :--- | :--- | :--- |
| `dmq::Init()` | Optional, idempotent startup initializer that eagerly constructs all enabled library singletons and internal locks (`xallocator`, `Timer`, `IsrDelegates`, `Thread`, `DataBus`, `ThreadMonitor`) after RTOS kernel init | Always (`DelegateMQ.h`) |
| `DMQ_ALLOCATOR` (`xallocator`, `XALLOCATOR`, `xmap`, `xlist`, `xstring`, `xmake_shared`) | Fixed-block pool allocator replacing system heap for all library containers and messages; eliminates fragmentation | Opt-in (`-DDMQ_ALLOCATOR=ON`) |
| `DMQ_XALLOCATOR_STATIC_POOLS` + `DMQ_XALLOC_POOL_*` | Places every allocator pool in static `.bss` (zero heap calls after startup; size pools with `xalloc_print_pool_config()`) | With `DMQ_ALLOCATOR` |
| `Thread::SetStackMem()` / `SetQueueMem()` | A thread's stack and queue from the application, not the heap (on FreeRTOS, allows `configSUPPORT_DYNAMIC_ALLOCATION = 0`) | FreeRTOS, CMSIS-RTOS2, ThreadX, Zephyr; NuttX `SetStackMem()` only |
| `DMQ_ASSERTS`, `DMQ_ASSERT_TRUE()`, `BAD_ALLOC()` | Routes hard faults and OOM through `FaultHandler()` instead of C++ exceptions (auto-enabled under `-fno-exceptions`) | Opt-in / automatic without exceptions |
| `SetFaultHook()` / `DMQ_CUSTOM_FAULT_HANDLER` | Capture crash/assert context (e.g., core dump to backup RAM) or replace the default fault handler | Always |
| `DMQ_NO_RTTI` | Automatic when built with `-fno-rtti` / `/GR-`; uses pointer-identity `dmq::TypeKey` instead of `typeid` | Automatic |
| `ByteWriter` / `ByteReader` | Bounded binary buffers (`DMQ_MAX_MESSAGE_SIZE`) replacing `<iostream>`/`<sstream>` (saves ~200 KB flash on MCUs) | Always (`DelegateOpt.h`) |

---

## 5. Logging, Diagnostics & Bridges

| Component | Header / Binary | What it does |
| :--- | :--- | :--- |
| `SetErrorHandler()` / `ReportError()` / `ErrorEvent` | `extras/util/Error.h` (via `DelegateOpt.h`) | Global recoverable error hook with no subsystem dependencies (`ErrorSource`, `ErrorSourceName()`, `GetErrorHandler()`, `GetErrorSkippedCount()`, `ReliabilityError`, `ThreadError`, `TimerError`, `ReporterError`, `HangWait`/`HangWaitName()` for `ThreadError::WAIT_HUNG`); fires unlatched outside locks alongside local signals |
| `DMQ_LOG_ERR/WRN/INF/DBG` + `SetLogHandler()` | `extras/util/Log.h` (via `DelegateOpt.h`) | Portable zero-iostream logging compiled out above `DMQ_LOG_LEVEL` |
| `StdioSink`, `EspLogSink`, `ZephyrSink`, `NuttXSink` | **Explicit:** `extras/util/LogSinks.h` | Ready-made log sinks for stdio, ESP-IDF, Zephyr, and NuttX |
| `SpyReporter` + `SpyLogSink` | **Explicit:** `extras/databus/SpyReporter.h`, `SpyLogSink.h` | Streams DataBus topics and `DMQ_LOG_*` lines to `dmq-spy` (works on MCUs too) |
| `NodeReporter` + `ThreadMonitor` | **Explicit:** `extras/databus/NodeReporter.h`, `extras/util/ThreadMonitor.h` | Publishes node heartbeats, link health, queue depths, latencies, and RTOS stack usage (`DMQ_DATABUS_TOOLS`) |
| `dmq-spy`, `dmq-monitor`, `dmq-thread` | `tools/` (`-DDMQ_TOOLS=ON`) | Cross-platform FTXUI terminal dashboards for live traffic, topology/health, and per-thread metrics |
| `PlotJuggler`, `Wireshark (dmq.lua)`, `MqttBridge`, `JsonTopics` | `tools/` | Live time-series plotting (`dmq-spy --plotjuggler`), packet dissection, and JSON/MQTT bridging |
| C# & Python Interop | `interop/` | Native core + C#/Python bindings over MessagePack |

---

## 6. Ports at a Glance

Full selection matrices live in [CHOOSING.md](CHOOSING.md) and implementation details in [PORTING.md](PORTING.md).

- **OS / Threading (`DMQ_THREAD_*`):** `STDLIB`, `WIN32`, `POSIX`, `QT`, `FREERTOS`, `THREADX`, `ZEPHYR`, `CMSIS_RTOS2`, `NUTTX`, `NONE` (bare metal)
- **Transports (`DMQ_TRANSPORT_*`):** `WIN32_UDP`, `WIN32_TCP`, `WIN32_PIPE`, `LINUX_UDP`, `LINUX_TCP`, `LINUX_UDS`, `ZEROMQ`, `NNG`, `MQTT`, `SERIAL_PORT`, `ARM_LWIP_UDP`, `ARM_LWIP_NETCONN_UDP`, `ARM_LWIP_TCP`, `THREADX_UDP`, `THREADX_TCP`, `ZEPHYR_UDP`, `ZEPHYR_TCP`, `STM32_UART`, `NONE` — plus header-only `ShmRingTransport` (`Stm32HsemSignal`), `Win32ShmTransport`, `LinuxShmTransport`, `OpenAmpRpmsgTransport`, `LinuxRpmsgTransport`
- **Serializers (`DMQ_SERIALIZE_*`):** `SERIALIZE` (built-in), `MSGPACK`, `RAPIDJSON`, `CEREAL`, `BITSERY`, `NONE` — plus always-available `raw::Serializer`

---

## 7. Frequently Tuned `DMQ_*` Config Macros

Override via `DelegateMQConfig.h` or `-D` flags. The table is a selection: every macro, with its default and full doc comment, is in [`DelegateMQConfig_Template.h`](../src/delegate-mq/delegate/DelegateMQConfig_Template.h) (watchdogs, remote dispatcher, thread priorities, stop and fault-exit waits, reporters and more).

| Macro | Default | Controls |
| :--- | :--- | :--- |
| `DMQ_DEFAULT_QUEUE_SIZE` | `20` | Default message queue depth on RTOS `Thread` ports |
| `DMQ_FREERTOS_STACK_WORDS` | `4096` | Default FreeRTOS task stack (`StackType_t` units: 16 KB on STM32, 4 KB on ESP-IDF) |
| `DMQ_THREADX_STACK_BYTES` / `_ZEPHYR_` / `_CMSIS_RTOS2_` | `2048` | Default task stack in bytes on ThreadX, Zephyr, CMSIS-RTOS2 (`_NUTTX_`: `8192`) |
| `DMQ_SIGNAL_SBO_COUNT` | `8` | Max subscribers per `Signal` for allocation-free emit |
| `DMQ_MAX_MESSAGE_SIZE` | `65535` (`4096` w/ allocator) | Max serialized payload size in `ByteWriter` |
| `DMQ_MAX_PARTICIPANTS` | `8` | Fixed DataBus remote participant table capacity |
| `DMQ_NETWORK_NODE_MAX_PEERS` / `_TOPICS` | `4` / `16` | Fixed per-`NetworkNode` peer and per-node topic capacities |
| `DMQ_NETWORK_NODE_MONITOR_PERIOD_MS` | `100` | `NetworkNode` retry-monitor sweep interval (ms) |
| `DMQ_NETWORK_NODE_WATCHDOG_MS` / `_TICK_PERIOD_MS` / `_QUEUE_SIZE` | `30000` / `10` / `100` | `NetworkNode::Start()` default receive-thread watchdog (ms, 0 = none) and poll interval (ms), and the receive queue capacity |
| `DMQ_LINK_NODE_MONITOR_PERIOD_MS` / `_RECV_POLL_PERIOD_MS` | `100` / `5` | `LinkNode` default monitor sweep and `INTERNAL_THREAD` poll intervals (ms) |
| `DMQ_SERVICE_MAX_PENDING` / `_SERVICES` / `_ROUTES` | `8` / `8` / `4` | Fixed `ServiceLink` table capacities |
| `DMQ_SHM_SLOT_COUNT` / `_MAX_PAYLOAD` | `16` / `256` | `ShmRingTransport` ring depth and slot payload bytes |
| `DMQ_RPMSG_MAX_PAYLOAD` / `_RX_SLOTS` | `486` / `16` | `OpenAmpRpmsgTransport` / `LinuxRpmsgTransport` max payload (512 - 16 - 10) and MCU RX ring depth |
| `DMQ_RPMSG_SEND_TIMEOUT_MS` | `100` | How long `LinuxRpmsgTransport::Send()` waits for room in the endpoint before it fails |
| `DMQ_UART_RX_RING_SIZE` / `_MAX_PAYLOAD` | `1024` / `512` | Framed UART/serial RX ring and max frame payload |
| `DMQ_RETRY_MONITOR_MAX_RETRIES` / `DMQ_TRANSPORT_MONITOR_TIMEOUT_SEC` | `3` / `2` | Default reliable-delivery retry count and ACK timeout (s) |
| `DMQ_LOG_LEVEL` / `DMQ_LOG_LINE_SIZE` | `3` (INF) / `128` | Compiled-in log verbosity (0–4) and stack line buffer |
| `DMQ_MAX_MONITOR_THREADS` | `16` | Max threads `ThreadMonitor` tracks |
| `DMQ_THREAD_MONITOR_PERIOD_MS` / `DMQ_THREAD_MONITOR_QUEUE_SIZE` | `2000` / `10` | `ThreadMonitor` publish period and its thread's queue size |
| `DMQ_TRANSPORT_MONITOR_BATCH_SIZE` | `16` | Expired messages `TransportMonitor::Process()` handles per pass |
| `DMQ_REPLY_SCOPE_MAX_THREADS` | `8` | Max distinct threads simultaneously active on one `ReplyScope` |
| `DMQ_HANG_TIMEOUT_MS` | `30000` | How long a library wait that can't give up (`CreateThread()`'s start, `ExitThread()`, a component's `Stop()`) goes without progress before it faults with `THREAD/WAIT_HUNG` (0 = wait forever) |
| `DMQ_SEQ_HISTORY_MAX_KEYS` | `64` | Senders x remote IDs the duplicate filter of a `Participant`, `RemoteDispatcher` or the interop DLL remembers; when full the oldest is evicted and `ERR_CAPACITY_EXCEEDED` reported |
| `DMQ_SERIAL_MAX_PAYLOAD` | `4096` | Max frame payload of the PC `SerialTransport` (both ends must agree) |
| `DMQ_THREAD_DESKTOP_QUEUE_SIZE` | `1000` | Default queue limit of desktop `Thread` ports: a safety net, not a throughput limit |
| `DMQ_NODE_ID` | `0` | Node ID (1–255) stamped into `DmqHeader` for multi-node duplicate filtering & `ServiceLink` routing |
