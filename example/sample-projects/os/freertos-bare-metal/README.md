# DelegateMQ FreeRTOS Bare Metal Example

This sample project demonstrates how to integrate **DelegateMQ** into a **FreeRTOS** environment. It uses the FreeRTOS Windows Simulator (Win32) to provide a "bare metal" feel on a desktop development environment, and also builds for a Cortex-M3 run on QEMU (see "On a Real Cortex-M" below), showcasing the library's ability to handle asynchronous dispatching, thread-safe signals, and timers within an RTOS.

## Features Demonstrated

1.  **Unicast & Multicast Delegates**: Basic function pointer and member function wrapping.
2.  **Lambda Support**: Using C++ lambdas with captures as delegate targets.
3.  **Cross-Thread Dispatch**: Using `dmq::os::Thread` (FreeRTOS port) to safely send delegate messages from one task to another.
4.  **Thread-Safe Signals**: Using `MulticastDelegateSafe` to handle connections and emissions across multiple tasks.
5.  **RAII Connections**: Using `ScopedConnection` to automatically manage the lifetime of signal-slot connections.
6.  **RTOS Timers**: Integrating DelegateMQ's timer system with the FreeRTOS tick/timer daemon.
7.  **Event-Driven Timers** (Test 13): a task runs `Timer::ProcessTimers()` only when a timer is due, waiting for `Timer::GetNextExpiry()` or a notification from `Timer::SetScheduleChangedHandler()`, instead of every 10 ms. Checks `GetNextExpiry()` (no timer, the earliest of two, overdue), that one-shots fire on time (also one started while the driver waits for a later deadline), and that a 100 ms periodic timer wakes the driver about 11 times in a second, where a 10 ms poll wakes it 105 times. With `configUSE_TICKLESS_IDLE`, that's what lets the kernel sleep the CPU between deadlines.
8.  **Start Gate** (Test 9): two threads held at one `StartGate` run nothing, at any priority, until it opens; a held thread with a full queue exits without blocking; a thread created before the scheduler started is held, then runs; then the portable gate tests.
9.  **Idle Handler Self-Delete** (Test 10): a thread's idle handler exits and deletes its own `Thread` (allowed on FreeRTOS), and the loop returns without touching it.
10. **Cortex-M only** (`-DBM_TARGET=arm-m3`, see below): `Timer` from a hardware ISR (Test 11), `IsrDelegate` from a hardware ISR (Test 12), no heap once running (Test 14), the stack high-water mark (Test 15), `HighResClock` and `ThisThread::sleep_until()` (Test 15b), thread priority bands (Test 15c), `dmq::CountingSemaphore` (Test 15d) and the watchdog hook (Test 16, last because it ends the run).

## Prerequisites

*   **CMake** (3.16 or higher)
*   **Visual Studio** (Windows is required for the FreeRTOS Win32 simulator)
*   **FreeRTOS Source**: This project assumes the FreeRTOS kernel source is available in `external/FreeRTOS` (fetched by `01_fetch_repos.py`).

## Build Instructions

Because FreeRTOS uses a Win32-specific port for the simulator, you **must** build the project for the `Win32` (x86) architecture. 64-bit builds are not supported by this specific FreeRTOS port.

### Using the standard script
From the root `DelegateMQ` directory:
```powershell
python scripts/03_generate_samples.py
python scripts/04_build_samples.py
```

### Manual Build
1. Create a build directory:
   ```powershell
   cmake -A Win32 -B build .
   ```
2. Build the project:
   ```powershell
   cmake --build build --config Release
   ```

## On a Real Cortex-M: QEMU (`-DBM_TARGET=arm-m3`)

The same tests (`main_delegate.cpp`) also build for a real Cortex-M3 and run on QEMU's `mps2-an385` board, with the FreeRTOS `GCC/ARM_CM3` port instead of the Win32 simulator. That build adds **Test 11**: a hardware timer interrupt (the CMSDK APB timer, IRQ 8, at a priority allowed to use the FromISR API) calls `dmq::util::Timer::Start()`/`Stop()`, which take `Timer::GetLock()`, a `dmq::CriticalSection`, while a task does the same and the FreeRTOS timer task runs `ProcessTimers()`. On FreeRTOS that is `FreeRTOSCriticalSection`, which must detect the interrupt and use `taskENTER_CRITICAL_FROM_ISR()`: with detection forced off, the Cortex-M port's own `configASSERT` (no task-level critical section inside an interrupt) ends the run.

It also adds **Test 12**: the same interrupt posts to a `dmq::util::IsrDelegate` whose target is async, to a worker thread. A drain task runs `IsrDelegates::ProcessAll()`, woken by the post handler, which gives its semaphore with `xSemaphoreGiveFromISR()`. Every post must reach the worker once and in order; with the drain task paused, the posts the ring can't hold must be dropped and counted, never blocking the interrupt.

**Test 14**: no heap once the system is running. This target builds with `DMQ_ALLOCATOR` in static pools (`targets/arm-m3/target.cmake`, about 4 KB: the peaks `xalloc_print_pool_config()` measured for the whole run, plus headroom), and links with `-Wl,--wrap=malloc,calloc,realloc` so `main.c` counts every heap call, C++ `new` included. After startup, 500 async calls, 500 signal emits to an async slot, 50 async-wait calls, `IsrDelegate` posts and 10 ms timer ticks must all reach the worker thread with the heap-call count unchanged. If it changes, the test prints the last call's size and caller address for `addr2line`.

**Test 15**: the stack high-water mark (`Thread::GetStackSize()`, `GetStackFreeMin()`, from `test/portable/StackPortableTest.h`). A thread that goes down by about half its free stack must show the reading drop, and the last reading must still be there after `ExitThread()`. On QEMU the code runs on the stack FreeRTOS reports, so this checks the real measurement, not only the plumbing.

**Test 15d**: `dmq::CountingSemaphore` on FreeRTOS's counting semaphore (`test/portable/CountingSemaphorePortableTest.h`): the initial count, `Wait()` timing out at zero, `Signal()` refusing past the maximum, `dmq::Semaphore` staying binary, and a pool of 3 tokens that a worker thread returns. On the `arm-m3-static` target the semaphore is `xSemaphoreCreateCountingStatic()`, with no heap.

**Test 16**, last because it ends the run: the watchdog hook (`dmq::os::SetWatchdogHook()`). Two watched threads hang, one blocked forever on a semaphore and one spinning in `SpinForever()`, and a checker task calls `Thread::WatchdogCheckAll()`. The hook must see both (one pass reports every hung thread), recording each one's stall time and the program counter FreeRTOS saved for it; then `WatchdogHandler()` (`targets/arm-m3/fault.cpp`) runs once, checks the records and ends the run. The spinning thread's saved PC must be inside `SpinForever()`; the blocked one's resolves to `xQueueSemaphoreTake` (`arm-none-eabi-addr2line -f -e delegate_app <pc>`).

Needs `arm-none-eabi-gcc` and `qemu-system-arm`; runs on Windows and Linux:

```shell
cmake -B build-arm-m3 -G Ninja -DBM_TARGET=arm-m3 .
cmake --build build-arm-m3
qemu-system-arm -M mps2-an385 -cpu cortex-m3 -kernel build-arm-m3/delegate_app -nographic -semihosting-config enable=on,target=native
```

QEMU exits with status 0 when every test passed.

### No FreeRTOS Heap (`-DFREERTOS_STATIC_ONLY=ON`)

The same Cortex-M3 target, built with `configSUPPORT_DYNAMIC_ALLOCATION = 0` and no `heap_x.c`: a call to any FreeRTOS allocating API doesn't compile, and one hidden in the kernel doesn't link. It runs `main_static.cpp` instead of the full tests. Every task, queue, semaphore and mutex is static: the sample's own tasks with `xTaskCreateStatic()`, DelegateMQ's threads with `Thread::SetStackMem()` and `SetQueueMem()`, and DelegateMQ's mutexes and semaphores inside their objects.

- **Static 1:** a worker on a static stack and queue runs 600 async calls and signal emits, 30 async-wait calls and timer ticks.
- **Static 2:** `ExitThread()` and `CreateThread()` again on the same stack and queue, 5 times, then 3 times after the thread exited itself from its own callback (its task parks, and the next `CreateThread()` deletes it before reusing the stack).
- **Static 3:** 3 `Thread` objects created and destroyed in turn on the same stack and queue.

None of it may call `malloc` (counted as in Test 14), and the pools' peaks are printed at the end.

```shell
cmake -B build-arm-m3-static -G Ninja -DBM_TARGET=arm-m3 -DFREERTOS_STATIC_ONLY=ON .
cmake --build build-arm-m3-static
qemu-system-arm -M mps2-an385 -cpu cortex-m3 -kernel build-arm-m3-static/delegate_app -nographic -semihosting-config enable=on,target=native
```

`build_all.py` runs it as target `arm-m3-static`.

`targets/arm-m3/`:
- `toolchain.cmake`: compilers and flags, and the FreeRTOS port (`GCC/ARM_CM3`) and heap (`heap_4`) for DelegateMQ's `External.cmake`.
- `startup.c`: vector table with the kernel's SVC, PendSV and SysTick handlers and the timer interrupt; fault handlers that report and end the run.
- `main.c`: FreeRTOS hooks, and newlib's malloc lock (tasks allocate concurrently).
- `bsp.c`: the timer interrupt (`bsp.h`), and `BspExit()`.
- `fault.cpp`: DelegateMQ's fault handlers (`DMQ_CUSTOM_FAULT_HANDLER`), which print and exit instead of halting.
- The newlib syscalls over semihosting and the linker script are the [bare-metal/qemu](../../bare-metal/qemu/README.md) sample's (`targets/common/retarget.c`, `targets/arm-m4/flash.ld`).

`FreeRTOSConfig.h` adds the Cortex-M settings (interrupt priorities, newlib reentrancy) under `__ARM_ARCH`. On Windows, QEMU delivers timer interrupts at the host's coarse timer granularity, so Test 11 sees fewer interrupts and takes several seconds; its checks don't assume a rate. `build_all.py` builds and runs this target on both platforms (`full_suite.QEMU_TARGET_SAMPLES`).

## Project Structure

*   `main.c`: The application entry point. Initializes the FreeRTOS heap and starts the scheduler.
*   `main_delegate.cpp`: Contains the DelegateMQ test logic and FreeRTOS task definitions.
*   `FreeRTOSConfig.h`: Standard FreeRTOS configuration file tailored for this demo.
*   `CMakeLists.txt`: Build configuration that pulls in the DelegateMQ library and FreeRTOS kernel sources.

## How it Works

The example starts a "MainTask" which executes a suite of tests. One of the key tests creates a `dmq::os::Thread` object named "WorkerThread". When an asynchronous delegate is invoked on this thread, DelegateMQ wraps the call into a message and posts it to a FreeRTOS queue. The "WorkerThread" (running its own event loop) retrieves the message and executes the delegate in its own context.

This architecture allows for safe, non-blocking communication between tasks without the need for manual semaphore management or complex shared state.
