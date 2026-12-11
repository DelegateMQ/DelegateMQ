---
name: dmq-rtos-port
description: DelegateMQ OS-port rules. Use when adding or changing anything under src/delegate-mq/port/os/ (FreeRTOS, ThreadX, Zephyr, CMSIS-RTOS2, NuttX, bare metal), touching dmq::CriticalSection, Timer::ProcessTimers()/GetLock(), ISR-callable code, Thread exit/stack ownership, FreeRTOS config guards, or atomics in embedded code.
---

# DelegateMQ OS ports, ISR safety and thread lifetime

Detailed rules behind the one-line versions in `CLAUDE.md`. They exist because each one was a real bug on real hardware or QEMU.

## Thread lifetime

A `dmq::os::Thread` must never free its own stack or control block while running on them. On a self-exit (`ExitThread()` called from the thread itself) a port sets its exit flags, cancels the queued messages (the queue itself stays) and returns; the rest of the cleanup runs in a later `ExitThread()` or `CreateThread()` from another thread, which waits for the thread to finish first (`ZephyrThread`, `ThreadXThread`, `NuttXThread`). Deleting the `Thread` object from its own callback is unsupported on ports whose kernel can't free a self-deleted thread later (ThreadX, Zephyr, NuttX, which can't join itself): the destructor faults (`DMQ_ASSERT`) rather than corrupt memory or leak. FreeRTOS's idle task does free a heap-allocated task, so FreeRTOS with a heap stack doesn't need this.

A thread on an application-provided stack (`SetStackMem()` on FreeRTOS and CMSIS-RTOS2) is different: its stack, and on FreeRTOS its control block, belong to the application, so the thread never ends itself. After `Run()` it parks, and `ExitThread()` (or, after a self-exit, the next `CreateThread()`, `SetStackMem()` or the destructor) deletes it from another thread, so the memory is free when that returns. Deleting such a `Thread` from its own callback faults.

A thread that drops a `DelegateMsg` it already accepted into its queue (at exit, `ExitPolicy::DISCARD`, or clearing leftovers) must cancel it first: `CancelThreadMsg()`/`CancelAll()` in `port/os/common/ThreadMsg.h`, which call `DelegateMsg::Cancel()`. Otherwise an async-wait sender blocked on that message waits out its full timeout (forever with `WAIT_INFINITE`). Rejecting a message in `DispatchDelegate()` (`FullPolicy::DROP`) needs no cancel: the sender sees the `false` return.

A post runs on the posting thread, so it can be in the middle of its queue send when another task's `ExitThread()` deletes the queue. On the RTOS ports `detail::DispatchGate` (`port/os/common/DispatchGate.h`) prevents that: `DispatchDelegate()` does `Enter()` (closed: report `THREAD/NOT_RUNNING`, return `false`), send, `Leave()`; `CreateThread()` `Open()`s it before the start handler can post; `ExitThread()` `Close()`s it first and calls `DrainIdle()` before deleting the queue (drain, so a sender blocked on a full queue finishes, wait for the senders inside, drain again). A failed queue or thread create undoes what it created and returns `false`, leaving the gate closed. The desktop ports don't need the gate: their queue is a member, checked and filled under the lock `ExitThread()` takes.

## ISR-safe locking: `dmq::CriticalSection`

`dmq::Mutex` / `dmq::RecursiveMutex` are real OS mutexes on every RTOS port and **cannot be acquired or created from a hardware ISR on any of them**: mutexes carry an owning-thread concept for priority inheritance. Verified against the ThreadX source: `tx_mutex_get()` and `tx_mutex_create()` both return `TX_CALLER_ERROR` for an ISR caller, on every call.

`dmq::CriticalSection` exists for the narrow set of tiny, bounded, non-blocking call sites that must work from ISR context, avoid OS-mutex creation, or avoid atomic RMWs on Cortex-M0: `Timer::GetLock()`, `RegistryCurrentThread`'s slot-claim lock (`CurrentThreadStorage.h`), `Dispatcher::m_seqNum`, `detail::NextFunctionBindId()`, `detail::Immortal<T>`'s state-transition lock, `os::detail::DispatchGate` (one shared lock for every thread's gate), and `detail::LockedAdd`/`LockedSub`/`LockedExchange`/`LockedMax` (`delegate/LockedAtomic.h`).

`Timer::ProcessTimers()` is ISR-callable only on bare metal: after the list scan it copies each expired timer's subscribers (`Signal::GetSnapshot()`, OS mutexes, allocates above `DMQ_SIGNAL_SBO_COUNT` subscribers) under `Timer::GetProcessLock()`, a `RecursiveMutex`, outside the critical section. On RTOS ports it must run in a task. On bare metal those mutexes are `NullMutex`, so an ISR caller is only safe under the rules in `Timer.h` ("Bare Metal: ProcessTimers() in an ISR"): change a timer's `OnExpired` subscriptions only while it is stopped, at most `DMQ_SIGNAL_SBO_COUNT` subscribers per timer, ISR-safe synchronous callbacks. Keep those rules, and the bare-metal samples that follow them, in step with any change to this path. Never call `GetSnapshot()` or anything else that locks or allocates under `GetLock()`. While one timer's callbacks run, `ProcessTimers()` holds `Timer::GetInvokeLock()` (recursive) and the timer's `m_slot`/`m_invoking` say so; `~Timer()` cancels copied callbacks that haven't started and waits on that lock for running ones, so it never returns with a callback still to run. Lock order: `GetInvokeLock()`, `GetProcessLock()`, `GetLock()`.

| Port | `dmq::CriticalSection` | ISR-safe? | Verified how |
|---|---|---|---|
| ThreadX | `ThreadXCriticalSection` (interrupt masking, not a `TX_MUTEX`; on SMP `_tx_thread_smp_protect()`, since masking covers one core) | Yes | Built and run: `example/sample-projects/os/threadx` (single core; the SMP branch is unverified) |
| FreeRTOS | `FreeRTOSCriticalSection` (`xPortIsInsideInterrupt()` selects `taskENTER_CRITICAL[_FROM_ISR]`) | Yes on real Cortex-M (e.g. `boards/stm32-freertos`); task-context only on the POSIX/Win32 simulators | Task path: `os/freertos`. ISR path: `os/freertos-bare-metal`'s `arm-m3` target (QEMU `mps2-an385`): a CMSDK timer interrupt calls `Timer::Start()`/`Stop()` while a task does the same; with detection forced off, the port's `configASSERT` fails the run |
| Zephyr | `ZephyrCriticalSection` (`irq_lock()`/`irq_unlock(key)`) | Yes | `os/zephyr` (`native_sim`), thread context only: the `k_timer` ISR gives a semaphore and a high-priority thread calls `ProcessTimers()` |
| CMSIS-RTOS2 | `CmsisRtos2CriticalSection` (`__disable_irq()`/`__enable_irq()`, bypassing `osMutex`) | Yes | `os/cmsis-rtos2`'s Zephyr `mps2/an385` build under QEMU (real Cortex-M3): PRIMASK set/restored, nested, from a thread and from SysTick (an `osTimer` callback), `Timer::Start()`/`Stop()` from that interrupt; also checks `detail::IsInsideCmsisRtos2Interrupt()` (IPSR). Found and fixed an ISR-safety bug in `CmsisRtos2Clock::now()` and a 64-bit `std::atomic` that didn't link |
| NuttX | `NuttXCriticalSection` (`enter_critical_section()`: interrupt masking, plus the global lock under `CONFIG_SMP`) | Yes in a FLAT build (no userspace access in PROTECTED/KERNEL) | `os/nuttx` (`sim` board): one-shot `Timer`, `FullPolicy`/`PacedDispatch` stress tests 1-10. Not from a hardware ISR |
| Bare metal (`DMQ_THREAD_NONE`) | `BareMetalCriticalSection`: ARM PRIMASK, or RISC-V `mstatus.MIE` (`csrrci`/`csrs`); IAR intrinsics; `#error` for another ARM/RISC-V compiler | Yes, both | `bare-metal/qemu`: `arm-m4` (mps2-an386), `arm-m0` (microbit/nRF51), `arm-m3-atfe` (ATfE clang), `riscv32` (virt). A real timer interrupt (SysTick, nRF51 TIMER0, CLINT) calls `ProcessTimers()` directly |
| Desktop (stdlib/Win32/Qt) | aliased to `RecursiveMutex` | N/A | Every desktop sample |

Rules:

- **Never use `dmq::CriticalSection` as a general-purpose lock.** It masks all maskable interrupts for as long as it's held. Only for something tiny and bounded (no allocation, no blocking, no OS calls) that must be ISR-safe, constant-initialized, or atomic-RMW-free on Cortex-M0. DataBus internals, a `Thread`'s queue, and anything else normally under `dmq::Mutex` must never move to it: that's a real-time correctness bug on hardware.
- **Nothing on an ISR path may need a guarded static.** A function-local static with a dynamic initializer makes the compiler call `__cxa_guard_acquire()`, and ESP-IDF's GCC calls it on every pass: it takes a FreeRTOS semaphore, which in an interrupt hangs until the interrupt watchdog fires (found on an ESP32-S3: `Timer::Start()` from an `esp_timer` ISR; QEMU passed by luck). Locks an ISR takes are constant-initialized: `dmq::detail::ImmortalLock` in `delegate/Immortal.h` (trivially destructible, constant member initializers, `constinit` where available). A constant-initialized pointer or flag needs no guard. Check with `objdump -d` for `__cxa_guard_acquire` when in doubt.
- **There is no `RecursiveCriticalSection`.** Nesting different instances in LIFO order is safe; `lock()` twice on the same instance without `unlock()` is not.
- **FreeRTOS ISR detection covers ARM Cortex-M and ESP32.** `FreeRTOSCriticalSection.h` checks `ESP_PLATFORM` first (SMP spinlock `portMUX_TYPE`, `portENTER_CRITICAL_SAFE()`, `xPortInIsrContext()`), then a host OS (`DMQ_FREERTOS_SIMULATOR`: `_WIN32`, `__linux__`, `__APPLE__`, so an arm64 host is still a simulator), then `__arm__`/`__ARM_ARCH` for `xPortIsInsideInterrupt()`, else a `pdFALSE` stub. Code that picks an ISR or task API tests `DMQ_FREERTOS_SIMULATOR`, not the OS macros. Another architecture needs its own branch. On ESP32 a lock shared by both cores must be one instance (a static, constant-initialized), never a new `FreeRTOSCriticalSection` per call.
- **New RTOS:** use `port/os/threadx/ThreadXCriticalSection.h` as the reference, with that RTOS's true interrupt-masking primitive, never its mutex.
- **Bare metal on a new architecture:** `BareMetalCriticalSection.h` branches internally (host OS no-op first, so an ARM or RISC-V Linux host still builds / IAR / `__riscv` with GCC or clang / `__arm__` with GCC or clang / ARMCC 5 / `#error` on another ARM, RISC-V or AArch64 compiler), and `BareMetalClock.h` uses it; add a branch, not a parallel `port/os/bare-metal-<arch>/` tree. Save the old interrupt state to a local and store it in the member only after masking, and give every masking `asm` a `"memory"` clobber. Check the architecture macro before any `__GNUC__`/`__clang__` check (that ordering once made RISC-V try to assemble ARM `cpsid`/`cpsie`).

## Atomics in embedded code

- **No 64-bit `std::atomic` in embedded ports.** On 32-bit Cortex-M it's a libatomic call, and arm-none-eabi ships no libatomic. Keep time stamps as 32-bit counts with wrap-safe unsigned differences: `FreeRTOSThread` and `CmsisRtos2Thread` store `dmq::Clock` counts; `ThreadXThread`, `ZephyrThread` and `NuttXThread` store milliseconds (NuttX's clock is nanoseconds, which would wrap 32 bits in 4 s). `os/zephyr`'s `mps2/an385` QEMU build is the link check (it failed with `undefined reference to __atomic_load_8`). Desktop-only ports may keep 64-bit atomics.
- **No atomic read-modify-write** in `delegate/`, `extras/`, `port/os/common/` or the embedded ports (`fetch_add`, `++`/`--` on an atomic, `exchange`, `compare_exchange`). Cortex-M0 has no `LDREX`/`STREX` (`bare-metal/qemu`'s `arm-m0` is the check). Single writer: `store(load() + 1)`. Several writers: `dmq::detail::LockedAdd<Tag>()` etc. `scripts/check_rules.py` can't see `++`/`--` on an atomic.

## FreeRTOS port portability

The FreeRTOS port builds against many packagings (vendor SDKs, ESP-IDF, STM32duino FreeRTOS, the POSIX/Win32 simulators), each with its own `FreeRTOSConfig.h`:

- Include kernel headers through `port/os/freertos/FreeRTOSHeaders.h`, never `FreeRTOS.h`/`task.h` directly (ESP-IDF puts them under `freertos/`).
- Never assume an optional kernel feature is on. Guard it with its config macro (e.g. `xTaskCreateStatic()` only `#if (configSUPPORT_STATIC_ALLOCATION == 1)`; STM32duino leaves it 0), and fault with `DMQ_ASSERT` where an API needs it.
- Every allocating call (`xTaskCreate()`, `xQueueCreate()`, `xSemaphoreCreate*()`, `pvPortMalloc()`) only `#if (configSUPPORT_DYNAMIC_ALLOCATION == 1)`. With static allocation, kernel objects live inside their DelegateMQ objects (`...Static()`). `os/freertos-bare-metal`'s `arm-m3-static` target (no `heap_x.c`) fails on any unguarded one.

## Creating OS primitives

A mutex, semaphore or condition variable constructor checks the create call with `DMQ_ASSERT_TRUE` (`ThreadXMutex.h` is the reference). Not `assert` (compiled out under `NDEBUG`), not `configASSERT`/`__ASSERT` (empty unless the application's RTOS config defines them): a failed create (FreeRTOS heap exhausted, CMSIS `osMutexNew()` NULL, a `pthread_mutex_init()` error) would leave a null handle that `lock()` then silently skips, so the "mutex" protects nothing. The same goes for every wait-forever lock (`xSemaphoreTake(portMAX_DELAY)`, `osMutexAcquire(osWaitForever)`, `tx_mutex_get(TX_WAIT_FOREVER)`, `k_mutex_lock(K_FOREVER)`, `pthread_mutex_lock()`): it fails only on misuse, such as a call from an ISR, and carrying on would run the section unlocked, so `lock()` asserts on its result. So do the setup calls whose failure changes what the primitive is: `pthread_mutexattr_settype(PTHREAD_MUTEX_RECURSIVE)` refused would leave a recursive mutex that deadlocks on the first nested lock. A rule like this applies to every port at once: when you fix one port, grep the others for the same call. `BAD_ALLOC()` isn't defined yet when `DelegateOpt.h` includes these headers.

## NuttX notes

The NuttX port is verified via `example/sample-projects/os/nuttx` (`sim` board, `CONFIG_LIBCXX`): Thread/Mutex/Semaphore/DelegateQueue/Clock/CriticalSection all exercised. See that sample's README for the toolchain (libstdc++/RTTI) and the two NuttX/mkdeps build quirks it works around.

## Verify

Run the sample for the port you changed (table above), `python scripts/check_rules.py`, and for embedded objects `scripts/check_objects.sh <file.o>...` (no `__atomic_*`, `__cxa_guard_*`, iostream or `__cxa_throw`).
