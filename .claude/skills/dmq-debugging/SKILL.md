---
name: dmq-debugging
description: "Finding the cause of a DelegateMQ failure. Use when a test, sample or board crashes, hangs, faults or fails only sometimes (an intermittent or flaky failure), when a running system misbehaves (messages lost, a thread stalls, a node goes silent), or when diagnosing with dmq-spy, dmq-monitor, dmq-thread, the MCP server (including MQTT commands), Wireshark, sanitizers or QEMU."
---

# Debugging DelegateMQ

Find the cause before changing code: a stack, a log line or a counter that explains the failure. Tests and fixes then follow skill `dmq-testing`; library changes follow `dmq-library` (and `dmq-rtos-port` for ports, timers and ISR code). Boards on this PC: user skill `boards` (ask before opening COM3). Linux and sanitizer runs: user skill `linux-box`.

## Check the silent failures first

Most "DelegateMQ lost my message" reports are one of these, and none of them logs anything by default. `docs/APP-GUIDE.md` lists them under its Checklist and Pitfalls.

- Nothing calls `Timer::ProcessTimers()`: no timer fires, so `NetworkNode`/`LinkNode` never receive, ACK or retry. Since 4.0.0 a node reports `TIMER/NOT_DRIVEN` after `DMQ_TIMER_STALL_TIMEOUT`.
- A `ScopedConnection` from `Connect()`/`Subscribe*()` was discarded: it disconnected at once.
- A full queue under `FullPolicy::DROP` (reported as `THREAD/QUEUE_DROPPED` to the error handler), or `FAULT` (the default) halting.
- Reported errors nobody looks at: set `dmq::SetErrorHandler()` and a log handler, and count what arrives. `dmq::GetErrorUnhandledCount()` counts reports made with no handler set.

## The unit-test app (`delegate_app`)

**Run one suite, many times.** `DMQ_TEST` runs only the named suites and `DMQ_TEST_REPEAT` repeats them, so a failure that shows once in several full runs shows in minutes:

```
DMQ_TEST=LinkNode DMQ_TEST_REPEAT=60 build/delegate_app/Debug/delegate_app.exe > loop.log 2>&1
```

Names are the suite functions without `Tests`/`TestMain` (`TimerDelegate`, `DelegateThreads`, `LinkNode`, `DataBusDeadline`, ...); several are comma-separated, and an unknown name prints the list (`s_unitTests` in `test/unit-tests/DelegateUnitTests.cpp`, `s_dataBusTests` in `databus/DataBusTests.cpp`). Each pass prints `DMQ_TEST: pass N of M complete`, so the log shows how far it got. Use a `timeout` and send the log to a file (the scratchpad), not the terminal.

**Crash stacks.** `test/main.cpp` calls `dmq::util::InstallCrashHandlers()` (`port/fault/Fault.cpp`): an access violation or `SIGSEGV` goes to `FaultHandler()`, which prints the stacks with file and line (Windows: every thread, through DbgHelp; Linux: the crashing thread, through `backtrace()`), as a `DMQ_ASSERT` failure and the watchdog do. The faulting thread is usually not the test's: a timer, worker or receive thread. Read which code runs there and what it reaches that the test may already have destroyed. This PC has no `cdb`/`procdump`/gdb, so that print is the stack to work from.

**A crash in one suite that the failing test didn't cause** often comes from the test before it: a thread, timer or callback it left running touches memory the next test reuses. Check what the previous block in the same suite starts and how it stops.

**A failure that might be flaky.** Before treating it as caused by a change:
1. Read the assert: a timing check (sleep N ms, expect a count) on a loaded machine or in a Debug build is the usual flaky case.
2. Loop that suite (`DMQ_TEST`) with and without the change (`git stash` the change, rebuild, loop again).
3. Read the `[WRN] App: DmqErr: ...` lines just before it: the error source, code and name say what the library reported.

A flaky test is still a bug in the test: fix its synchronization (wait for a condition with a deadline instead of a fixed sleep) rather than leaving it.

**Sanitizers** (Linux, clang, on the NUC or in Docker): `-DSANITIZE=address`, `thread` or `undefined` with `-DCMAKE_BUILD_TYPE=RelWithDebInfo`, the `build-asan`/`build-tsan`/`build-ubsan` variants in `scripts/full_suite.py` (with their `*_OPTIONS`). TSan finds data races that crash rarely on Windows; ASan finds a use-after-free at the first bad access instead of a later crash. `DMQ_TEST` works there too. `python build_all.py --linux-host <user@host>` runs the Linux half from Windows.

**Heap use with `DMQ_ALLOCATOR`:** `DMQ_ALLOC_TRACK` (`test/AllocTrack.cpp`, MSVC) records the stack of every global `new`; see `docs/BUILD.md`.

## A running system

The application reports over UDP to the consoles (`DMQ_TOOLS=ON`; built here under `out/windows/tools/default/Release/`). `dmq-target` sends all of these, for checking a tool. Details: `tools/TOOLS.md`.

| Question | Tool | Application side |
|---|---|---|
| Which messages flow, how often, with what values | `dmq-spy` (port 9999): TUI, or `--echo <topic> [--json]`, `--hz`, `--bw`, `--log file --log-format csv\|json`, `--duration` | `SpyBridge` (desktop), `SpyReporter` (embedded) |
| The target's log next to its traffic | `dmq-spy` (topics `log/<level>/<tag>`) | `SpyLogSink` |
| Which nodes are up, their health counters (ACK timeouts, delivery failures, caps, pool peak) | `dmq-monitor` (port 9998) | `NodeBridge`, `NodeReporter` |
| Thread queue depth and peak, dispatch latency, handler time, stack free | `dmq-thread` (port 9998) | `ThreadMonitor` plus `NodeBridge`/`NodeReporter` |
| Values over time | PlotJuggler, fed by `dmq-spy` | as for `dmq-spy` |
| The bytes on the wire, DmqHeader fields, ACKs and retries | Wireshark with `tools/wireshark/dmq.lua` | nothing |

One unicast listener per port: close the TUI before `--echo`, or have the application send to a multicast group so several tools can listen. On Git Bash, `MSYS_NO_PATHCONV=1` before `dmq-spy --bw /`.

### The MCP server: observe, then experiment

`tools/mcp/dmq_mcp.py` reads the same packets and answers as tools: `get_status` (call first: packets and decode errors), `diagnose` (silent nodes, health errors, queues near their limit, slow dispatch, low stack, a nearly full pool, error logs, stopped topics), `list_nodes`, `list_topics`, `read_topic`, `sample_traffic`, `thread_table`, `recent_logs`. Read-only by default. Register it with `claude mcp add delegatemq -- python tools/mcp/dmq_mcp.py` (this checkout's copy; users take the PyPI package, `uvx dmq-mcp`); options and limits are in `tools/mcp/README.md`.

**Through MQTT it can also drive the system**, which turns a hypothesis into a test: started with `--mqtt-broker tcp://host:1883 --mqtt-prefix <prefix> --allow-commands [--command-topics "pump/*"]`, it adds `mqtt_state` (the JSON topics the application's `MqttBridge` exposes) and `send_command(topic, payload, watch_seconds)`. That publishes JSON to `<prefix>/<topic>/set`, which `MqttBridge` hands to the application's `JsonTopics::Accept<T>()` handler, then returns what changed over the next seconds: MQTT topics, DataBus traffic (with the spy) and new WRN/ERR log lines. One call is stimulus plus response: send the command that should trigger the bug, and read what moved and what was logged. The application needs `MqttBridge` with `Expose<T>()`/`Accept<T>()` and a broker (Mosquitto, or Python's `amqtt`); forward `JsonTopics::OnEvent()` to `DMQ_LOG_WRN` so a rejected command shows up. Commands move real hardware: each call asks for approval, and only topics the application accepts (and `--command-topics` allows) can be sent. Try it on `example/sample-projects/databus/mqtt-gateway` (the thermostat) or Pumptron.

The consoles and the MCP server see the DataBus and the reporters, not direct async calls between threads (look at `thread_table` for those), and not a core without its own reporter (only the topics that cross its link).

## Embedded targets

- **QEMU** (no board needed): `bare-metal/qemu` (`arm-m0`, `arm-m4`, `arm-m33`, RISC-V) and `os/freertos-bare-metal` (`arm-m3`, `arm-m3-static`), built under `out/<platform>/example/sample-projects/...`. Rebuild with `cmake --build <dir>`, then run `qemu-system-arm` with the machine from `scripts/full_suite.py` (`BARE_METAL_TARGETS`, `FREERTOS_QEMU_TARGETS`) and `-kernel <dir>/delegate_app -nographic -monitor none -serial none -semihosting-config enable=on,target=native`. Success prints `ALL TESTS PASSED`. The Cortex-M0 target catches atomic read-modify-write; the FreeRTOS `arm-m3` target runs critical sections from a real timer interrupt.
- **Symbols in embedded objects:** `scripts/check_objects.sh <file.o>` (`__atomic_*`, `__cxa_guard_*`, iostream, `__cxa_throw`), with the Arm toolchain on the PATH. The QEMU samples build with exceptions, so `__cxa_throw` there isn't a finding; CI compiles embedded objects without.
- **Boards:** `run.py` in each `boards/` sample flashes, reads the console and returns the suite's status. On target, `FaultHandler()` prints file and line before halting; `dmq::util::SetFaultHook()` adds the application's own capture (a log flush, a reset reason). Pumptron's F4 port (`example/pumptron/controller/platform/f4/Fault.cpp`) shows an application fault handler that reports over the console.
- **Hard faults on Cortex-M:** read CFSR/HFSR/MMFAR/BFAR and the stacked PC with the ST-LINK (STM32CubeProgrammer or openocd, `boards` skill), and map the PC with `arm-none-eabi-addr2line -e <elf>`.

## When you find it

Write down the cause in the change: what raced or leaked, the stack or log line that showed it, and how the fix closes it. Then add a test that fails without the fix (`dmq-testing`), and loop the suite that exposed it (`DMQ_TEST_REPEAT`) to show it no longer fails.
