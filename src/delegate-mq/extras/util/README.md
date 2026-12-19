# Utility & Helper Layer

This directory contains concrete utility classes and helper functions that complement the core DelegateMQ library. 

While the core library (`namespace dmq`) provides the fundamental mechanism for delegates and threading interfaces, this directory provides the **"batteries included"** implementations required to build real-world applications (Timers, Reliability, Networking logic, etc.).

> **Note:** Most classes here reside in **`dmq::util`**. `Error.h` (`dmq::SetErrorHandler`) and `Log.h` (`dmq::SetLogHandler`) reside in **`dmq`** and `LogSinks.h` in **`dmq::log`**.

## Functional Modules

### 1. Asynchronous & Interrupt Helpers
* **`AsyncInvoke.h`** (`dmq::util`): One-line blocking cross-thread invocation without storing a delegate (`dmq::util::AsyncInvoke(myFunc, workerThread, 1s, arg1)`). Returns `std::optional<R>` (`bool` for a `void` function), empty if the call didn't run.
* **`ReplyToCaller.h`** (`dmq::util`): Non-blocking C++17 cross-thread request/response with no C++20 coroutines or coroutine heap frames (`ReplyToCaller<void(Args...)>`, `MakeReplyToCaller(...)`, RAII `ReplyScope` cancellation guard, and one-line `AsyncRequest(...)`).
* **`LatestDelegate.h`** (`dmq::util`): Latest-value-only (`KEEP_LAST(1)`) coalescing async delegate (`LatestDelegate<void(T)>`, `MakeLatestDelegate(...)`). Caps queue depth to at most 1 wake-up in flight, overwrites undelivered values (counted via `GetOverwrittenCount()`), and rejects pointer/mutable-ref arguments at compile time.
* **`IsrDelegate.h`** (`dmq::util`): ISR-safe interrupt-to-thread (or bare-metal main loop) post queue with fixed storage and drop counting (`IsrDelegate<Sig>`, `IsrDelegates::ProcessAll()`).
* **`SpscRing.h`** (`dmq::util`): Lock-free single-producer/single-consumer ring buffer (`Push`/`PushN`/`Pop`/`PopN`, zero-copy `TryAcquirePush`/`CommitPush`, `TryPeekPop`/`CommitPop`) using plain 32-bit atomics (Cortex-M0 and RV32 safe).

### 2. Timing & Scheduling
* **`Timer.h`** (`dmq::util`): Software timer system supporting one-shot and periodic delegate callbacks, plus `Timer::GetNextExpiry()` and `Timer::SetScheduleChangedHandler()` for tickless idle (`WFI`).
* **`TimerDelegate.h`** (`dmq::util`): Stateful delegate wrapper capping in-flight timer ticks per thread to 1.
* **`OneShotTimer.h`** (`dmq::util`): Single-member thread-affine one-shot timer for debounce and timeouts with generation-checked `Stop()`.
* **`TickSupervisor.h`** (`dmq::util`): Reports `TIMER/NOT_DRIVEN` when an expected timer tick stops arriving (no `Timer::ProcessTimers()` caller, or a blocked one); `NetworkNode` and `LinkNode` use it.

### 3. Reliability Layer (QoS)
These classes provide transport-layer reliability (ACKs and Retries) over unreliable media (like UDP, UART, or shared memory).
* **`TransportMonitor.h`** (`dmq::util`): Tracks outgoing messages and ACK timeouts by sequence number (`DMQ_TRANSPORT_MONITOR_MAX_PENDING`, `DMQ_TRANSPORT_MONITOR_BATCH_SIZE`).
* **`RetryMonitor.h`** (`dmq::util`): Detects timed-out packets and triggers bounded re-transmissions (`OnDeliveryFailed`); `SetRetryOnSendFailure()` keeps a message whose retry send fails for the next timeout.
* **`ReliableTransport.h`** (`dmq::util`): Composite transport wrapping a raw `ITransport` with `RetryMonitor`.

### 4. Networking
* **`NetworkConnect.h`** (`dmq::util`): Platform-specific socket initialization helpers (e.g., `dmq::util::NetworkContext` for `WSAStartup`, with `Ok()`).

> The bounded binary buffers `ByteWriter`/`ByteReader` (`dmq`, `DMQ_MAX_MESSAGE_SIZE`) live in [`delegate/ByteWriter.h`](../../delegate/ByteWriter.h) and [`ByteReader.h`](../../delegate/ByteReader.h).

> **`RemoteDispatcher`/`RemoteEndpoint`** (the point-to-point RPC pattern) live in [`extras/rpc`](../rpc/README.md). They share this directory's `TransportMonitor`/`RetryMonitor`/`ReliableTransport` reliability plumbing.

### 5. Monotonic Messaging and Time
* **`ClockHelper.h`** (`dmq::util`): Monotonic timestamp helpers (`TimestampMs()`, `TimestampUs()`) across all supported platforms.
* **`MonotonicGuard.h`** (`dmq::util`): Filters out-of-order or stale messages with 32-bit wraparound handling and 64-bit monotonic checks.

### 6. System, Diagnostics & Faults
* **`Error.h`** (`dmq`): Global recoverable error hook (`dmq::SetErrorHandler()`, `dmq::ReportError()`, `dmq::ErrorEvent`) with zero subsystem dependencies.
* **`Log.h`** (`dmq`) & **`LogSinks.h`** (`dmq::log`): Portable zero-iostream logging (`DMQ_LOG_ERR/WRN/INF/DBG`, `dmq::SetLogHandler()`) with ready-made stdio, ESP-IDF, Zephyr, and NuttX sinks.
* **`ThreadMonitor.h`** (`dmq::util`): Periodic per-thread queue depth, dispatch latency, and stack high-water-mark publisher (`DMQ_DATABUS_TOOLS`, `DMQ_THREAD_MONITOR_PERIOD_MS`). A registered `Thread` deregisters itself when destroyed.
* **`ThreadMonitorSer.h`** (`dmq::util`): Serializer and text form of `ThreadStatsPacket`, for sending the stats to another node (e.g., `dmq-thread`).
* **`Fault.h`** (`dmq::util`): Assertions and fault trapping macros (`DMQ_ASSERT_TRUE`, `dmq::util::FaultHandler`, `SetFaultHook()`).
* **`crc16.h`** (`dmq::util`): CRC-16 checksum utility for framed stream transports (table by default; `DMQ_CRC16_NO_TABLE` for the smaller loop).

## Usage

Include these headers when you need specific functionality beyond basic delegates. For example, if you need to schedule a periodic callback:

```cpp
#include "delegate-mq/extras/util/Timer.h"

dmq::util::Timer myTimer;
// Use a delegate to receive timer callbacks; store the connection or it disconnects immediately
auto conn = myTimer.OnExpired.Connect(dmq::MakeDelegate(&myClass, &MyClass::OnTimeout));
myTimer.Start(std::chrono::milliseconds(1000)); // 1-second periodic timer

// Drive all timers periodically (main loop or high-priority task; an ISR only on bare metal)
dmq::util::Timer::ProcessTimers();
```

Or to invoke a function on a specific thread with a 5-second timeout:

```cpp
#include "delegate-mq/extras/util/AsyncInvoke.h"

// Runs myWorkerFunc on workerThread and waits up to 5s for it.
// void myWorkerFunc(int, std::string): the result is true if it ran.
if (!dmq::util::AsyncInvoke(myWorkerFunc, workerThread, 5s, 123, std::string("hello")))
    HandleTimeout();   // not run, and it won't run later
```
