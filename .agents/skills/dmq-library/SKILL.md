---
name: dmq-library
description: "DelegateMQ library coding rules. Use when adding, changing or reviewing code under src/delegate-mq/ (delegate/, extras/, port/, DelegateOpt.h, DelegateSelect.h, DelegateMQConfig_*.h): memory allocation, includes, self-guarding .cpp files, DMQ_* config constants, faults and asserts, error reporting, logging, byte buffers, lambdas, template cost, the DataBus hot path."
---

# DelegateMQ library rules

The full rules behind the one-line list in `CLAUDE.md`, for code under `src/delegate-mq/`. Application code (`example/`, `test/`, `interop/` samples, `tools/`, a user's project) follows `docs/APP-GUIDE.md` instead. OS ports, ISR safety, thread lifetime and atomics: skill `dmq-rtos-port`. Tests and rule checks: skill `dmq-testing`.

## Memory Allocation

**No heap allocation in library internals.** The library targets embedded/RTOS platforms where heap use is either forbidden or must be explicit.

- `std::array<T, N>` for fixed-size collections; exceeding capacity calls `FaultHandler`, not a realloc.
- `xmap` / `xmultimap` instead of `std::map`/`std::unordered_map` (fixed-block allocator under `DMQ_ALLOCATOR`, `std::map` otherwise). `xlist` instead of `std::list`.
- `xstring` instead of `std::string` for **standalone string data members**. Not as a map key looked up through a `const std::string&` API parameter: `xstring` and `std::string` are different types under `DMQ_ALLOCATOR`, so `map.find(std::string_param)` won't compile. Those keys stay `std::string`.
- `xmake_shared` instead of `std::make_shared` where allocator control matters.
- Never introduce `std::vector`, `std::deque`, `std::unordered_map`, `std::unordered_set`, or `new`/`delete` in library internals without explicit justification.

## Includes

Every include of another library header names the library folder: `#include "delegate-mq/delegate/DelegateOpt.h"`, from the include root `src/` (CMake's `DMQ_INCLUDE_DIR`, PlatformIO's `includeDir`). A bare name (`"DelegateOpt.h"`) is only for a header in the same folder. Never `"../"`, `"./"`, or a path from `src/delegate-mq` (`"extras/util/Timer.h"`): the generic folder names would collide with an application's own `port/` or `extras/` headers, and a relative path breaks when a file moves. `check_rules.py` (`include-prefix`) enforces it. The same form goes in docs, samples and tests.

## Conditional Includes — Use `DelegateOpt.h`

Don't `#include` allocator or platform headers directly in library files. `DelegateOpt.h` gates everything behind build options: `DMQ_ALLOCATOR` (`xmap`, `xlist`, `xstring`, `dmq::stl_allocator`, `xnew`, `xmake_shared`), `DMQ_THREAD_*` (OS/mutex/clock), `DMQ_ASSERTS`, `DMQ_STRICT`, `DMQ_FORCE_OPTIMIZE_DEBUG`.

New allocator-gated type (e.g. `xunordered_map`): header under `extras/allocator/`, include it in `DelegateOpt.h`'s `#ifdef DMQ_ALLOCATOR` block, add a `std::*` fallback alias in the `#else` block, reference it in library code with no direct include.

**Types `DelegateOpt.h` provides reach library code only through it**: the allocator containers, the port types (`dmq::Mutex`, `dmq::Clock`, ...) and the byte buffers (`dmq::ByteWriter`, `dmq::ByteReader`). Exception: `dmq::Semaphore` comes from `delegate/Semaphore.h`, which includes `DelegateOpt.h` itself and defines the generic class when the port has no native one (`DMQ_HAS_NATIVE_SEMAPHORE`); include it under `#if defined(DMQ_HAS_SEMAPHORE)`. A library header includes `DelegateOpt.h`, never the type's own header (a recurring mistake; it breaks when that header depends on something `DelegateOpt.h` defines first, e.g. `ByteWriter` stores an `xstring`). A new such type gets its own header, included from `DelegateOpt.h` after its dependencies, and doesn't include `DelegateOpt.h` back.

`DelegateOpt.h` selects; it doesn't implement: conditional includes, `using` aliases, `inline constexpr` constants and adapters of a few lines. Anything larger goes in its own header under `port/` (`port/os/<os>/`, shared: `port/os/common/`) or `extras/`, and `DelegateOpt.h` includes it and adds the alias (e.g. `dmq::os::FreeRTOSMutex` → `dmq::Mutex`).

## Library `.cpp` Files — Self-Guarding

Builds without CMake (including PlatformIO, which compiles every `.cpp` under `src/delegate-mq`) compile either `src/DelegateMQ.cpp` or every `.cpp`, so each library `.cpp` must compile to nothing unless selected:

1. First line of code: `#include "delegate-mq/delegate/DelegateSelect.h"`, then `#if <condition>` around the whole file, closed with `#endif // <condition>`, using the same condition `Port.cmake` uses (e.g. `defined(DMQ_THREAD_FREERTOS)`). No `#error` for "not selected". Files compiled on every port (currently only `extras/util/Timer.cpp`) need no guard.
2. Add the file to `src/DelegateMQ.cpp`.
3. Keep `Port.cmake`'s source list in step.

New option macros that decide whether code is compiled belong in `delegate/DelegateSelect.h`, not `DelegateOpt.h`.

## Configuration Constants — No Buried Literals

Any capacity, count or timeout an application might tune is a `DMQ_*` macro, never a bare literal at the use site. Follow `DMQ_MAX_PARTICIPANTS` → `dmq::MAX_PARTICIPANTS`:

1. `DelegateMQConfig_Default.h`: `#ifndef DMQ_FOO` / `#define DMQ_FOO <value>` / `#endif`, with a one-line comment.
2. `DelegateMQConfig_Template.h`: the same define with a doc comment.
3. `DelegateOpt.h`: `inline constexpr <type> FOO = DMQ_FOO;` in `dmq`, doc comment pointing to `DMQ_FOO`.
4. Use `dmq::FOO` as the default (template or function parameter default), so callers can still override locally.

Exception: protocol framing, wire format, or a fixed local scratch buffer (not a capacity/count).

## Fixed-Size Containers and Bounds

When a fixed-size container is full, `DMQ_ASSERT_TRUE(condition)` / `DMQ_ASSERT()`: don't silently drop, resize or throw. Two refinements:

- **The app already controls the policy** (e.g. a `Thread` message queue): expose `FullPolicy` (`FAULT`/`DROP`/`TIMEOUT`), `FAULT` default.
- **The cap is hit mid-drain of a batch** (`TransportMonitor::Process()`, `Timer::ProcessTimers()`): loop over bounded passes until the backlog is empty (reference: `TransportMonitor::Process()`).

## Exception vs. Assert (`DMQ_ASSERTS` / `BAD_ALLOC`)

- **Without `DMQ_ASSERTS`** (desktop default): allocation failures throw `std::bad_alloc`; invalid arguments and unhandled faults throw `std::invalid_argument` / `std::runtime_error`.
- **With `DMQ_ASSERTS`** (embedded default, auto-enabled when `__cpp_exceptions` is absent): `BAD_ALLOC()` calls `dmq::util::FaultHandler`.

Rules:
- Allocation failure: always `BAD_ALLOC()`, never `throw std::bad_alloc()` or bare `assert`.
- Invariant/capacity violations (wrong type, full container, protocol error): `DMQ_ASSERT()` / `DMQ_ASSERT_TRUE()`.
- Soft operational errors (serialization failure, dispatch timeout): `dmq::DelegateError` + `SetErrorHandler`.
- **Report-then-fault**: when a hard fault has an existing soft-error channel nearby (`SetErrorHandler`/`SubscribeError`/a `Signal`), report through it immediately before the fault. Reference: `DataBus.h`'s `ERR_TYPE_MISMATCH` sites and `InternalAddParticipant`'s `ERR_CAPACITY_EXCEEDED`. Don't invent a channel just for this.
- In `extern "C"` functions use `DMQ_ASSERT`/`DMQ_ASSERT_TRUE`, not `BAD_ALLOC()`: MSVC `/EHc` assumes they never throw (warning C4297 in `xallocator.cpp`).
- No `try`/`catch` in library internals. Exceptions: OS thread dispatch loops catch generic exceptions, `std::bad_alloc`, `std::invalid_argument` and `std::runtime_error`; and code inside `#if defined(__cpp_exceptions) && !defined(DMQ_ASSERTS)` (the `#else` of the usual `#if !defined(__cpp_exceptions) || defined(DMQ_ASSERTS)`) may catch to turn a failure into `BAD_ALLOC()`, an error code or a cleanup before rethrow (`Delegate.h`, `MulticastDelegate.h`, `DelegateRemote.h`, `xnew.h`, `DataBus.h`). Nothing of it compiles with `DMQ_ASSERTS`.
- `DMQ_ASSERT_TRUE(condition)` never compiles out and evaluates `condition` once; an application may redefine it but must keep both (contract in `Fault.h`). New code still stores an OS call's result first and asserts on that: `const int err = f(); DMQ_ASSERT_TRUE(err == 0); (void)err;`.
- OS port primitives (`port/os/<os>/*Mutex.h`, `*Semaphore.h`, `*ConditionVariable.h`) check creation with `DMQ_ASSERT_TRUE`, never `assert` (gone under `NDEBUG`) or the RTOS's own `configASSERT`/`__ASSERT` (often defined empty): a failed create otherwise leaves a null handle that a later `lock()` skips. `DelegateOpt.h` includes these headers before it defines `BAD_ALLOC()`, so they can't use it; it includes `Fault.h` ahead of them for `DMQ_ASSERT_TRUE`.

## `XALLOCATOR` Macro

A class whose instances are dynamically allocated and should use the fixed-block allocator declares `XALLOCATOR` at the top of the class body (compiles to nothing without `DMQ_ALLOCATOR`). Apply to `ThreadMsg` subclasses, delegate argument heap copies, and hot-path allocations.

## `ScopedConnection` — Always Store

`Signal::Connect()` and all `Subscribe*()` are `[[nodiscard]]`; discarding the returned `dmq::ScopedConnection` disconnects immediately (no callbacks, no error). Store it in a member (`dmq::ScopedConnection m_conn`) or a container.

## Byte Buffers, Not Streams

The remote path carries bytes in `dmq::ByteWriter` (serializers write, transports send `data()`/`size()`) and `dmq::ByteReader` (a transport's `Receive()` points it at its buffer with `assign()`). No iostreams (`<iostream>`, `<sstream>`, `std::cout`) in library code that can run on an MCU: `delegate/`, `extras/`, every `port/os/` port (desktop ones too), `port/fault/`, embedded transports. They cost ~200 KB of flash on an ESP32-S3. Use `printf`/`fprintf(stderr, ...)` or `snprintf` into a `char` buffer. Desktop-only transports may use `std::cerr` but `#include <iostream>` themselves; so does application code.

- `Receive()` sets the reader on every call (`is.assign(nullptr, 0)` first), pointing at bytes that outlive the call (a member buffer, never a local).
- A serializer that rejects data calls `setfail()`; reading past the end sets `fail()` itself.
- `ByteWriter` never grows past `dmq::MAX_MESSAGE_SIZE`: an over-long write sets `fail()` and `overflowed()` without allocating, and a remote delegate reports `ERR_MESSAGE_TOO_LARGE`. `reset()` keeps capacity. Under `DMQ_ALLOCATOR` a `static_assert` keeps the cap within the largest block.
- A failed buffer is reported as `ERR_BUFFER` (formerly `ERR_STREAM_NOT_GOOD`, same value).

## Logging

- Library code logs through `DMQ_LOG_ERR/WRN/INF/DBG(tag, fmt, ...)` (`extras/util/Log.h`), never raw `printf`, `ESP_LOGx` or spdlog (a last message right before a fault may still `printf`).
- Never log inside a `dmq::CriticalSection` or while holding a lock the log handler could take. Record under the lock, release, then log (see `Timer::ProcessTimers()`, `TransportMonitor`). A helper that can be called under a lock doesn't log: it returns the failure and the caller logs after releasing (`Api::SetKeepalive()` in the MCU TCP transports, called from `SocketTcpTransport::CreateLocked()`; `LogNote` carries a line out of the lock). Before adding a log line, find every caller's lock state.
- A message that can repeat on a hot path is rate-limited.

## Error Reporting

- Library errors surface through `dmq::DelegateError` and `SetErrorHandler`, not exceptions or return codes. Unhandled critical faults may throw `std::runtime_error` as a last fallback.
- DataBus errors: `DataBus::SubscribeError` (global), `Participant::SubscribeError` (per node). `InternalReportError` stays private.
- Status that isn't `DelegateError`-shaped (delivery/backpressure health) gets its own `dmq::Signal<Sig>` member (`TransportMonitor::OnCapExceeded`/`OnPendingExceeded`, `RetryMonitor::OnDeliveryFailed`, `NetworkNode::OnDeliveryFailed`/`OnPeerCapExceeded`/`OnPeerPendingExceeded`). For low-level single-owner types (a per-thread hook) prefer a `Delegate`/`UnicastDelegate` member (`SetXHandler`): cheaper in flash.
- **A default that can stall a thread or drop a message must say so.** Silent behavior that looks like a bug cost the most time when building applications (a 2 s socket timeout stalling a polling thread, duplicates dropped without a trace, a `char*` copied as one character). In order: make the misuse impossible (`static_assert`, a type that can't express it), make it loud (error code, counter plus a `Signal` such as `Participant::OnDuplicateDropped`, a fault), then document it (`@note` at the API, then "Pitfalls" in `docs/APP-GUIDE.md` and `llms.txt`). Never drop a message, skip a call or truncate data without a report.
- **Every failure the library detects reaches the application.** Not only lost messages: a failed OS call (create, priority, queue post), a failed driver or network-stack call, a full routing table, a setting that didn't take. Pick the channel by what the caller can do about it:
  - The caller can react at once: return it (`bool`, an error code, `std::optional`), and don't return success when the call failed (`SetPriority()` returning `true` after `pthread_setschedparam()` failed is the bug this rule exists for).
  - It happens later or on another thread: `dmq::ReportError(source, code, ...)` (`extras/util/Error.h`, reaches `dmq::SetErrorHandler`), plus a `DMQ_LOG_*` line, rate-limited if it can repeat.
  - The object can't work at all (a mutex that didn't create): fault (`DMQ_ASSERT_TRUE`).
- **A failure path leaves the object as it was, and reports once.** Found in review of the audit that added the rules above, all on new error paths:
  - A setter stores the new value only after the kernel or driver accepts it. Assigning first and then returning `false` leaves a getter, and the next `CreateThread()`, using the rejected value (`SetThreadPriority()` on three ports).
  - An error return ends the operation it belongs to: reset its state (`ResetRxStateLocked()`), or a timeout later reports the same failure a second time (ISO-TP's failed flow control followed by a CF timeout).
  - A log line next to a failure doesn't claim success ("listening again" before "relisten failed"), and the flags that say the object works are cleared, or a separate one is set. Check what else reads a flag before reusing it: NetX's `m_listening` also tells `Close()` to unregister the port.
  - A persistent failure must not turn a wait into a spin: a call that would fail at once every time waits out its timeout instead, so the caller's loop doesn't run flat out. Report the failure once, not on every call.
- **Ignoring a result is a decision, written down.** `(void)call()` or a bare call whose result is dropped needs one of: failure is impossible or harmless here (unlock of a mutex this thread holds, giving a binary semaphore that's already given, a warm-up call), or it is reported elsewhere (a rejected `DispatchDelegate()` is reported by the thread's dropped handler). Say which in a comment on that line unless it's one of the obvious cases just listed. A best-effort socket option the transport works without (`TCP_NODELAY`) may be logged once instead of reported.
- Retry status (`TransportMonitor::OnSendStatus`, `Status::TIMEOUT`, may repeat while retrying) and final failure (`RetryMonitor::OnDeliveryFailed`, once) stay separate signals.

## Encapsulation

Keep implementation details (`GetRemoteId`, `GetTopicName`, internal helpers) `private`; grant access with `friend class DataBus` rather than going `public`. No `public` methods documented "internal use only".

## Hot-Path Discipline

`InternalPublish` runs for every message:
- No heap allocation in it or anything it calls inline.
- Stack arrays sized to `dmq::MAX_PARTICIPANTS` for temporaries.
- Attach handlers once at channel creation, never `SetErrorHandler` per send.
- One pass per publish; no redundant per-participant locking.

## Blocking Waits (`WAIT_INFINITE`)

A blocking call into another thread with `dmq::WAIT_INFINITE` (1000 hours) hangs the caller for good if that thread is stuck, exited or deadlocked on the caller. Library code uses it only where a timeout would be unsafe, and says why in a comment at the call: the target uses a pointer the caller frees after returning (`RemoteDispatcher::RemoteInvokeWait()`), or the caller relies on the work being finished when it returns (`RemoteDispatcher::UnregisterEndpoint()`, the queue drain in `NetworkNode::RemovePeer()`).

Anything else uses a bounded timeout, as a `DMQ_*` constant, and handles the timeout: log or report it, then carry on (a shutdown step that times out still shuts down). Reference: the flush in `RemoteDispatcher::Stop()` (`DMQ_STOP_FLUSH_TIMEOUT`). A timed-out call is abandoned, never run later, so it may bind raw `this` and must not depend on running. Don't add a new `WAIT_INFINITE` without that comment.

**A wait that can't be abandoned is bounded by `DMQ_HANG_TIMEOUT_MS`** (`port/os/common/HangGuard.h`): one where giving up would free something still in use (`ExitThread()` waiting for its thread, a `Stop()`/`Detach()` waiting for calls in progress, a sleep-poll on an in-flight count). It can't carry on after a timeout, so it faults instead of hanging: wait in steps of `HangStep()` against a `HangDeadline`, feed it a counter that moves while the other side makes progress (an in-flight count, the thread's message counter), and call `DMQ_HUNG_WAIT(name, what)` with a `dmq::HangWait` once it expires. Copy the name and release every lock first (the error and log handlers may take them). A helper in a shared header takes a `DMQ_HANG_SITE(name)` from its caller, so the fault names the caller's file (`DispatchGate`, `StackWatermark`). Leave unbounded only a wait that ends whenever another bounded one does (the reporters' `WaitForOtherStop()`, which waits for a bounded `ExitThread()`), and say so at the wait. `hang_tests` (test/hang-tests) has a case per kind of wait.

## Lambdas in Library Internals

Library internals and middleware glue avoid capturing lambdas: `MakeDelegate()` stores a lambda in a `std::function`, and a capture past its small-buffer size is a hidden heap allocation outside the fixed-block allocator. The buffer is small and compiler-specific: libstdc++ stores only trivially copyable callables of at most 16 bytes (8 on 32-bit ARM) inline, so a captured `shared_ptr`, `xstring`, or object pointer plus member-function pointer always allocates.
- Bind a member function with `dmq::MakeDelegate(this, &Class::Method)` (fixed size, never allocates).
- Real closure state goes in a helper struct with member functions as the handlers. Bind them with `MakeDelegate(sp, &Helper::F)` when a `shared_ptr` owns it (references: `RemoteDispatcher::InvokeWaitState`/`InvokeWaitCall`), or `MakeDelegate(&member, &Helper::F)` when it lives in an object that never relocates (`NetworkNode::PeerHooks`). Don't capture the `shared_ptr` in a lambda: it isn't trivially copyable, so the `std::function` allocates anyway.
- Long-lived connections use `DelegateMemberSp` (weak pointer) over a lambda capturing `this`.
- Lambdas called on the spot (`std::apply`, a predicate, a template parameter like `PacedDispatch::TryFire(F&&)`) are fine: nothing stores them.
- Accepted exception: `RemoteChannel::Bind(object, func)` wraps the member function in a lambda because its `DelegateFunctionRemote` only holds a `std::function`. One allocation at bind time, never per call. Don't copy this pattern onto a per-message or per-call path.

## Template Instantiation Cost

Templated helpers (`AttachErrorHandler<T>`, `GetOrCreateChannel<T>`) instantiate per type: don't add new ones on the send path unless necessary. When a class template's data is already type-erased (to `DelegateBase` etc.), move the code that doesn't touch the template parameters into non-templated `detail::` free functions (24–70% smaller per signature). Examples: `detail::DispatchAsync`/`AsyncDispatchState` (`DelegateAsync.h`), `detail::Multicast*`/`BroadcastGuard` (`MulticastDelegate.h`), `detail::Signal*` (`Signal.h`), `detail::UnicastClone` (`UnicastDelegate.h`). Prefer free functions to inserting a new non-templated base class: external code may rely on the existing "is-a" relationships.

## Portable Abstractions

| Instead of | Use |
|---|---|
| `std::mutex` / `std::recursive_mutex` | `dmq::Mutex` / `dmq::RecursiveMutex` |
| `std::lock_guard` | `dmq::LockGuard<T>` |
| `std::thread` | `dmq::IThread` / `dmq::os::Thread` |
| `std::chrono::steady_clock` | `dmq::Clock` |
| `std::string` (data structures) | `xstring` |
| `std::list` | `xlist` |
| `std::map` / `std::unordered_map` | `xmap` |

## Port Exception — Desktop-Only Transport and OS Files

Desktop-only files under `port/transport/` and `port/os/` (ZeroMQ, NNG, MQTT, Win32 TCP/UDP/multicast/pipe/shm, Linux TCP/UDP/multicast/UDS/shm/RPMsg, serial port, stdlib/Win32/Qt thread) may use `std::mutex`, `std::lock_guard`, `std::vector`, `std::thread` directly. The desktop TCP adapters share `common/SocketTcpTransport.h`, which follows every rule: it builds for the MCU stacks too.

Embedded ports follow every rule: `port/transport/stm32-uart/`, `arm-lwip-*/`, `netx-udp/`, `zephyr-udp/`, and `port/os/freertos/`, `threadx/`, `zephyr/`, `cmsis-rtos2/`, `nuttx/`, `bare-metal/`. So does `extras/` (shared by all targets).

`tools/` (consoles, bridges, Wireshark dissector) is desktop-only and may use `std::` primitives. Code that must run on an MCU belongs in a port or `extras/`.

## Doc Comments

Doxygen style: `///` lines with `@` commands (`@brief`, `@param[in]`, `@return`, `@tparam`, `@note`), `///<` after a member. Not `/** */`, and not a plain `//` comment above a declaration it documents (Doxygen skips it). A plain `//` is for notes about the implementation.

Every library header opens with this block after its include guard (`check_rules.py` rule `header-doc` checks the `@file` line):

```cpp
/// @file Name.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief What the header provides, in a sentence or two.
```

`@TODO` marks the places a port author fills in (`PORTING.md` tells them to search for it); leave those.

## Arduino Compatibility

Arduino cores `#define` common names (`HIGH`, `LOW`, `INPUT`, `OUTPUT`, `abs`, `min`, `max`, `round`, ...). Don't use them as identifiers in public headers (hence `dmq::Priority::URGENT`, not `HIGH`). Check a new public name against `Arduino.h`.
