# DelegateMQ — Contributor Rules for Claude Code

Rules for modifying the `delegate-mq` library itself. Apply these whenever adding or changing code under `src/delegate-mq/`.

**Scope: these rules are for the library, not for application code that uses it.** Code in `example/`, `test/`, `interop/` samples, or a user's own project is application code. It may use `std::vector`, `std::string`, `std::mutex`, lambdas, exceptions and the heap as its own platform allows, and follows [docs/APP-GUIDE.md](docs/APP-GUIDE.md) instead. If this repository is a submodule or dependency of another project, these rules apply only to edits inside `src/delegate-mq/`. `tools/` has its own exemptions (see "Port Exception" below).

**Skills with the detailed rules** (`.claude/skills/`, load before working in that area; after editing one, run `python scripts/sync_agent_skills.py` to update the Antigravity copy in `.agents/skills/`):
- `dmq-rtos-port`: anything under `port/os/`, `dmq::CriticalSection`, ISR-callable code, `Timer::ProcessTimers()`, Thread exit and stack ownership, FreeRTOS config guards, atomics in embedded code. Holds the per-port ISR verification table.
- `dmq-tools-bridge`: `tools/bridge/`.

## Memory Allocation

**No heap allocation in library internals.** The library targets embedded/RTOS platforms where heap use is either forbidden or must be explicit.

- `std::array<T, N>` for fixed-size collections; exceeding capacity calls `FaultHandler`, not a realloc.
- `xmap` / `xmultimap` instead of `std::map`/`std::unordered_map` (fixed-block allocator under `DMQ_ALLOCATOR`, `std::map` otherwise). `xlist` instead of `std::list`.
- `xstring` instead of `std::string` for **standalone string data members**. Not as a map key looked up through a `const std::string&` API parameter: `xstring` and `std::string` are different types under `DMQ_ALLOCATOR`, so `map.find(std::string_param)` won't compile. Those keys stay `std::string`.
- `xmake_shared` instead of `std::make_shared` where allocator control matters.
- Never introduce `std::vector`, `std::deque`, `std::unordered_map`, `std::unordered_set`, or `new`/`delete` in library internals without explicit justification.

## Conditional Includes — Use `DelegateOpt.h`

Don't `#include` allocator or platform headers directly in library files. `DelegateOpt.h` gates everything behind build options: `DMQ_ALLOCATOR` (`xmap`, `xlist`, `xstring`, `dmq::stl_allocator`, `xnew`, `xmake_shared`), `DMQ_THREAD_*` (OS/mutex/clock), `DMQ_ASSERTS`, `DMQ_STRICT`, `DMQ_FORCE_OPTIMIZE_DEBUG`.

New allocator-gated type (e.g. `xunordered_map`): header under `extras/allocator/`, include it in `DelegateOpt.h`'s `#ifdef DMQ_ALLOCATOR` block, add a `std::*` fallback alias in the `#else` block, reference it in library code with no direct include.

**Types `DelegateOpt.h` provides reach library code only through it**: the allocator containers, the port types (`dmq::Mutex`, `dmq::Semaphore`, `dmq::Clock`, ...) and the byte buffers (`dmq::ByteWriter`, `dmq::ByteReader`). A library header includes `DelegateOpt.h`, never the type's own header (a recurring mistake; it breaks when that header depends on something `DelegateOpt.h` defines first, e.g. `ByteWriter` stores an `xstring`). A new such type gets its own header, included from `DelegateOpt.h` after its dependencies, and doesn't include `DelegateOpt.h` back.

`DelegateOpt.h` selects; it doesn't implement: conditional includes, `using` aliases, `inline constexpr` constants and adapters of a few lines. Anything larger goes in its own header under `port/` (`port/os/<os>/`, shared: `port/os/common/`) or `extras/`, and `DelegateOpt.h` includes it and adds the alias (e.g. `dmq::os::FreeRTOSMutex` → `dmq::Mutex`).

## Library `.cpp` Files — Self-Guarding

Builds without CMake (including PlatformIO, which compiles every `.cpp` under `src/delegate-mq`) compile either `src/DelegateMQ.cpp` or every `.cpp`, so each library `.cpp` must compile to nothing unless selected:

1. First line of code: `#include "delegate/DelegateSelect.h"`, then `#if <condition>` around the whole file, closed with `#endif // <condition>`, using the same condition `Port.cmake` uses (e.g. `defined(DMQ_THREAD_FREERTOS)`). No `#error` for "not selected". Files compiled on every port (currently only `extras/util/Timer.cpp`) need no guard.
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

## Threads (summary; details in `dmq-rtos-port`)

- A `Thread` never frees its own stack or control block while running on it. Self-exit only sets flags; cleanup runs from another thread. Deleting a `Thread` from its own callback faults on ThreadX, Zephyr, and any `SetStackMem()` thread.
- A thread that drops a `DelegateMsg` already in its queue cancels it first (`CancelThreadMsg()`/`CancelAll()`), or an async-wait sender waits out its timeout. A `DispatchDelegate()` rejection needs no cancel.

## Exception vs. Assert (`DMQ_ASSERTS` / `BAD_ALLOC`)

- **Without `DMQ_ASSERTS`** (desktop default): allocation failures throw `std::bad_alloc`; invalid arguments and unhandled faults throw `std::invalid_argument` / `std::runtime_error`.
- **With `DMQ_ASSERTS`** (embedded default, auto-enabled when `__cpp_exceptions` is absent): `BAD_ALLOC()` calls `dmq::util::FaultHandler`.

Rules:
- Allocation failure: always `BAD_ALLOC()`, never `throw std::bad_alloc()` or bare `assert`.
- Invariant/capacity violations (wrong type, full container, protocol error): `DMQ_ASSERT()` / `DMQ_ASSERT_TRUE()`.
- Soft operational errors (serialization failure, dispatch timeout): `dmq::DelegateError` + `SetErrorHandler`.
- **Report-then-fault**: when a hard fault has an existing soft-error channel nearby (`SetErrorHandler`/`SubscribeError`/a `Signal`), report through it immediately before the fault. Reference: `DataBus.h`'s `ERR_TYPE_MISMATCH` sites and `InternalAddParticipant`'s `ERR_CAPACITY_EXCEEDED`. Don't invent a channel just for this.
- In `extern "C"` functions use `DMQ_ASSERT`/`DMQ_ASSERT_TRUE`, not `BAD_ALLOC()`: MSVC `/EHc` assumes they never throw (warning C4297 in `xallocator.cpp`).
- No `try`/`catch` in library internals. Exception: OS thread dispatch loops catch generic exceptions, `std::bad_alloc`, `std::invalid_argument` and `std::runtime_error`.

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
- Never log inside a `dmq::CriticalSection` or while holding a lock the log handler could take. Record under the lock, release, then log (see `Timer::ProcessTimers()`, `TransportMonitor`).
- A message that can repeat on a hot path is rate-limited.

## Error Reporting

- Library errors surface through `dmq::DelegateError` and `SetErrorHandler`, not exceptions or return codes. Unhandled critical faults may throw `std::runtime_error` as a last fallback.
- DataBus errors: `DataBus::SubscribeError` (global), `Participant::SubscribeError` (per node). `InternalReportError` stays private.
- Status that isn't `DelegateError`-shaped (delivery/backpressure health) gets its own `dmq::Signal<Sig>` member (`TransportMonitor::OnCapExceeded`/`OnPendingExceeded`, `RetryMonitor::OnDeliveryFailed`, `NetworkNode::OnDeliveryFailed`/`OnPeerCapExceeded`/`OnPeerPendingExceeded`). For low-level single-owner types (a per-thread hook) prefer a `Delegate`/`UnicastDelegate` member (`SetXHandler`): cheaper in flash.
- **A default that can stall a thread or drop a message must say so.** Silent behavior that looks like a bug cost the most time when building applications (a 2 s socket timeout stalling a polling thread, duplicates dropped without a trace, a `char*` copied as one character). In order: make the misuse impossible (`static_assert`, a type that can't express it), make it loud (error code, counter plus a `Signal` such as `Participant::OnDuplicateDropped`, a fault), then document it (`@note` at the API, then "Pitfalls" in `docs/APP-GUIDE.md` and `llms.txt`). Never drop a message, skip a call or truncate data without a report.
- Retry status (`TransportMonitor::OnSendStatus`, `Status::TIMEOUT`, may repeat while retrying) and final failure (`RetryMonitor::OnDeliveryFailed`, once) stay separate signals.

## Encapsulation

Keep implementation details (`GetRemoteId`, `GetTopicName`, internal helpers) `private`; grant access with `friend class DataBus` rather than going `public`. No `public` methods documented "internal use only".

## Hot-Path Discipline

`InternalPublish` runs for every message:
- No heap allocation in it or anything it calls inline.
- Stack arrays sized to `dmq::MAX_PARTICIPANTS` for temporaries.
- Attach handlers once at channel creation, never `SetErrorHandler` per send.
- One pass per publish; no redundant per-participant locking.

## Lambdas in Library Internals

Library internals and middleware glue avoid capturing lambdas: `MakeDelegate()` stores a lambda in a `std::function`, and a capture past its small-buffer size is a hidden heap allocation.
- Bind a private member function with `dmq::MakeDelegate(this, &Class::Method)` (fixed size, never allocates).
- Real closure state goes in a `detail` helper class owned by a `shared_ptr`; capture only that `shared_ptr` if a lambda is needed at all.
- Long-lived connections use `DelegateMemberSp` (weak pointer) over a lambda capturing `this`.

## Template Instantiation Cost

Templated helpers (`AttachErrorHandler<T>`, `GetOrCreateChannel<T>`) instantiate per type: don't add new ones on the send path unless necessary. When a class template's data is already type-erased (to `DelegateBase` etc.), move the code that doesn't touch the template parameters into non-templated `detail::` free functions (24–70% smaller per signature). Examples: `detail::DispatchAsync`/`AsyncDispatchState` (`DelegateAsync.h`), `detail::Multicast*`/`BroadcastGuard` (`MulticastDelegate.h`), `detail::Signal*` (`Signal.h`), `detail::UnicastClone` (`UnicastDelegate.h`). Prefer free functions to inserting a new non-templated base class: external code may rely on the existing "is-a" relationships.

## Port Exception — Desktop-Only Transport and OS Files

Desktop-only files under `port/transport/` and `port/os/` (ZeroMQ, NNG, MQTT, Win32 TCP/UDP/pipe, Linux TCP/UDP, serial port, stdlib/Win32/Qt thread) may use `std::mutex`, `std::lock_guard`, `std::vector`, `std::thread` directly.

Embedded ports follow every rule: `port/transport/stm32-uart/`, `arm-lwip-*/`, `netx-udp/`, `zephyr-udp/`, and `port/os/freertos/`, `threadx/`, `zephyr/`, `cmsis-rtos2/`, `nuttx/`, `bare-metal/`. So does `extras/` (shared by all targets).

`tools/` (consoles, bridges, Wireshark dissector) is desktop-only and may use `std::` primitives. Code that must run on an MCU belongs in a port or `extras/`.

## Interop Layer

`interop/native` (`DmqInterop` C API), `interop/python`, `interop/csharp` and the interop samples (`example/sample-interop`, `example/sample-projects/databus/interop`) ship together: a C API change updates both wrappers and all interop samples in the same change. Cross-language messages use MessagePack (`MSGPACK_DEFINE`).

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

## ISR Safety and Atomics (summary; details in `dmq-rtos-port`)

- `dmq::Mutex`/`RecursiveMutex` can't be taken or created from an ISR on any RTOS port. `dmq::CriticalSection` masks interrupts and is only for tiny, bounded, non-blocking sites (`Timer::GetLock()`, `RegistryCurrentThread`, `Dispatcher::m_seqNum`, `NextFunctionBindId()`, `Immortal<T>`, `LockedAtomic.h`). **Never use it as a general-purpose lock.**
- `Timer::ProcessTimers()` is ISR-callable only on bare metal; on RTOS ports it runs in a task. Never lock or allocate under `Timer::GetLock()`.
- Nothing on an ISR path may need a guarded static (`__cxa_guard_acquire` hangs in an ESP-IDF ISR): use constant-initialized locks (`detail::ImmortalLock`).
- No 64-bit `std::atomic` in embedded ports, and no atomic read-modify-write (`fetch_*`, `++`/`--` on an atomic, `exchange`, `compare_exchange`) in code that builds for every port: use `store(load() + 1)` for a single writer, `detail::LockedAdd<Tag>()` etc. for several.
- FreeRTOS: kernel headers only via `port/os/freertos/FreeRTOSHeaders.h`; guard every optional feature and every allocating call with its `configSUPPORT_*` macro.

## Arduino Compatibility

Arduino cores `#define` common names (`HIGH`, `LOW`, `INPUT`, `OUTPUT`, `abs`, `min`, `max`, `round`, ...). Don't use them as identifiers in public headers (hence `dmq::Priority::URGENT`, not `HIGH`). Check a new public name against `Arduino.h`.

## Testing Conventions

- Call `DataBus::ResetForTesting()` at the top of each test block.
- No `exit(1)` in tests; `return 1` so later suites still run.
- Document synchronous-dispatch assumptions when a test checks results right after `Publish`.
- Document cross-layer exception contracts (e.g. "assumes `RemoteChannel` converts serializer exceptions to `ERR_SERIALIZE`").

## Automated Rule Checks

Run before committing library changes:

- `python scripts/check_rules.py` (CI `rules.yml`): iostreams, std heap containers, atomic RMW, `throw std::bad_alloc`, raw `ESP_LOGx`/spdlog, direct FreeRTOS includes, self-guarding `.cpp` layout. An exception is a `// dmq-allow: <rule> (reason)` comment on the line or alone above it. `scripts/check_rules_baseline.txt` grandfathers old findings: lower a count when you fix one, never raise it.
- `scripts/check_objects.sh <file.o>...` (in `embedded_ports_compile.yml`): no `__atomic_*`, `__cxa_guard_*`, iostream or `__cxa_throw` symbols in embedded objects. Add any new embedded compile there.
- Rules the scripts can't see (logging under a lock, capturing lambdas, never dropping without a report) rest on review.
