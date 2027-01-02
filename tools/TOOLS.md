# DelegateMQ Tools

Diagnostic tools and Terminal User Interface (TUI) dashboards for the DelegateMQ `dmq::databus::DataBus`. Three complementary consoles plus the bridge components needed to integrate them into your application.

## Tools Overview

| Tool | Executable | Purpose |
|------|------------|---------|
| **Spy Console** | `dmq-spy` | Real-time live feed of all DataBus messages — acts as a "Software Logic Analyzer" |
| **Node Monitor** | `dmq-monitor` | Live network topology view — shows all active nodes, their status, uptime, and published topics |
| **Thread Monitor**| `dmq-thread` | Real-time per-thread metrics — shows queue depths and dispatch latency across the system |
| **Wireshark Dissector** | `wireshark/dmq.lua` | Decodes DelegateMQ UDP/TCP traffic in Wireshark — header fields, ACKs, topic labels. See [wireshark/README.md](wireshark/README.md) |
| **MCP Server** | `mcp/dmq_mcp.py` | Lets a coding agent (Claude Code, Cursor, Copilot, any MCP client) observe the running system: topics, nodes and health, thread queues and latency, logs, and a `diagnose` summary. Reads the same packets as the consoles; optionally sends commands through `MqttBridge` to reproduce problems and check fixes. See [mcp/README.md](mcp/README.md) |
| **MQTT Gateway** | `bridge/mqtt/MqttBridge` | Exposes chosen DataBus topics as MQTT topics with JSON payloads, and optionally accepts commands — standard MQTT, usable from any MQTT client. See [JSON Bridges](#json-bridges--jsontopics-and-mqttbridge) |

---

## dmq-thread — Thread Monitor Console

**DelegateMQ Thread Monitor** is a performance diagnostics dashboard. It provides real-time visibility into the health of every instrumented thread in a distributed system, displaying queue depths and dispatch latency (avg/max).

<img src="dmq-thread-screenshot.png" alt="DelegateMQ Thread Monitor Screenshot" style="max-width: 800px; width: 100%;">

### Key Features

*   **Per-Thread Metrics**: Tracks current, window-max, and all-time max queue depths.
*   **Latency Analysis**: Measures how long messages wait in the queue before being dispatched (Average and Max).
*   **Stack Usage**: The *Stack* column shows, as used/size, each thread's peak stack use (`GetStackSize() - GetStackFreeMin()`, in bytes) and its stack size. Yellow over 75% used (<25% free), red over 90% used (<10% free). Reported by the RTOS ports (FreeRTOS, ThreadX, Zephyr, CMSIS-RTOS2; NuttX the size only); `n/a` on desktop threads, which don't track it. Some kernels need an option on: FreeRTOS `INCLUDE_uxTaskGetStackHighWaterMark`, Zephyr `CONFIG_INIT_STACKS` and `CONFIG_THREAD_STACK_INFO`.
*   **CPU Grouping**: Threads are grouped by their logical CPU name (e.g. GUI, Controller, Safety): the `cpuName` given to the `Thread` constructor, or else the node name the `NodeReporter` (or `NodeBridge`) reporting it was started with, which also covers the threads the library creates itself (`NetworkNode`, the reporters).
*   **Live Updates**: `ThreadMonitor` publishes each registered thread's statistics every 2 seconds (`DMQ_THREAD_MONITOR_PERIOD_MS`).
*   **Multi-Node Aggregation**: Automatically aggregates and sorts threads from multiple physical machines or processes.
*   **Zero-Impact Design**: Statistics are captured atomically and transmitted via a dedicated background bridge to ensure no interference with application timing.

### How it Works

1.  **Instrumentation**: The `dmq::os::Thread` class tracks queue stats and message timestamps during normal operation.
2.  **Telemetry Service** (`ThreadMonitor`): A service within the application that polls registered threads and publishes `ThreadStatsPacket` to the local DataBus.
3.  **The Node Reporter** (`dmq::databus::NodeReporter`, library code, or its desktop front end `NodeBridge`): forwards each `ThreadStatsPacket` to `dmq-thread` (remote ID `THREAD_STATS_REMOTE_ID`).
4.  **The Thread Monitor Console** (`apps/thread.cpp`): The standalone `dmq-thread` application that receives and visualizes the aggregated telemetry.

### Integrating Thread Monitoring into Your App

#### 1. Register Threads
In your application initialization, register the threads you want to monitor:

```cpp
#include "delegate-mq/extras/util/ThreadMonitor.h"

// ... create your threads ...
dmq::util::ThreadMonitor::Register(&mySystemThread);
dmq::util::ThreadMonitor::Register(&myNetworkThread);
```

#### 2. Start the Monitor
Enable the polling (every 2 s, `DMQ_THREAD_MONITOR_PERIOD_MS`). `Enable()` returns `false` if the monitor's thread could not be created. A registered `Thread` deregisters itself when it is destroyed.

```cpp
dmq::util::ThreadMonitor::Enable();
```

#### 3. Start NodeBridge (or NodeReporter)
Ensure `NodeBridge` is started (see [Integrating NodeBridge into Your App](#integrating-nodebridge-into-your-app) below), or a `NodeReporter` on an embedded target. It forwards the thread statistics.

`ThreadMonitor` needs `DMQ_DATABUS_TOOLS` (per-thread statistics: each thread times its dispatches). It is on by default for desktop DataBus builds and off on embedded ones; define it to monitor a board's threads.

### Usage

```bash
./dmq-thread [port] [options]

# Basic unicast (default port 9998)
./dmq-thread

# Join a multicast group (auto-detects local interface)
./dmq-thread 9998 --multicast 239.1.1.1

# Listen 10 seconds, print the thread table as text, exit (no TUI)
./dmq-thread --once 10
```

`dmq-target` (built with the tools) enables `ThreadMonitor`, so `dmq-target` and `dmq-thread` side by side show its `SpyReporter` thread.

---

## dmq-spy — DataBus Spy Console

**DelegateMQ Spy** is a modern, standalone diagnostic TUI for the DelegateMQ `dmq::databus::DataBus`. It captures, filters, and displays every message published to the bus in real-time across threads and network boundaries. 

<img src="dmq-spy-screenshot.png" alt="DelegateMQ Spy Screenshot" style="max-width: 800px; width: 100%;">       

### Timing & Chrono-Sorting

`dmq-spy` uses a **Split-Timing Architecture** to provide stable diagnostics across distributed systems with unsynchronized clocks:

*   **Monotonic Session Timeline**: The "Session Time" (left column) is driven by the Spy tool's **local steady clock**. This ensures the timeline is always strictly increasing and starts at `0.000000` regardless of when remote nodes booted.
*   **High-Precision Jitter Analysis**: The `T-Delta` and `B-Delta` columns use the **remote source timestamps** contained within the packets. This preserves microsecond-accurate frequency analysis for each sender.
*   **Arrival-Order Sorting**: Messages are sorted by their physical arrival at the Spy tool. This prevents UI "jumps" caused by remote clock drift or network reordering.

#### Interpreting Negative Deltas
You may occasionally see negative values in the Delta columns (e.g., `-0.015` ms). This is a normal diagnostic indicator that reveals:
*   **Network Reordering**: A packet arrived at the Spy tool *after* a sibling packet, even though its source timestamp indicates it was sent *before*.
*   **Network Jitter**: Micro-fluctuations in network latency caused packets sent in rapid succession to swap positions during transit.
*   **Multi-Core Race Conditions**: On high-speed systems, two threads may publish to the bus so closely that the slightly later message physically hits the network wire first.

### Key Features

*   **Real-Time Live Feed**: Instant visualization of every message published to the `dmq::databus::DataBus` (Newest at Top).
*   **Topic Filtering**: Dynamically filter topics by substring to isolate specific system events.
*   **Intelligent Color-Coding**: Values are highlighted based on content (Green for OK/Running, Red for Error/Fault, Yellow for Warn).
*   **Unicast & Multicast Support**: Monitor point-to-point traffic or join a multicast group for one-to-many monitoring.
*   **Log to Disk**: High-performance background logging to a file for later historical analysis.
*   **Target Log Lines**: A node that attaches `dmq::databus::SpyLogSink` (`extras/databus/SpyLogSink.h`) sends its log lines (`DMQ_LOG_ERR/WRN/INF/DBG`, the library's own included) as messages on topic `log/<level>/<tag>`, e.g. `log/ERR/RetryMonitor`, in time order with its DataBus traffic. Filter with `log`, `log/ERR` or a tag; `--echo log` prints only them, and `--log` captures them to disk with everything else.
*   **High-Resolution Timestamps**: Every packet is timestamped at the source with microsecond precision using monotonic clocks.
*   **Pause & Resume**: Press `Ctrl-P` to freeze the display for inspection. Data continues to be gathered in the background circular buffer (2,000 entries).
*   **Zero-Impact Architecture**: The Spy Bridge uses an asynchronous internal queue and a dedicated background thread to ensure monitoring never blocks or slows down your main application.

### How it Works

1.  **The Spy Console** (`apps/spy.cpp`): The standalone `dmq-spy` application that displays the data in an aligned table layout.
2.  **The Spy Reporter** (`src/delegate-mq/extras/databus/SpyReporter.h`, library code): subscribes to `DataBus::Monitor()`, queues each message to its own thread and sends it through any DelegateMQ transport, as one message with remote ID `SPY_REMOTE_ID` (a message header, then a serialized `SpyPacket`). It runs on embedded targets as well as desktops.
3.  **The Spy Bridge** (`bridge/spy/SpyBridge.cpp/.h`): the desktop front end, `SpyBridge::Start()`/`StartMulticast()`. It runs a `SpyReporter` over its own UDP socket, which can also send multicast.

The spy sees DataBus traffic only: every message published on the node's DataBus or received into it, from any thread on any core that shares it. A direct async delegate or `Signal` between threads doesn't pass through the DataBus and doesn't appear. A core or MCU without a reporter of its own (one linked over shared memory or serial) shows only through the topics that cross its link.

`dmq-spy` accepts only these framed messages. Apps built with DelegateMQ before the spy reporter (which sent bare `SpyPacket`s) don't show up in a newer `dmq-spy`, and the reverse; rebuild both.

### Integrating SpyBridge into Your App

#### 1. Include the Bridge
Add `tools/bridge/spy/SpyBridge.cpp` and `tools/bridge/spy/SpyBridge.h` to your build system (include directories `tools/bridge/spy` and `tools/net`) and enable `DMQ_DATABUS_TOOLS`.

#### 2. Register Stringifiers
For every topic you want to see in the console, register a stringifier function:

```cpp
dmq::databus::DataBus::RegisterStringifier<MyData>("sensor/temp", [](const MyData& d) {
    return std::to_string(d.value) + " C";
});
```

#### 3. Start the Bridge
Call `Start` (unicast) or `StartMulticast` at application initialization. It is highly recommended to provide a unique **Node ID** so the Spy tool can distinguish between multiple processes running on the same machine.

**"Sender" means the reporting node.** A bridge reports every message on its own DataBus: the ones its process publishes, and the ones it receives from remote participants (they're republished locally). Spy's "sender", the node ID or IP shown with a message, is the process that reported it, and the timestamp is when the message appeared on that process's DataBus. Neither says where the message originated: data a device publishes, received by a PC that runs a bridge while the device doesn't, shows up under the PC's node ID. When both ends run a bridge, each message appears twice, once from each.

```cpp
#include "SpyBridge.h"

int main() {
    // Unicast to a specific console IP with a unique Node ID
    SpyBridge::Start("127.0.0.1", 9999, "Node-Alpha");

    // OR: Multicast with a unique Node ID
    SpyBridge::StartMulticast("239.1.1.1", 9999, "Node-Beta");
}
```

#### SpyReporter on an Embedded Target

A board with a network uses the library's `SpyReporter` directly, with its port's UDP transport (no `tools/` code, no iostreams). It reports as its own node, with its own clock:

```cpp
#include "delegate-mq/extras/databus/SpyReporter.h"

static dmq::transport::UdpTransport spyTransport;     // the port's UDP transport
static dmq::databus::SpyReporter spy;

spyTransport.Create(dmq::transport::UdpTransport::Type::PUB, "192.168.0.123", 9999);  // the PC
spy.GetThread().SetThreadPriority(2);                  // optional, before Start(): priority, stack, core
spy.Start(spyTransport, "Controller", std::chrono::seconds(10));   // node ID; optional watchdog
```

- **Its own thread.** Publishing only stringifies the value and queues a copy; the reporter's thread serializes and sends. Set its priority, stack and core (`SetCoreAffinity()`) through `GetThread()` before `Start()`.
- **Never stalls the application.** The queue drops when full (`FullPolicy::DROP`), and a failed send is dropped too. Every drop is counted (`GetDropped()`) and reported (`OnDropped`, with the total). Size the queue with `DMQ_SPY_REPORTER_QUEUE_SIZE` (default 64) or the constructor.
- **Long strings are cut.** A topic, value or node name longer than 1024 bytes (or the build's `DMQ_SERIALIZE_MAX_STRING_SIZE`, if smaller) is sent cut to it, ending `...`: the consoles reject a longer one. Each cut is counted (`GetTruncated()`), and each packet or `Start()` with a cut is reported once (`ReporterError::TRUNCATED`).
- **Watchdog optional.** `Start()`'s third argument watches the reporter's thread like any other (`Thread::WatchdogCheckAll()`); off by default.
- **Cost on an ESP32-S3:** about 15 KB of flash and 4 KB of static RAM with Pumptron's stringifiers. See [Pumptron's ESP32-S3 controller](../example/pumptron/PUMPTRON.md#esp32-s3-firmware).

### Distributed DataBus "Echo" Effect

In a distributed DelegateMQ system, you may see multiple nodes "sending" the same topic (e.g., both a Controller and a GUI sending `sensor/rpm`). This is a normal behavior of the DataBus architecture:

1.  The **Producer** (Controller) publishes the data locally.
2.  The **Network Bridge** transmits that data to the **Consumer** (GUI).
3.  The GUI's Network Bridge receives the data and calls `DataBus::Publish()` **locally** so that its own internal subscribers can hear it.
4.  The Spy tool reports a message from the "GUI" because the message physically appeared on the GUI's local bus.

These "reflections" indicate that the data has successfully traversed the network and is being injected into the remote node's bus.

### Usage

```bash
./dmq-spy [port] [options]

# Basic unicast (default port 9999)
./dmq-spy

# Log all traffic to a file
./dmq-spy 9999 --log traffic.log

# Log as CSV or JSON Lines for analysis
./dmq-spy 9999 --log traffic.csv --log-format csv
./dmq-spy 9999 --log traffic.jsonl --log-format json
```

**Log formats** (`--log-format`, default `text`):

| Format | Output |
|--------|--------|
| `text` | Human-readable lines: `[time] [info] [sender_ip] [node_id] [topic] value`. Appends to an existing file. |
| `csv`  | Header row, then one row per message: `host_time_us,source_time_us,sender_ip,node_id,topic,value`. String fields are quoted. |
| `json` | JSON Lines, one object per message with the same fields as CSV. |

`host_time_us` is the Spy console's wall clock (microseconds since the Unix epoch) when the packet arrived. `source_time_us` is the sender's monotonic clock from the packet, so it only compares meaningfully against other messages from the same node. `csv` and `json` overwrite the file at startup. All formats are flushed to disk every second. The `value` field is the stringifier's text, so logs are for analysis, not replay.

### Command-Line Modes: echo, hz, bw

Headless alternatives to the TUI for SSH sessions and shell pipelines. Each prints to stdout and runs until `Ctrl-C`. Topics match by substring, the same as the TUI filter. `--log` works alongside any mode.

**One unicast listener per port.** A unicast message reaches only one socket, so a mode and the TUI can't both listen on port 9999. A second `dmq-spy` (or `dmq-monitor` / `dmq-thread`) on a port that's already taken exits with `Could not bind to UDP port`. Close the TUI first, or use `--multicast` if the application sends to a multicast group, where any number of tools can listen.

```bash
# Print every message on topics containing "sensor/"
./dmq-spy --echo sensor/

# Same, as JSON Lines (pipe to jq, grep, a file...)
./dmq-spy --echo pump/status --json | jq .value

# Publish rate per topic, reported every second
./dmq-spy --hz sensor

# Bandwidth per topic, reported every second
./dmq-spy --bw /
```

| Mode | Reports |
|------|---------|
| `--echo <topic>` | One line per message: source timestamp (s), sender, topic, value. `--json` switches to the same JSON records as `--log-format json`. |
| `--hz <topic>` | Per sender and topic: rate (Hz) and min / max / standard deviation of the interval between messages (ms), plus `AGE`, seconds since the last message. Computed from the **sender's** timestamps, so network jitter between the sender and Spy doesn't affect it. |
| `--bw <topic>` | Per sender and topic: rate, bytes/s, and mean / min / max message size. |

`--window <n>` sets how many recent messages per topic `--hz` and `--bw` use (default 100). A growing `AGE` means the topic has stopped publishing. `--duration <sec>` stops any of the three modes after that many seconds (default: until Ctrl-C), for scripts and tests.

**Git Bash on Windows rewrites a lone `/`.** MSYS path conversion turns the argument `/` into a Windows path (e.g. `C:/Program Files/Git/`) before `dmq-spy` sees it, so `--bw /` matches nothing and prints `no matching messages yet` forever. Use `MSYS_NO_PATHCONV=1 ./dmq-spy --bw /`, or run it from PowerShell or `cmd`. A topic filter that doesn't start with `/` (e.g. `sensor`) is unaffected.

**`--bw` measures the Spy feed, not your transport.** Spy receives each message as a `SpyPacket` (topic, stringified value, timestamp, node ID), not as serialized on the application's own link. The byte counts are useful for comparing topics against each other, but not for budgeting a real link such as a serial port.

### Live Plots in PlotJuggler

[PlotJuggler](https://github.com/facontidavide/PlotJuggler) is a free time-series plotting tool. `--plotjuggler` forwards every numeric value Spy receives to PlotJuggler's UDP Server as JSON, alongside whatever else Spy is doing (TUI, `--echo`, `--hz`, `--log`...).

<img src="plot-juggler.png" alt="PlotJuggler plotting live Cellutron telemetry from dmq-spy" style="max-width: 800px; width: 100%;">

*Live Cellutron telemetry in PlotJuggler, started with `run_cellutron.py --plotjuggler`: the centrifuge speed command ramping up and down across two runs, with actuator and outlet pressure alongside. The series tree on the left is built from the `<sender>/<topic>/<name>` series names.*

```bash
# Plot everything, and keep the TUI
./dmq-spy --plotjuggler

# Plot while headless (no screen output needed; --echo on a topic that never matches)
./dmq-spy --echo none --plotjuggler

# PlotJuggler on another machine or port
./dmq-spy --pj-address 192.168.1.50:9870
```

In PlotJuggler:
1. **Streaming** panel: select **UDP Server** and click **Start**.
2. Port `9870` (the default), message protocol **JSON**.
3. Optionally tick the option to use a field as the timestamp and enter `timestamp`, so points are placed at the time Spy received them rather than when PlotJuggler did. Otherwise `timestamp` also shows up as a series.
4. Drag series from the list onto a plot.

(Option names are from recent PlotJuggler versions and may differ slightly in yours.)

**Series names.** Spy only has each message's stringified value, so numbers are extracted from the text:

| Value text | Series |
|------------|--------|
| `28 C` | `<sender>/<topic>` |
| `RPM: 542` | `<sender>/<topic>/RPM` |
| `Latency(ms):1.2/3.4` | `<sender>/<topic>/Latency`, `.../Latency_1` |
| `12 of 40` | `<sender>/<topic>/v0`, `.../v1` |
| `Running OK` | skipped (no number) |

A `name:` or `name=` before a number names it (a unit in parentheses is allowed), and a `/`-separated run keeps the name. `<sender>` is the node ID, or the sender's IP if it has none. Write stringifiers as `name: value` pairs to get clearly named series. The `ThreadStats` topic is skipped: all threads share it, so its series would mix threads (use `dmq-thread` for that data).

**Controls:**
- `Ctrl-P` — Pause / Resume live feed
- `Ctrl-C` — Clear trace and reset session time
- `Ctrl-Q` — Quit

---

## dmq-monitor — Node Monitor Console

**DelegateMQ Node Monitor** is a live network topology dashboard. Instead of showing individual messages, it shows *which nodes* are active on the DataBus network — their hostnames, IP addresses, uptime, total message counts, the topics they publish, and the health of their links. Nodes are color-coded by heartbeat status (Online / Stale / Offline) and by link health (OK / WARN / FAIL).

<img src="dmq-monitor-screenshot.png" alt="DelegateMQ Node Monitor Screenshot" style="max-width: 800px; width: 100%;">

### Key Features

*   **Live Node Table**: Displays all discovered nodes with status, IP address, hostname, message count, uptime, and time since last heartbeat.
*   **Heartbeat Status**: Nodes are color-coded — green (Online), yellow (Stale), red (Offline) — based on heartbeat recency.
*   **Link Health**: A Health column shows whether each node's messages are getting through — OK, WARN (retries) or FAIL (messages lost or rejected) — with a breakdown in the detail panel. See [Link Health](#link-health).
*   **Multi-Machine Support**: Two nodes with the same name on different machines are shown as separate rows, identified by IP address.
*   **Topic Discovery**: Automatically discovers which DataBus topics each node publishes, displayed in a detail panel for the selected node.
*   **Unicast & Multicast Support**: Receive heartbeats point-to-point or via a shared multicast group.
*   **Interactive Navigation**: Arrow keys to select a node, `c` to clear offline entries, `r` to reset health counts, `q` to quit.
*   **Snapshot Mode**: `--once <sec>` listens for a while, prints the table and every node's details as text, and exits, for scripts and bug reports.
*   **Zero-Impact Architecture**: The node reporter sends from its own background thread, with a 1-second heartbeat (`DMQ_NODE_REPORTER_HEARTBEAT_MS`), and drops rather than blocks your application.

### How it Works

1.  **The Node Monitor Console** (`apps/monitor.cpp`): The standalone `dmq-monitor` application that displays the topology table.
2.  **The Node Reporter** (`src/delegate-mq/extras/databus/NodeReporter.h`, library code): subscribes to `dmq::databus::DataBus::Monitor` to auto-discover topics and message counts, then sends a `dmq::NodeInfoPacket` heartbeat every second, followed by a `dmq::NodeHealthPacket` with its health counters (`extras/databus/NodePackets.h`). Each goes through any DelegateMQ transport as one message, with its own remote ID (`NODE_INFO_REMOTE_ID`, `NODE_HEALTH_REMOTE_ID`). It runs on embedded targets as well as desktops.
3.  **The Node Bridge** (`bridge/node/NodeBridge.cpp/.h`): the desktop front end, `NodeBridge::Start()`/`StartMulticast()`/`Watch()`. It runs a `NodeReporter` over its own UDP socket and adds the hostname and this machine's address.

`dmq-monitor` and `dmq-thread` accept only these framed messages. Apps built with DelegateMQ before the node reporter don't show up in newer consoles, and the reverse; rebuild both.

### Integrating NodeBridge into Your App

#### 1. Include the Bridge
Add `tools/bridge/node/NodeBridge.cpp` and `tools/bridge/node/NodeBridge.h` to your build system (include directories `tools/bridge/node` and `tools/net`) and enable `DMQ_DATABUS_TOOLS`.

#### 2. Start the Bridge
Call `Start` (unicast) or `StartMulticast` at application initialization, providing a unique node ID:

```cpp
#include "NodeBridge.h"

int main() {
    // Unicast heartbeats to the monitor console
    NodeBridge::Start("SensorNode-1", "127.0.0.1", 9998);

    // ... your app logic ...
    NodeBridge::Stop();
}
```

Topic and message count tracking is automatic — NodeBridge subscribes to `dmq::databus::DataBus::Monitor` internally and requires no per-topic registration.

The heartbeat runs on a `dmq::util::Timer`, so the application must drive timers by calling `dmq::util::Timer::ProcessTimers()` periodically, as any app using timers does. Without it no heartbeats are sent and the node never appears.

#### 3. Watch the Links (optional)
DataBus errors count toward the node's health automatically. Link health (ACK timeouts, abandoned messages, send limits) comes from objects your application owns, so pass them to `NodeBridge::Watch()`:

```cpp
NodeBridge::StartMulticast("GUI", "239.1.1.1", 9998);
NodeBridge::Watch(m_network);          // a dmq::databus::NetworkNode: all its peers
// or, without NetworkNode:
NodeBridge::Watch(transportMonitor);   // dmq::util::TransportMonitor
NodeBridge::Watch(retryMonitor);       // dmq::util::RetryMonitor
```

`Watch()` can be called before or after `Start()`. `Stop()` drops all watches. A watched object must stay alive until `Stop()`, or until it is destroyed itself.

#### NodeReporter on an Embedded Target

A board with a network uses the library's `NodeReporter` directly, with its port's UDP transport. Send to the multicast group: `dmq-monitor` and `dmq-thread` share port 9998, and a unicast packet reaches only one of them.

```cpp
#include "delegate-mq/extras/databus/NodeReporter.h"

static dmq::transport::UdpTransport transport;    // the port's UDP transport
static dmq::databus::NodeReporter reporter;

transport.Create(dmq::transport::UdpTransport::Type::PUB, "239.1.1.1", 9998);
reporter.Watch(networkNode);                      // optional: its peers' link health
reporter.GetThread().SetThreadPriority(2);        // optional, before Start(): priority, stack, core
reporter.Start(transport, "Controller", "192.168.0.241", "esp32s3");   // name, address, hostname

// dmq-thread: per-thread statistics (needs DMQ_DATABUS_TOOLS)
dmq::util::ThreadMonitor::Register(&pumpThread);
dmq::util::ThreadMonitor::Register(networkNode.GetThread());
dmq::util::ThreadMonitor::Enable();
```

- **Its own thread**, like `SpyReporter`: the queue (heartbeat ticks, thread statistics) drops when full, a failed send is dropped too, and every drop is counted (`GetDropped()`) and reported (`OnDropped`). Queue size `DMQ_NODE_REPORTER_QUEUE_SIZE` (default 16), heartbeat `DMQ_NODE_REPORTER_HEARTBEAT_MS` (default 1000) or `Start()`'s arguments; optional watchdog in `Start()`. `Watch()` holds up to `DMQ_NODE_REPORTER_MAX_WATCHES` (default 16) signal connections: 4 per `NetworkNode`, 3 per `TransportMonitor`, 1 per `RetryMonitor`.
- **Long strings are cut**, as `SpyReporter`'s are: a node name, address or hostname, or a thread's CPU or thread name, longer than 1024 bytes (or the build's limit, if smaller) is sent cut to it, ending `...`, counted (`GetTruncated()`) and reported (`ReporterError::TRUNCATED`). The topic list holds as many topics as fit, then `...+N`.
- **The message count and topics** are counted on the publishing thread (a counter and a set lookup under a mutex), through `DataBus::Monitor()`.
- **Timers:** the heartbeat is a `dmq::util::Timer`, so the target must call `Timer::ProcessTimers()`.
- **Cost on an ESP32-S3:** about 32 KB of flash and 6 KB of static RAM, with `ThreadMonitor` and `DMQ_DATABUS_TOOLS`. See [Pumptron's ESP32-S3 controller](../example/pumptron/PUMPTRON.md#esp32-s3-firmware).

### Link Health

The Health column summarizes each node's last 10 seconds:

| Health | Meaning |
|---|---|
| **OK** (green) | No problems reported. |
| **WARN** (yellow) | Reliable messages needed retries (ACK timeouts), or expired messages are piling up faster than they're processed. Also any DataBus error since the last reset: DataBus errors are reported once per topic and error, so they stay visible until you press `r`. Also a fixed-block memory pool at 90% or more of its size at its peak, or with one block or none left (a small pool's 90% would be its last block): a full pool faults. |
| **FAIL** (red) | Reliable messages were abandoned after all retries, or sends were rejected because too many messages were unacknowledged. |
| **-** (gray) | The node sends no health data (its NodeBridge predates health reporting). |

Selecting a node shows the breakdown: totals since the node started (or since `r`), the increase in the last 10 seconds as `(+n)`, and the most recent event, e.g. `delivery failed, Safety id=105 seq=8767, retries exhausted`. If only DataBus errors are reported, the panel says the links aren't watched.

A node built with the fixed-block allocator (`DMQ_ALLOCATOR`) also reports its memory pools: the most memory its blocks have used at once, and with static pools (`DMQ_XALLOCATOR_STATIC_POOLS`) the fullest pool, e.g. `Memory pools: peak 1856 B in fixed blocks; fullest 32 B pool, peak 37 of 48 blocks (77%)`. That is the headroom left before a pool faults, on a deployed node, without a debugger. The numbers come from `xalloc_get_pool_stats()`, which an application can also call itself.

Health is what the sender can see. On a link without ACKs (`UNRELIABLE` / best-effort) lost messages go unnoticed, so OK there means "no errors reported", not "nothing lost". The counters live on the node, so restarting `dmq-monitor` loses nothing, and a missed health packet is caught up by the next one.

To try it, run `dmq-target --health-demo`: it cycles its Health through OK, WARN and FAIL every 45 seconds. `dmq-target [seconds]` runs for that long and exits (default: until Ctrl+C).

### Usage

```bash
./dmq-monitor [port] [options]

# Basic unicast (default port 9998)
./dmq-monitor

# Join a multicast group (auto-detects local interface)
./dmq-monitor 9998 --multicast 239.1.1.1

# Listen 10 s, print the table and every node's details as text, exit
./dmq-monitor 9998 --multicast 239.1.1.1 --once 10
```

**Controls:**
- `↑` / `↓` — Select a node to view its topics and health
- `c` — Clear all offline nodes from the table
- `r` — Reset health counts (totals restart from zero, WARN from old DataBus errors clears)
- `q` — Quit

---

## JSON Bridges — JsonTopics and MqttBridge

The JSON bridges connect a DataBus application to tools outside DelegateMQ. The application declares **once**, in the shared `JsonTopics` layer, which topics to expose as JSON and which commands to accept; each bridge then serves that same set over its own protocol. `MqttBridge` is the first bridge; others (e.g. WebSocket/Foxglove) plug into the same layer.

```
DataBus "pump/telemetry"  →  JsonTopics (to JSON, once)  →  MqttBridge  →  MQTT "pumptron/pump/telemetry"  {"rpm":1500,...}
MQTT "pumptron/pump/cmd/set" {"command":"START"}  →  MqttBridge  →  JsonTopics (validate)  →  DataBus "pump/cmd"
```

Because the output is standard MQTT with JSON payloads, any MQTT client can watch the application and, where you allow it, command it; see [Using MQTT Tools](#using-mqtt-tools) for what common tools need. This is different from `port/transport/mqtt/MqttTransport`, which tunnels DelegateMQ's binary frames between DelegateMQ apps on one fixed MQTT topic, which other MQTT tools can't read.

### Usage

```cpp
#include "JsonTopics.h"
#include "MqttBridge.h"
#include "BridgeJson.h"   // optional flat-JSON helpers

std::string TelemetryToJson(const TelemetryMsg& m) {
    return bridgejson::Writer().Add("rpm", m.rpm, 0).Add("flow", m.flowLpm, 2).Str();
}
bool CommandFromJson(const std::string& json, PumpCommandMsg& cmd) {
    bridgejson::Reader r;
    std::string name;
    if (!r.Parse(json) || !r.GetString("command", name)) return false;
    // ... map name to cmd, validate arguments; return false to reject
}

// The application's JSON view, declared once for every bridge
JsonTopics::Expose<TelemetryMsg>("pump/telemetry", &TelemetryToJson);
JsonTopics::Expose<PumpStatusMsg>("pump/status", &StatusToJson, { true /*latched*/, true /*reliable*/ });
JsonTopics::Accept<PumpCommandMsg>("pump/cmd", &CommandFromJson);    // opt-in inbound

// Serve it over MQTT
MqttBridge::Options opt;
opt.brokerUri = "tcp://127.0.0.1:1883";
opt.topicPrefix = "pumptron";
MqttBridge::Start(opt);
// ...
MqttBridge::Stop();
JsonTopics::Shutdown();
```

Add it to a CMake target with the helper, which adds the shared layer and builds Paho MQTT C from `external/mqtt` (fetched by `01_fetch_repos.py`):

```cmake
include(<DelegateMQ>/tools/bridge/mqtt/MqttBridge.cmake)
dmq_add_mqtt_bridge(my_app)
```

### JsonTopics (shared layer)

| Feature | Details |
|---------|---------|
| **Expose / Accept** | `Expose<T>(topic, toJson, options)` and `Accept<T>(topic, fromJson)`, before or after bridges start. |
| **Convert once** | Each message is converted to JSON once, on the JsonTopics thread (`FullPolicy::DROP`, so publishers never block), and handed to every running bridge. |
| **Hints** | `latched` (state: keep the last value for late joiners) and `reliable` (prefer confirmed delivery). Each bridge maps them to its protocol. |
| **Inbound** | Bridges hand incoming payloads to `JsonTopics::Inbound()`, which validates them with `fromJson` and publishes valid ones on the DataBus. **Every `Accept()` is a remote control path into the application**: validate everything in the converter. A payload over `JsonTopics::MAX_COMMAND_BYTES` (16 KB) is rejected before `fromJson` sees it, a converter that throws counts as a rejection, and a command on a topic that isn't accepted is reported. Rejections echo the payload shortened, with control characters escaped. |
| **Events** | `JsonTopics::OnEvent()` reports events from the layer and every bridge, prefixed by bridge (e.g. `MQTT: connected ...`): connects, disconnects, rejected commands, dropped messages. Without a subscriber they go to stderr. |
| **JSON numbers** | `BridgeJson.h` writes and parses numbers in the classic "C" locale, so output stays valid JSON even if the application calls `setlocale()` (e.g. a German locale would otherwise produce `1,23`). |

### MqttBridge

| Feature | Details |
|---------|---------|
| **Topics** | Exposed topic `t` → MQTT `<prefix>/t`. Accepted topic `t` ← MQTT `<prefix>/t/set` (the usual MQTT command-topic convention, which also avoids echoing an exposed topic back into itself). A command published with the retain flag is ignored and reported: the broker would deliver it again on every reconnect. |
| **Hints** | `latched` → retained message, re-published on every (re)connect so a dashboard that connects late sees the current state. `reliable` → QoS 1, otherwise QoS 0. |
| **Threading** | Sends run on the bridge's own thread (`FullPolicy::DROP`), so a slow broker can't hold up the layer or other bridges; drops are reported at most every 5 s. Inbound commands are handled on Paho's receive thread, so a command is never dropped behind an outbound backlog; give command subscribers a thread of their own. |
| **Reconnect** | The broker connection is retried in the background (every 2 s by default, at least 1 s), one attempt at a time. An unreachable broker is reported once, not on every retry. Messages published while disconnected are dropped; latched state is re-published on connect. A publish the client refuses (for example, too many QoS 1 messages in flight) is reported, at most every 5 s, and `Stop()` reports drops and failures the rate limit held back. |
| **Liveness** | `<prefix>/online` is `true` (retained) while connected, and `false` on `Stop()` or, if the application dies, via the broker's Last Will. |

Enable inbound commands only on a broker you trust. The bridge uses plain TCP with no TLS or authentication.

### Using MQTT Tools

The bridge has no tool-specific integration: it publishes plain MQTT topics with JSON payloads, which each tool consumes through its own MQTT support. It has been tested with generic MQTT clients, not yet with the tools below.

| Tool | What it takes |
|------|---------------|
| [MQTT Explorer](https://mqtt-explorer.com/), `mosquitto_sub` / `mosquitto_pub` | Nothing: connect to the broker and subscribe to `<prefix>/#`. |
| [Node-RED](https://nodered.org/) | An `mqtt in` node on `<prefix>/#` followed by a `json` node; `mqtt out` to `<prefix>/<topic>/set` for commands. |
| [Home Assistant](https://www.home-assistant.io/) | Declare each value as an MQTT sensor in YAML, reading a JSON field with a `value_template`. MQTT discovery (automatic entities) isn't published by the bridge. |
| [Grafana](https://grafana.com/) | Grafana doesn't read a broker natively: use its MQTT data source plugin, or Telegraf (MQTT consumer) into a database such as InfluxDB. |
| AWS IoT Core, Azure IoT Hub | Their brokers require TLS and authentication, which the bridge doesn't support yet. |

Examples: [`example/sample-projects/databus/mqtt-gateway`](../example/sample-projects/databus/mqtt-gateway/README.md) (minimal thermostat) and Pumptron's `--mqtt` ([PUMPTRON.md](../example/pumptron/PUMPTRON.md#mqtt-gateway)).

### Bridge Source Layout

See [bridge/README.md](bridge/README.md) for an overview of the bridges and how to choose between them.

| Directory | Contents |
|-----------|----------|
| `bridge/common/` | Shared JSON bridge layer: `JsonTopics`, `BridgeJson.h`, `BridgeCommon.cmake` |
| `bridge/spy/` | `SpyBridge` (DataBus traffic to `dmq-spy`) |
| `bridge/node/` | `NodeBridge`, the desktop front end of the library's `NodeReporter` (heartbeats to `dmq-monitor` / `dmq-thread`) |
| `bridge/mqtt/` | `MqttBridge`, `MqttBridge.cmake` |

---

## Building

### Prerequisites
*   C++17 compatible compiler.
*   CMake 3.16+.
*   Dependencies (managed via the workspace `01_fetch_repos.py` script):
    *   [FTXUI](https://github.com/ArthurSonzogni/FTXUI)
    *   [spdlog](https://github.com/gabime/spdlog)

### Build Instructions

Tools are built as part of the DelegateMQ repository by enabling the `DMQ_TOOLS` option:

```bash
mkdir build
cd build
cmake -DDMQ_TOOLS=ON ..
cmake --build . --config Release
```

This produces four executables: `dmq-spy`, `dmq-monitor`, `dmq-thread`, and `dmq-target` (a test application that exercises both bridges). `build_all.py` runs the three tools against `dmq-target`: `dmq-spy --echo` must print its topics, `dmq-monitor --once` must list its node, and `dmq-thread --once` its `SpyBridge` thread.

Every build copies them to `tools/bin/` (gitignored), so they're always at `tools/bin/dmq-spy` (`.exe` on Windows), whether you build the tools on their own (`cmake -B build` in `tools/`, as `04_build_samples.py` does) or from the repo root with `DMQ_TOOLS=ON`, and in any configuration. The last build wins: Debug and Release overwrite each other. The Cellutron and Pumptron run scripts launch the tools from there. On Windows the copy fails while that tool is running, so close it before rebuilding.

The Wireshark dissector is a Lua script and needs no build; see [wireshark/README.md](wireshark/README.md) to install it.

---

## License
Distributed under the MIT License. See `LICENSE` for more information.
