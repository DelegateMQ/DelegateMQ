# Safety & Standards Notes

DelegateMQ is **not** designed, verified, or certified to any safety-critical coding standard (MISRA C++:2023, AUTOSAR C++14, ISO 26262, IEC 61508, DO-178C, or similar). No formal safety analysis, commercial MISRA checker run, or certification process has been performed against this codebase.

This document is an informational self-assessment — a snapshot of how the library's design choices line up against common MISRA C++:2023 concerns, written to help an integrator evaluating DelegateMQ for a safety-conscious or safety-adjacent project understand what they'd be taking on. It is not a compliance claim, not a gap analysis performed by a certification body, and not a promise that any item listed as "handled well" below has been verified by a qualified assessor.

> **Tooling note:** Because DelegateMQ targets C++17, the applicable standard is **MISRA C++:2023** (MISRA C++:2008 covers C++03 only). There is no free open-source MISRA C++:2023 checker; formal compliance requires a commercial tool (e.g. Perforce Helix QAC, Vector PC-lint Plus, Parasoft C/C++test, LDRA, Polyspace, or Cppcheck Premium). The findings below combine direct code inspection with strict GCC warning passes (`-Wall -Wextra -Wold-style-cast -Wconversion -Wsign-conversion -Wshadow -Wundef -Wcast-qual`) and sanitizers (ASan/LSan, TSan, UBSan).

---

## Scope

This assessment covers `src/delegate-mq/**` — the library itself, not `example/` or `test/`. It reviews the codebase against categories drawn from MISRA C++:2023 (dynamic memory, RTTI, casts, conversions, recursion, banned standard-library functions, variadic functions, global state & static initialization, undefined-behavior-prone patterns, `extern "C"`/exception boundaries, format strings, and embedded concurrency/toolchain hazards). Every finding below cites the actual file(s) it came from rather than a general impression.

---

## What's Already Handled Well

- **Allocator gating is consistent.** The `DMQ_ALLOCATOR`/`XALLOCATOR` mechanism is applied correctly through the delegate class hierarchy — base classes declare `XALLOCATOR` and derived `Clone()` paths inherit it, rather than each derived type needing its own opt-in (`delegate/Delegate.h`, `delegate/Signal.h`, `extras/util/TimerDelegate.h`).
- **No `<iostream>` in core, extras, or embedded ports (since 3.0).** Remote serialization and transport use `dmq::ByteWriter` and `dmq::ByteReader`. `<iostream>`/`<istream>`/`<ostream>` appear only in desktop-only transports (`win32-*`, `linux-*`, `serial`, `nng`) and `CerealSerializer.h` (required by Cereal).
- **No banned/deprecated CRT functions.** `sprintf`, `strcpy`, `strcat`, `atoi`, `gets`, and `rand` do not appear anywhere in `src/delegate-mq/**`.
- **No unions**, and no `printf`-family call with a non-literal format string (`Log.h`'s `Log()`/`LogV()` and `NodeReporter.h`'s `SetLastEvent()` annotate their format parameters with `__attribute__((format(__printf__, ...)))` on GCC/Clang).
- **Multiple inheritance is used only in the MISRA-permitted shape** — one concrete base plus pure-interface bases (`DelegateAsync.h`, `DelegateAsyncWait.h`, `DelegateRemote.h` via `IThreadInvoker`/`IRemoteInvoker`; `port/os/qt/QtThread.h` via `QObject` + `IThread`) — never diamond or multiple concrete-state inheritance.
- **No unbudgeted self-recursion** found anywhere in `src/delegate-mq/**`.
- **No C-style casts in C++17 builds** (MISRA C++:2023 Rule 8.2.2) — C-style casts across `src/delegate-mq/**` were replaced with typed C++ casts (`static_cast`, `reinterpret_cast`, `const_cast`) on 2026-12-01. CI enforces `-Wold-style-cast -Werror` on the core, extras, allocator, desktop/POSIX ports, Linux transports, FreeRTOS, ThreadX, CMSIS-RTOS2, and Cortex-M0 bare-metal builds (`embedded_ports_compile.yml`, `cmake_clang.yml`); the remaining OS/transport ports (`Zephyr`, `NuttX`, `Win32`, `Qt`, `NetX`, `lwIP`, `Zephyr UDP`, `MQTT`, `NNG`) were cleaned by inspection/local build and are not compiled with `-Wold-style-cast` in CI. `reinterpret_cast` is confined to low-level boundaries (`Immortal.h`, `Allocator.cpp`/`xallocator.cpp`, `Delegate.h`, `RawSerializer.h`, `msg_serialize.h`, transports, `SysTickInterpolation.h`, `Fault.cpp`, and OS handle/queue adapters), rather than used as a catch-all substitute for typed casts.
- **Clean under strict warning passes and Clang Static Analyzer.** CI compiles the core, extras (`DataBus`, `ServiceLink`, `Timer`, `IsrDelegate`, `SpscRing`, `LogSinks`, `SpyReporter`, `NodeReporter`, `SpyLogSink`, `FramedStreamTransport`, `ShmRingTransport`, `Allocator`/`xallocator`), `StdlibThread`, `PosixThread`, Linux transports (`linux-udp`, `linux-tcp`, `linux-uds`, `linux-shm`), and the `FreeRTOS`, `ThreadX`, `CMSIS-RTOS2`, and Cortex-M0 bare-metal ports with `-Wall -Wextra -Wold-style-cast -Wconversion -Wsign-conversion -Wshadow -Wundef -Wformat=2 -Werror` (`cmake_clang.yml`, `embedded_ports_compile.yml`). A one-off local Clang Static Analyzer (`clang++ --analyze`) pass over the core `.cpp` files, `StdlibThread.cpp`, and `PosixThread.cpp` on 2026-12-01 reported **0 findings** (not run in CI).
- **No reserved leading-underscore include guards** in library headers (`DMQ_*_H` naming convention throughout `src/delegate-mq/**`; the only exception is `port/os/common/libstdcxx/sys/single_threaded.h`, which intentionally mirrors libstdc++'s `<sys/single_threaded.h>` guard `_SYS_SINGLE_THREADED_H`).
- **Embedded concurrency & toolchain safety guards.**
  - Compile-time `#error` guards in `DelegateOpt.h` reject single-threaded `libstdc++` (`gthr-single`) and single-threaded LLVM `libc++` (e.g. ATfE) under RTOS builds (`DMQ_HAS_THREADING`), preventing silent non-atomic `std::shared_ptr` refcount corruption; CMake provides `dmq_check_atomic_shared_ptr()` for whole-image verification.
  - CI checks (`embedded_ports_compile.yml`) enforce **zero `__atomic_*` libatomic calls** on bare-metal Cortex-M0 and RTOS ports, and **zero `__cxa_guard_*` calls** in library RTOS objects.
  - `msg_serialize.h` bounds string and container deserialization lengths against `dmq::ByteReader::remaining()` before calling `resize()`/`reserve()`, preventing a truncated packet from triggering oversized allocations or `BAD_ALLOC()` faults.
  - `FreeRTOSThread.cpp` supplies weak newlib `__malloc_lock`/`__malloc_unlock` hooks (`vTaskSuspendAll()`/`xTaskResumeAll()`, pre-scheduler safe, opt-out via `DMQ_NO_NEWLIB_MALLOC_LOCK`) so multi-task `new`/`malloc`/`printf` calls do not corrupt the newlib heap when a BSP omits them.
- **The `extern "C"`/exception-safety interaction is an explicit, documented concern**, not an oversight — see the note on `BAD_ALLOC()` and MSVC `/EHc` for `xallocator.cpp` under "Exception vs. Assert" in [the `dmq-library` skill](../.claude/skills/dmq-library/SKILL.md). The other `extern "C"` sites (`extras/util/Fault.h`, `port/fault/Fault.cpp`, weak `__malloc_lock`/`__malloc_unlock` in `FreeRTOSThread.cpp`) are `[[noreturn]]` fault wrappers or non-throwing FreeRTOS calls. `port/os/bare-metal/BareMetalClock.h` declares the `extern "C"` tick variable `g_ticks`, a variable rather than a function.
- **Test and sanitizer coverage is extensive.** 43 unit-test `.cpp` files (plus 1 shared header) under `test/unit-tests/`, 9 portable RTOS test files under `test/portable/`, and 12 stress-test `.cpp` files under `test/stress-tests/` (including standalone STM32F4 Discovery, dual-core STM32H755, and dual-core SMP + ISR ESP32-S3 hardware stress harnesses) — run under Clang AddressSanitizer (`detect_leaks=1`), ThreadSanitizer, and UndefinedBehaviorSanitizer, under QEMU across Cortex-M0/M3/M4/M33, RISC-V, big-endian `s390x`, and 32-bit `armhf`, and on real hardware boards (STM32F4, NUCLEO-H755ZI-Q, ESP32-S3). See [`DATABUS.md`](DATABUS.md) and `test/` for details.

---

## Areas of Concern

### RTTI Is Optional (`DMQ_NO_RTTI`)

Many embedded and safety-critical toolchains build with `-fno-rtti`, for code size and determinism. DelegateMQ builds that way too: when the compiler has RTTI off (`-fno-rtti` on GCC and Clang, `/GR-` on MSVC), `delegate/DelegateSelect.h` defines `DMQ_NO_RTTI` and the library uses no `dynamic_cast` and no `typeid` (`delegate/DelegateCast.h`):

| RTTI use | Without RTTI |
|---|---|
| `dynamic_cast` in every delegate's `Equal()` | `DelegateCast<T>()`: each delegate class's `CastTo()` matches its own type ID or asks its base class, the same answers `dynamic_cast` gives along the delegate hierarchy |
| `std::dynamic_pointer_cast` of the message in an async `Invoke()` | `MsgCast<T>()`: each message class reports its type ID |
| `std::function::target_type()` in `DelegateFunction::Equal()` | the callable's type ID, recorded by `MakeDelegate()` from a lambda or other callable (see the limit below) |
| `std::type_index` for DataBus and Participant topic type checks | `dmq::TypeKey`, a type ID |
| `typeid` in MessageSerialize's parse handler | the parse handler gets a `dmq::TypeId` |

A type ID is the address of a static variable that exists once per type (`TypeIdOf<T>()`, an inline variable since C++17). With RTTI on, the helpers are plain `dynamic_cast`, `std::dynamic_pointer_cast` and `std::type_index`, so nothing changes.

**Limits without RTTI:**
1. **Delegates made from a `std::function` object.** Its callable's type is erased, so such a delegate equals only its own copies. Removing it by making a new delegate from the same `std::function` (`signal -= MakeDelegate(stdFunction)`) doesn't match: keep the delegate you added and remove that. Delegates made from a lambda or other callable object directly (`MakeDelegate([](int) {...})`, or an `auto` variable) compare as with RTTI.
2. **Build the whole program one way.** `DMQ_NO_RTTI` changes class layouts (`DelegateBase` and `DelegateMsg` gain a virtual function), so every file that includes DelegateMQ must agree, as `-fno-rtti` normally requires anyway.
3. **Shared libraries.** A type ID is an address, so two binaries (an executable and a DLL) can disagree about one type. Within one binary, which is the embedded case, it's exact.

**Measured** (`-Os`, `--gc-sections`): bare metal on a Cortex-M4, 29,780 → 28,108 bytes of code (−5.6%); FreeRTOS on a Cortex-M3 with async delegates, 211,748 → 209,364 bytes (−1.1%). Tested: the whole unit-test app with RTTI off (CI: GCC and MSVC), and `bare-metal/qemu`'s Cortex-M0 target, which builds with `-fno-rtti`.

### No Heap After Startup (Static Pools)

Many safety standards and coding rules (MISRA C++:2023 Rule 21.6.1, DO-178C and IEC 61508 practice) forbid dynamic allocation once the system is running: everything is allocated during startup, so a long-running system can't fragment or exhaust the heap. DelegateMQ supports this with its fixed-block allocator in static pools.

**Workflow:**
1. Build with `DMQ_ALLOCATOR`. By default the pools grow on demand from the heap and never shrink (heap-blocks mode): convenient for development.
2. Run the application under its heaviest load: stress tests, error and reconnect paths, the longest bursts. Then call `xalloc_print_pool_config()`. It prints, for each block size used, the most blocks in use at once, as config lines:
   ```
   #define DMQ_XALLOCATOR_STATIC_POOLS
   #define DMQ_XALLOC_POOL_32     37
   #define DMQ_XALLOC_POOL_64     7
   ```
3. Add headroom and put the lines in `DelegateMQConfig.h`. Every DelegateMQ block now comes from static memory (visible in the linker map); the heap is never used. A size set to 0 takes no memory. A full pool, or a size with no pool, faults through `BAD_ALLOC()`, so an undersized pool fails loudly rather than corrupting memory (the [fault hook](PORTING.md#capturing-the-failure-watchdog-and-fault-hooks) can record it).
4. Watch the headroom once deployed: `xalloc_get_pool_stats()` gives each pool's peak and size at run time, and `NodeReporter` sends the fullest pool to `dmq-monitor`, which warns at 90% (see [TOOLS.md](../tools/TOOLS.md#link-health)).
5. For a certification argument, the peak can also be bounded by calculation rather than only measured: with a bounded queue (`maxQueueSize`, `FullPolicy`), each thread holds at most that many messages in flight, each a fixed number of blocks.
6. Call `dmq::Init()` once at startup (after RTOS kernel initialization, before starting worker tasks) so all enabled library singletons and internal OS mutexes are constructed deterministically up front rather than lazily on first use. Allocations before the kernel runs (file-scope constructors; ThreadX's `tx_application_define()`; FreeRTOS before `vTaskStartScheduler()`) are fine: the allocator takes its lock only once the kernel can use a mutex. A system that never exits can also define `DMQ_XALLOCATOR_NO_AUTO_INIT`, which drops the static `XallocInitDestroy` (a constructor and an `atexit` destructor) from every translation unit; the pools are then built on first use or by `dmq::Init()`.

**What static pools don't cover:** allocations that don't go through DelegateMQ's allocator. A lambda whose captures exceed `std::function`'s small inline buffer allocates from the global heap (member-function delegates never do), and so does any application or third-party code. Check it rather than assume it: link with `-Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=realloc`, count the calls in the wrappers (C++ `new` calls `malloc`), and check the count doesn't change once the system runs. `os/freertos-bare-metal` (`targets/arm-m3/main.c`, Test 14) does exactly that.

**Verified:** `os/freertos-bare-metal` on a Cortex-M3 (QEMU) runs all its tests with static pools: 8 × 16 B, 48 × 32 B, 12 × 64 B, 8 × 128 B, 4 × 256 B and 2 × 1024 B blocks, 6,528 bytes (the 1024-byte blocks are one test's `new Thread`). In its Test 14, async calls, signal emits, async-wait calls, `IsrDelegate` posts and timer ticks make zero heap calls. That check found one: `AsyncWaitResultLock()` created its mutex with `new` on the first async-wait call. The library's immortal locks and singletons are now all constructed in static `.bss` storage via `dmq::detail::Immortal<T>` / `ImmortalLock` instead. With `configSUPPORT_STATIC_ALLOCATION` the FreeRTOS port's mutexes also live inside their objects, and the build below has no FreeRTOS heap to call.

**RTOS objects without the RTOS heap.** On FreeRTOS, `Thread::SetStackMem()` and `SetQueueMem()` give a thread a static stack and queue; with `configSUPPORT_STATIC_ALLOCATION` its control blocks, semaphores and every `dmq::Mutex` are inside their objects. A project can then build with `configSUPPORT_DYNAMIC_ALLOCATION = 0` and no `heap_x.c`, so a FreeRTOS allocation anywhere fails to compile or link, the evidence a certification review asks for:

```cpp
static StackType_t stack[1024];
static uint8_t queueMem[dmq::os::Thread::QueueMemSize(16)];

dmq::os::Thread worker("Worker", 16);
worker.SetStackMem(stack, 1024);
worker.SetQueueMem(queueMem, sizeof(queueMem));
worker.CreateThread();      // no FreeRTOS heap: faults without the two calls above
```

`os/freertos-bare-metal`'s `arm-m3-static` target (`-DFREERTOS_STATIC_ONLY=ON`, `main_static.cpp`) is that build on a Cortex-M3 under QEMU: `dmq::Init()`, async, async-wait, signal and timer calls, threads exited and created again on the same memory (also after exiting themselves), and destroyed threads' memory reused by new ones, with no `malloc` call either. A thread on a static stack is deleted by the task that calls `ExitThread()`, so its stack and `Thread` object can be reused as soon as that returns; deleting the `Thread` from its own callback faults. CMSIS-RTOS2 has the same two calls (`stack_mem`, `mq_mem`); its control blocks come from the implementation (Keil RTX5's object pools, Zephyr's slabs). ThreadX and Zephyr have the same two calls (stack and queue in bytes; a Zephyr stack from `K_THREAD_STACK_DEFINE()`), and NuttX has `SetStackMem()` (its queue is a POSIX message queue from the kernel's pool); without them `CreateThread()` allocates from the heap, once per thread.

Startup still allocates: DataBus registrations and the delegates the application creates, from DelegateMQ's allocator (static pools above), and on a port or configuration without static RTOS objects, thread stacks and queues from the RTOS's own allocator. That's the "allocate during startup" part of the rule.

### Variadic Logging & Formatting (`<cstdarg>` / `<cstdio>`)

MISRA C++:2023 Rules 21.10.2 and 21.10.3 forbid C variadic functions (`va_list`, `...`) and `<cstdio>`. Two library headers use `va_list` + `vsnprintf()` into stack-allocated fixed buffers (no heap), both annotated with `__attribute__((format(__printf__, ...)))` on GCC/Clang so format/argument mismatches are caught at compile time:

- `extras/util/Log.h` — portable `DMQ_LOG_ERR/WRN/INF/DBG` formatting (`DMQ_LOG_LINE_SIZE`). Define `DMQ_LOG_LEVEL=0` in a strict MISRA build to compile out all log calls.
- `extras/databus/NodeReporter.h` — `SetLastEvent(const char* format, ...)` for optional `dmq-monitor` status text (compiled only when `NodeReporter.h` is included).

### Dynamic Memory & Placement-New Details

- **Immortal singletons and locks (`delegate/Immortal.h`).** Library singletons and process-lifetime locks (`DataBus`, `ThreadMonitor`, `Timer`, `IsrDelegates`, `xallocator`, `DelegateAsyncWait`, `StdioSink`, and the OS thread ports' registries) are constructed in static `.bss` storage via `dmq::detail::Immortal<T>` / `ImmortalLock` and deliberately never destroyed, avoiding static destruction-order undefined behavior and avoiding single-threaded `__cxa_guard_*` calls on embedded toolchains. On desktop builds with exceptions enabled, an RAII unwind guard resets the state if a constructor throws; under `-fno-exceptions` it compiles away.
- **`xallocator` pools.** `xallocator`'s default configuration takes its fixed blocks from the heap as needed and recycles them (heap-blocks mode). `DMQ_XALLOCATOR_STATIC_POOLS` takes every block from static memory instead; see [No Heap After Startup](#no-heap-after-startup-static-pools).
- **Placement-new and manual destruction.** Placement-new appears in `delegate/Immortal.h` (with `std::launder`), `extras/allocator/xallocator.cpp` & `xnew.h`, `extras/databus/DataBus.h` (last-value-cache in-place reconstruction, exception-safe for throwing move/copy constructors), and the desktop shared-memory transports (`LinuxShmTransport.h`, `Win32ShmTransport.h`). In MISRA C++:2023 these are standard documented deviations rather than silent defects.

### Global State & Shutdown Order

- `DataBus` and `ThreadMonitor` are process-wide immortal singletons (`dmq::detail::Immortal<T>`) with consistently mutex-guarded internal state. Because they are never destroyed at exit, static `ScopedConnection` destructors cannot race against a destroyed `DataBus`; however, `~ThreadMonitor()` does not run at process exit, so applications that call `ThreadMonitor::Enable()` must call `ThreadMonitor::Disable()` before `main()` returns (see [APP-GUIDE.md](APP-GUIDE.md#shutdown-order)).
- Global/static state is generally discouraged in safety-critical guidance, though a process-wide pub/sub registry structurally requires it; every internal access is guarded, and `dmq::Init()` makes startup order explicit.
- **Windows DLLs:** because these singletons live in inline/header-defined static storage, each Windows DLL gets its own separate instance unless DelegateMQ is linked statically into one binary or a single shared instance is exported across the DLL boundary.

---

## Findings Table

| Category | Finding | Severity | Where |
|---|---|---|---|
| RTTI | Optional: builds with `-fno-rtti`/`/GR-` (`DMQ_NO_RTTI`) | Positive | `DelegateCast.h` |
| Iostreams | Removed from core, extras, and embedded ports (3.0) | Positive | `ByteWriter.h`, `ByteReader.h` |
| Casts | 0 C-style casts in C++17 builds; `-Wold-style-cast -Werror` enforced in CI for core/extras/Linux/FreeRTOS/ThreadX/CMSIS-RTOS2/M0 (remaining ports cleaned locally) | Positive | `cmake_clang.yml`, `embedded_ports_compile.yml` |
| Casts | `reinterpret_cast` confined to low-level boundary files | Positive | `Immortal.h`, allocator, serializers, transports, OS adapters |
| Conversions | 0 `-Wconversion`/`-Wsign-conversion`/`-Wshadow`/`-Wundef`/`-Wformat=2` warnings (`-Werror` in CI for covered ports/transports) | Positive | `cmake_clang.yml`, `embedded_ports_compile.yml` |
| Variadic / CRT | `va_list` + `vsnprintf` in `Log.h` (compiles out at `DMQ_LOG_LEVEL=0`) and `NodeReporter.h` | Moderate (MISRA deviation) | `extras/util/Log.h`, `extras/databus/NodeReporter.h` |
| Banned CRT | None found (`sprintf`/`strcpy`/`strcat`/`atoi`/`gets`/`rand`) | Positive | library-wide |
| Dynamic memory | Allocator gating verified correct via inheritance | Positive | `Delegate.h`, `Signal.h`, `TimerDelegate.h` |
| Dynamic memory | Static pools + FreeRTOS `configSUPPORT_DYNAMIC_ALLOCATION = 0`: verified zero heap | Positive | `xallocator.cpp`, `FreeRTOSThread.cpp` |
| Static init & globals | Guard-free `Immortal<T>` singletons/locks + optional `dmq::Init()`; guarded `DataBus` | Positive / Minor | `Immortal.h`, `DelegateMQ.h`, `DataBus.h`, `ThreadMonitor.h` |
| Toolchain / Atomics | Compile-time `gthr-single` & `libc++` guards; CI-enforced zero M0 RMW & zero `__cxa_guard_*` | Positive | `DelegateOpt.h`, `embedded_ports_compile.yml` |
| UB-prone patterns | Placement-new + `std::launder`/manual dtor, confined and reviewed | Minor (MISRA deviation) | `Immortal.h`, `xallocator.cpp`, `DataBus.h`, `*-shm` |
| Format strings | No non-literal format strings; printf-format checked on GCC/Clang | Positive | `Log.h`, library-wide |
| Multiple inheritance | Only "concrete base + interfaces" shape used | Positive | library-wide |
| Recursion | None found | Positive | library-wide |

---

## Notes for Safety-Conscious Integrators

- If your target requires `-fno-rtti` and `-fno-exceptions`, DelegateMQ builds that way (`DMQ_NO_RTTI`, `DMQ_ASSERTS`). See [RTTI Is Optional](#rtti-is-optional-dmq_no_rtti) for the one behavior difference.
- Call `dmq::Init()` once after RTOS kernel initialization (and `dmq::log::InitStdioSink()` if using `StdioSink`) so every library singleton and OS mutex is created deterministically before worker tasks start.
- If your certification process forbids `<cstdarg>`/`<cstdio>` variadic logging, set `DMQ_LOG_LEVEL=0` (or document a deviation for `extras/util/Log.h`, and avoid `extras/databus/NodeReporter.h`).
- If your build must not use the heap once running, build with `DMQ_ALLOCATOR` and `DMQ_XALLOCATOR_STATIC_POOLS`, size the pools from `xalloc_print_pool_config()`, and verify with wrapped `malloc` (and `configSUPPORT_DYNAMIC_ALLOCATION = 0` on FreeRTOS). See [No Heap After Startup](#no-heap-after-startup-static-pools).
- If `ThreadMonitor::Enable()` is used in a process that exits cleanly, call `ThreadMonitor::Disable()` before `main()` returns.
- None of the above are defects in the ordinary correctness sense — see [Test and sanitizer coverage](#whats-already-handled-well) above, plus the sample-project builds referenced throughout `CLAUDE.md`: this code is exercised across desktop sanitizers, QEMU targets, and hardware boards. The remaining items are gaps specifically against *safety-standard style conventions*, which are a stricter and different bar than "does it work."
