---
name: delegatemq
description: "Writing or reviewing application code that uses the DelegateMQ C++ library (DelegateMQ.h, dmq:: namespace) - async/remote delegates, Signal/ScopedConnection, dmq::os::Thread, DataBus publish/subscribe, Timer, IsrDelegate, transports and serializers, on desktop, RTOS or bare metal. Use before generating DelegateMQ code, and when debugging callbacks that never fire, crashes at shutdown, stalls or dropped messages."
---

# Using DelegateMQ in an application

DelegateMQ's API has changed over time (for example, the remote path now uses `dmq::ByteWriter`/`dmq::ByteReader`, not iostreams). Don't rely on remembered APIs: read the docs that ship with the copy of the library this project uses.

## 1. Read the docs from the project's own copy

Find the DelegateMQ checkout in the project (a submodule, `FetchContent` download in the build folder, a PlatformIO `.pio/libdeps/*/DelegateMQ`, or a vendored folder): search for `DelegateMQ.h` and go to the folder holding `docs/` (and `llms.txt`, if present). Search tools often skip gitignored folders, so if a search finds nothing, look in `build/_deps/*delegatemq*` and `.pio/libdeps/*/DelegateMQ` directly before falling back to the GitHub copy. Then read, in this order:

1. `docs/APP-GUIDE.md`: the rules for application code (setup, threads, connections, timers, interrupts, shutdown order, DataBus, remote, Pitfalls, Checklist). Read it whole before writing code.
2. `llms.txt`: API overview and the key patterns, with "Known Constraints and Gotchas".
3. As needed: `docs/DATABUS.md`, `docs/SIGNALS.md`, `docs/BUILD.md`, `docs/PORTING.md` (hardware watchdog, embedded toolchains), `docs/INTEROP.md` (Python/C#), `tools/TOOLS.md`.
4. Start from the nearest sample (table at the top of `APP-GUIDE.md`) and copy its structure and shutdown sequence.

If no local copy is found, use https://github.com/DelegateMQ/DelegateMQ (`docs/APP-GUIDE.md`, `llms.txt`), and say that the docs may not match the version the project uses.

## 2. Rules that cause most bugs

These hold in every application. The guide explains each one.

- **Store every connection.** `Signal::Connect()` and every `Subscribe*()` return a `[[nodiscard]]` `dmq::ScopedConnection`; discarding it disconnects at once, with no callbacks and no error. Keep it in a member.
- **Shutdown order:** stop the emitters (network nodes, timer loop, producers), then `ExitThread()` the worker explicitly, then destroy the object. Never rely on `~Thread()`. Objects created and destroyed at runtime are bound with `std::shared_ptr`, not raw `this`.
- **Handlers must return.** A handler looping forever blocks `ExitThread()`, which faults after `DMQ_HANG_TIMEOUT_MS` (30 s) without a message finishing (`THREAD/WAIT_HUNG`, naming the thread). Loop on a stop flag, or use a `Timer`; give a handler that must run longer a larger limit.
- **Non-blocking async arguments are copied one way.** Take `std::string`, not `const char*`. Out-parameters need an async-wait call (`WAIT_INFINITE` or a timeout), and a call with a timeout must check `IsSuccess()` (or use `AsyncInvoke()`'s `std::optional`). An async-wait call without a timeout waits forever (`WAIT_INFINITE`, not covered by the hang limit): pass one sized to the work.
- **Something must call `Timer::ProcessTimers()`**, from a task (on RTOS ports, never an ISR). `NetworkNode` and `LinkNode` do nothing without it (they report `TIMER/NOT_DRIVEN` after 2 s). Connect timers with `MakeTimerDelegate`.
- **ISRs reach threads only through `dmq::util::IsrDelegate::Post()`**, never an async delegate, `Signal` or DataBus call. Bulk data from an ISR goes through `dmq::util::SpscRing`.
- **Choose each queue's `FullPolicy`.** The default `FAULT` halts when the queue is full; use `DROP` (with `SetDroppedHandler()`) or `TIMEOUT` for fast or untrusted sources.
- **DataBus:** one C++ type per topic (a mismatch faults); `Subscribe` with a two-argument `MakeDelegate` plus `&m_thread`, and a handler taking `const T&`. Handle `TIMEOUT` (still retrying) and `OnDeliveryFailed` (gave up) differently.
- **Includes:** `#include "delegate-mq/DelegateMQ.h"`, and `"delegate-mq/<path>"` for any other library header (a transport, `extras/...`), with the folder holding `delegate-mq/` (`src`) on the include path. DelegateMQ before 4.0.0 used `"DelegateMQ.h"` with `src/delegate-mq` on the path: match the version in the project.
- **Same options everywhere:** every file that includes DelegateMQ uses the same `DMQ_*` options and RTTI setting.
- **MCU firmware:** `printf`/`snprintf`, not `std::cout` (one use links ~160–200 KB of iostreams). Set `DMQ_ALLOCATOR` and `DMQ_ASSERTS` and build optimized.

## 3. Library rules don't apply to application code

The repository's `CLAUDE.md` holds rules for changing the library itself (no `std::vector`, no capturing lambdas, no exceptions). Application code doesn't follow them: use whatever the platform allows. See "Library Rules That Don't Apply to Application Code" in `APP-GUIDE.md`.

## 4. Debugging a running system

If the `delegatemq` MCP server is connected (its tools: `get_status`, `diagnose`, `thread_table`, ...), look at the live system before reasoning from the code: `get_status` (is data arriving?), then `diagnose`, then `thread_table`, `list_nodes`, `recent_logs` or `sample_traffic` for the detail. It sees only what the application reports through `SpyBridge`/`SpyReporter` and `NodeBridge`/`NodeReporter`; to connect it from a clone of the repository, `pip install -r tools/mcp/requirements.txt`, then `claude mcp add delegatemq -- python tools/mcp/dmq_mcp.py`; setup and options are in `tools/mcp/README.md`. Without it, the same data is in the `dmq-spy`, `dmq-monitor` and `dmq-thread` consoles (`tools/TOOLS.md`).

If `send_command` is offered, you can drive the system to reproduce a problem or check a fix: state the command and why before sending it, start with values inside the normal range, and read the changes it returns. It acts on the real system, which may be hardware.

## 5. Before finishing

Go through the Checklist at the end of `APP-GUIDE.md` against the code you wrote, and its Pitfalls for the transports and ports in use.
