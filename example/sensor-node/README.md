# Sensor Node

A sensor node for the Espressif **ESP32-S3** (dual-core Xtensa LX7, Wi-Fi) and a PC client that monitors and commands it over the network. The node's work is split across threads that talk only through DelegateMQ, so none of them shares state or takes a lock.

DelegateMQ is platform independent, so the whole system was built and tested on **Windows and Linux** first, with stand-ins for the board's peripherals. The same application code (`node/app`) runs on the board; only a small platform layer changes. The simple, single-app board demo is [boards/esp32s3-devkitc](../sample-projects/boards/esp32s3-devkitc/README.md).

**Status:** the same `node/app` code runs on four platforms, and the PC client's self-test passes against each: the desktop (Windows, Linux), ThreadX (its Linux port), Zephyr (`native_sim`), all three run by `build_all.py`, and an ESP32-S3-DevKitC-1 N8R8 over Wi-Fi (FreeRTOS under ESP-IDF). On the board the fast signal is still the generated test sine; the ADC is next.

## Architecture

Data flows one way through the threads: `SampleThread` and `ControlThread` produce, `NetThread` publishes to the PC. Commands flow back: `NetThread` receives them, the DataBus hands them to `ControlThread`.

| Thread | Core (ESP32-S3) | Work |
| :--- | :--- | :--- |
| `SampleThread` | 1 | Every 10 ms reads a block of the fast signal (like an ADC filling a DMA buffer); at the end of each window (100 ms unless the PC asks otherwise) sends min/max/mean to `NetThread` |
| `ControlThread` | 1 | Once a second: temperature and node status. Owns the LED, the sample rate and the stats window; applies the PC's commands; receives the touch interrupt's events. `FullPolicy::DROP` (counted): anyone on the LAN can send it commands, and a flood must not stop the node |
| `NetThread` | 0 | DataBus over UDP: publishes to the PC while it's listening, receives commands. `FullPolicy::DROP`, so a slow network can't hold up the others |

- **Between threads (between cores, on the board):** plain DelegateMQ async calls, e.g. `MakeDelegate(this, &SensorNode::PublishStats, m_netThread)(stats)`. On the ESP32-S3 both cores share memory under one FreeRTOS kernel, so this needs no transport.
- **Timers:** each thread's periodic work is a `dmq::util::Timer` connected with `MakeTimerDelegate`, so a slow tick never queues up behind itself.
- **Interrupt:** touch changes are posted from the interrupt (on the desktop, a stand-in thread) to an `IsrDelegate`, which delivers them to `ControlThread`.
- **Network:** commands arrive on `NetThread`; the DataBus delivers each to the thread that owns what it changes (`DataBus::Subscribe(topic, func, &m_controlThread)`).
- **Cores:** `SampleThread` and `ControlThread` are pinned to core 1 and `NetThread` to core 0 (`Thread::SetCoreAffinity()`, set through `NodeConfig`). On the board, core 0 also runs ESP-IDF's Wi-Fi and TCP/IP tasks. The desktop build pins the threads the same way when the machine has at least two cores.
- **Latency:** at startup `ControlThread` times 200 async-wait calls to `NetThread` (the other core) and 200 to `SampleThread` (the same core). The node prints min/mean/max; `NodeStatus` carries the means, and the client shows them.
- **Watchdogs:** every thread runs under a 2 s watchdog.
- **One program for every platform:** `RunNode()` (`node/app/NodeMain.cpp`) starts the node and runs the platform loop: `Timer::ProcessTimers()` and `IsrDelegates::ProcessAll()` every millisecond, the watchdog check every 100 ms, a summary every 10 s. It uses DelegateMQ's clock and `ThisThread::sleep_for()`, so each platform's `main()` only creates its hardware, brings up its network and calls it.

## Protocol

### Start: the Node Publishes Only While a PC Listens

The PC client sends `cmd/start` every second. The node publishes only while they keep coming, and stops 5 s (`SensorNode::PC_TIMEOUT`) after the last one: a lease. A powered node with no client sends nothing, and a client that exits or crashes doesn't leave it sending. (Without this, a board left running kept publishing to the PC and disturbed the desktop test on that PC.)

The Start also says how often to publish statistics: `intervalMs`, the stats window, 100 to 10000 ms in steps of 100 (whole 10 ms ticks, and whole periods of the 10 Hz test signal). Temperature and status stay at once a second.

### Commands Are Reliable

Every command (`cmd/start`, `cmd/rate`, `cmd/led`) is ACKed by the node and, if no ACK comes within 250 ms, sent again, up to 3 times (`ReliableTransport` with a `RetryMonitor`; `SensorNet::CMD_ACK_TIMEOUT` and `CMD_RETRIES`). The node's data is ACKed but not retried: the next window replaces a lost one.

Two layers keep a command from being applied twice:

- **Retransmissions** (the same bytes sent again by `RetryMonitor`) are dropped by DelegateMQ's `Participant`, which remembers recent transport sequence numbers per sender. The node sets that memory to the client's retry window, 1 s (`SetSeqHistoryExpiry(SensorNet::CMD_RETRY_WINDOW)`): longer, and a restarted client, which numbers from 1 again, would have its first messages dropped as "retries".
- **Repeated or stale commands** are dropped by the application. Every message derives from `MessageBase` (`common/MessageBase.h`, the same pattern as Cellutron's and Pumptron's), which stamps it with a `seq` at construction; a copy, or a second `Publish()` of the same object, keeps it. The node keeps a `MessageGuard` (`dmq::util::MonotonicGuard<uint32_t>`) per command and applies one only if its `seq` is newer than the last it applied: not a repeat, nor an old command arriving after a newer one.

A restarted client counts its `seq` from 1 again. Each client run therefore picks a random **session** and sends it in every Start; when the node sees a new session it resets its guards. The node handles Start synchronously on `NetThread`, as it receives it, so the reset reaches `ControlThread` before any command sent after that Start.

### Topics

| Topic | Direction | Message | When |
| :--- | :--- | :--- | :--- |
| `sensor/signal/stats` | node → PC | `SignalStats`: rate, sample count, min, max, mean | every window (`intervalMs`) |
| `sensor/temp` | node → PC | `Temperature` | every second |
| `sensor/touch` | node → PC | `Touch`: pad, touched or released | on change |
| `node/status` | node → PC | `NodeStatus`: uptime, rate, stats window, LED colour, commands applied, messages dropped, cross-core and same-core round trip (µs) | every second, and after each command |
| `cmd/start` | PC → node | `StartPublishing`: session, intervalMs | every second |
| `cmd/rate` | PC → node | `SetRate`: 100-10000 Hz (a multiple of 100) | |
| `cmd/led` | PC → node | `SetLed`: r, g, b | |

Every message also carries `seq` (`MessageBase`). Messages use DelegateMQ's built-in serializer (`common/SensorMessages.h`). The node sends to the PC on UDP port 9100; the PC sends commands to the node on port 9101.

## Folders

| Folder | Contents |
| :--- | :--- |
| `common/` | Topics, remote IDs, ports, retry settings and messages (`MessageBase`), shared by the node and the PC |
| `node/app/` | The node's application, platform independent: `SensorNode`, `RunNode()`, the hardware interfaces (`Hal.h`), the generated test signal (`TestSignal.h`) and a `std::chrono` fine clock (`StdFineClock.h`) |
| `node/platform/desktop/` | Desktop stand-ins for the hardware (`DesktopHal.h`), the diagnostic bridges (`DesktopTools.h`) and `main()` |
| `node/platform/esp32s3/` | The ESP32-S3 build: an ESP-IDF project ([README](node/platform/esp32s3/README.md)) |
| `node/platform/threadx/` | `main()` on ThreadX's Linux port; the desktop's stand-ins, a ThreadX timer as the touch interrupt. Built by the top-level `CMakeLists.txt` with `SENSOR_NODE_RTOS=THREADX` |
| `node/platform/zephyr/` | A Zephyr application for `native_sim`: stand-ins, a `k_timer` as the touch interrupt, sockets offloaded to the host |
| `pc-client/` | The PC client and its self-test |
| `run_sensor_node.py` | Starts the tools, the node and the PC client |

## Hardware on Each Platform

| Node needs | ESP32-S3-DevKitC-1 | Desktop |
| :--- | :--- | :--- |
| Fast signal | The generated test sine for now (the ADC is next) | A 10 Hz sine of amplitude 1: each 100 ms holds exactly one period, so the client can check min, max and mean |
| Temperature | The chip's internal sensor (the die, a few °C above the room) | 24 °C, drifting slowly |
| LED | The RGB LED (WS2812, GPIO 38) | A line on the console |
| Touch | The BOOT button's GPIO interrupt (pad 0) | A thread that touches and releases pad 0 every 700 ms, posting through the same `IsrDelegate` |

## Build and Run on the Desktop

```bash
cd example/sensor-node
cmake -B build .
cmake --build build --config Release

# Two terminals (Windows: build\Release\sensor_node.exe ...)
./build/sensor_node                  # the node; Ctrl+C to stop
./build/sensor_pc                    # the PC client: self-test, then the node's data
```

Arguments: `sensor_node [seconds] [pc-address] [--tools]` and `sensor_pc [seconds] [node-address] [--tools]`. For `sensor_node`, `seconds` = 0 (the default) runs until Ctrl+C, and any other value stops it after that many seconds. For `sensor_pc`, the self-test always runs first; then `seconds` = 0 (the default) keeps showing the node's data until Ctrl+C, and any other value exits with the test result. The addresses default to `127.0.0.1`; on two machines, give each the other's address. `--tools` feeds DelegateMQ's diagnostic tools (below).

### Run Everything, With the Diagnostic Tools

`run_sensor_node.py` starts DelegateMQ's tools from `tools/bin` (build the tools first), then the node and the PC client with `--tools`, each in its own window:

| Tool | Shows |
| :--- | :--- |
| `dmq-spy` | Every DataBus message the node and the client send and receive, tagged `SensorNode` / `PcClient` (logged to `tools/bin/spy_logs.txt`; `--plotjuggler` forwards the numbers to PlotJuggler) |
| `dmq-monitor` | Both programs, their topics, and link health (ACK timeouts, undelivered messages) |
| `dmq-thread` | Their threads: queue depth, messages processed |

```bash
python run_sensor_node.py                          # desktop node, PC client, tools
python run_sensor_node.py --board 192.168.0.241    # PC client and tools, against the ESP32-S3
python run_sensor_node.py --threadx                # or --zephyr (Linux)
```

It uses the newest build, from `build/` here or `build_all.py`'s `out/`. The ThreadX, Zephyr and board nodes have no diagnostic bridges (the tools are desktop programs), so only the client's side appears for them: `dmq-monitor` lists only `PcClient`, and in `dmq-spy` the node's data appears under `PcClient`, since the spy's "sender" is the program that reported a message (here, the client that received it), not the one that produced it. Ctrl+C in the script's window stops everything.

For the board, see [node/platform/esp32s3](node/platform/esp32s3/README.md); the PC side is the same `sensor_pc`, given the board's address.

## Build and Run on ThreadX and Zephyr (Linux)

Two RTOS builds of the node, both Linux processes running the real kernel, both run with the desktop build's `sensor_pc`. They're single core, so the node's threads aren't pinned.

```bash
cd example/sensor-node

# ThreadX (its Linux port; ThreadX fetched by scripts/01_fetch_repos.py)
cmake -B build-threadx -DSENSOR_NODE_RTOS=THREADX .
cmake --build build-threadx
./build-threadx/sensor_node 10 &
./build/sensor_pc 5

# Zephyr (native_sim; ZEPHYR_BASE set, Zephyr SDK or host toolchain)
cmake -B build-zephyr -DBOARD=native_sim/native/64 node/platform/zephyr
cmake --build build-zephyr
./build-zephyr/zephyr/zephyr.exe -testargs 10 &
./build/sensor_pc 5
```

| | ThreadX | Zephyr |
| :--- | :--- | :--- |
| Network | Host UDP sockets (`LinuxUdpTransport`) | Zephyr's sockets, offloaded to the host's (`ZephyrUdpTransport`) |
| Touch interrupt stand-in | A ThreadX timer (ThreadX's timer thread) | A `k_timer` (interrupt context) |
| Tick | 10 ms (ThreadX's default): the platform loop runs every 10 ms | `native_sim`'s default |
| Latency test | Measured (`std::chrono`, host time) | Reported as not measurable: `native_sim`'s time advances only when the CPU idles, so code takes no time |

`build_all.py` builds and runs both on Linux, after the desktop pair.

## Self-Test

`sensor_pc` checks, in order:

1. Stats, temperature and status arrive (the first Start starts them), at this client's 100 ms interval; a stats window holds one period of the test sine (count = rate / 10, min < -0.9, max > 0.9, |mean| < 0.05); the temperature is in range.
2. A `cmd/rate` command is applied: the node reports the new rate and its windows are taken at it.
3. A `cmd/led` command is applied: the node reports the new colour. The client then publishes the same message again (same `seq`).
4. The Start's `intervalMs` set to 200: the node reports it, and its windows hold 200 ms of samples (two periods of the sine).
5. Touch changes arrive (on the board: press BOOT within 30 s). The node applied the rate and LED commands once each (the repeated `seq` was ignored), its network thread dropped nothing, and it measured its round trips, or reported that its platform can't (Zephyr's `native_sim`).

6. A command sent where nobody listens (its own transport and participant, a local port with no node) is reported as not delivered: `RetryMonitor::OnDeliveryFailed` fires once, after the retries.

Throughout, the client reports what DelegateMQ's signals say about the real link: ACK timeouts (`TransportMonitor::OnSendStatus`; a retry may still deliver the command, so they're only counted), commands not delivered (`RetryMonitor::OnDeliveryFailed`), DataBus errors (`DataBus::SubscribeError`: serialization, dispatch, ...), a full ACK table (`OnCapExceeded`, `OnPendingExceeded`) and messages its receive thread dropped (`Thread::SetDroppedHandler`). The test fails on any of these except ACK timeouts.

It prints `ALL TESTS PASSED` and returns 0. The node prints `NODE CHECKS PASSED` when it dropped nothing and saw no network errors, and, on a timed run, published stats and temperatures (a node stopped with Ctrl+C may never have had a client). Like the client, the node counts what DelegateMQ's signals report (`DataBus::SubscribeError`, `OnCapExceeded`/`OnPendingExceeded`, `RetryMonitor::OnDeliveryFailed`, `Participant::OnDuplicateDropped`, both threads' dropped handlers), prints the first few of each and shows the counts in its summary. Data the PC didn't ACK is counted but not a failure: it's expected for a few seconds after the client exits. `build_all.py` builds both and runs them together for 10 seconds over loopback UDP, on Windows and Linux; on Linux it also runs the client against the ThreadX and Zephyr nodes.

On a desktop OS the round trips (typically a few µs to a few tens of µs) depend on the scheduler and vary from run to run. On the board, at 160 MHz, they are about 165 µs to the other core and 185 µs within one, against about 23 µs for a raw FreeRTOS queue round trip: ESP-IDF's heap (about 9.5 µs per allocate-and-free) and kernel mutexes (about 6 µs per lock) dominate. See [node/platform/esp32s3](node/platform/esp32s3/README.md#measured-on-the-board).

## A Note on Polling the Sockets

`NetThread` polls its sockets from a 10 ms timer tick, and also publishes. A UDP SUB socket's default receive timeout (2 s) suits a thread that only receives; here it would stall `NetThread` for 2 s whenever no command is waiting, past its watchdog. The PUB socket, which receives the PC's ACKs, defaults to 2 ms (`DMQ_UDP_PUB_RECV_TIMEOUT_MS`). The node sets both to 1 ms (`SetRecvTimeout()`), so a poll returns at once.
