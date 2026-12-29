# dmq-mcp: MCP Server for a Running System

`dmq_mcp.py` is a [Model Context Protocol](https://modelcontextprotocol.io) server that lets a coding agent (Claude Code, Cursor, VS Code Copilot, or any MCP client) observe a running DelegateMQ system: DataBus traffic, nodes and their health, thread queues and latency, and log lines. With it, "why does my controller stall?" is answered from the live queue depths and drop counters instead of from the source code alone.

It listens for the same UDP packets as `dmq-spy`, `dmq-monitor` and `dmq-thread`, so the application needs nothing new: if those consoles can see it, so can the agent. By default it is read-only and never sends anything to the application.

Optionally, it can also [drive the system](#driving-the-system-commands) through the application's `MqttBridge`, so the agent can reproduce a problem, test a hypothesis or check a fix instead of waiting for it to happen.

## What the Application Sends

The server only sees what the application reports (see [TOOLS.md](../TOOLS.md) for the setup of each):

| Reporter in the application | Gives the agent |
|---|---|
| `SpyBridge` (desktop) or `SpyReporter` (embedded), port 9999 | DataBus traffic: `list_topics`, `read_topic`, `sample_traffic` |
| `SpyLogSink` (with the spy) | `DMQ_LOG_*` lines: `recent_logs` |
| `NodeBridge` or `NodeReporter`, port 9998 | Nodes and health counters: `list_nodes` |
| `ThreadMonitor` with `NodeBridge`/`NodeReporter` | Thread queues, latency, stack: `thread_table` |
| `MqttBridge` with `JsonTopics::Expose<T>()` / `Accept<T>()`, through an MQTT broker | JSON state: `mqtt_state`; commands: `send_command` (both optional, see below) |

`dmq-target` (built with the tools, `DMQ_TOOLS=ON`) sends all of these, for trying the server out.

Verified on hardware against the Pumptron controllers (`example/pumptron`): an ESP32-S3 over Wi-Fi and a dual-core NUCLEO-H755 over Ethernet with multicast, both reporting at once while the Pumptron self-test drove the pump.

## What It Can and Can't See

- **A node's whole DataBus.** A reporter runs on the node itself and sees every message published on its DataBus or received into it, from any thread. On a multi-core chip with one shared program (an ESP32-S3: the pump loop on one core, the network on the other), that includes the traffic between its cores.
- **Not direct calls.** An async delegate or `Signal` from one thread to another bypasses the DataBus, so it doesn't appear as traffic. Its effect shows in `thread_table`: the target thread's queue depth, dispatch latency and handler time.
- **A core or MCU without a reporter only through its link.** The Cortex-M4 of a NUCLEO-H755 (a separate program, linked to the M7 over shared memory) or an MCU on a serial link has no network of its own. The agent sees the topics that cross the link, as the linked node (the M7, or the PC application with `SpyBridge`) reports them, and none that stay on the far side. Its threads show only if it forwards its `ThreadMonitor` statistics over the link and the near side passes them on, as Pumptron's M4 does (topic `m4/ThreadStats`).
- **Health counters since boot.** `NodeReporter` counts from startup, so `diagnose` says how many happened since boot and how many while the server watched; counters that didn't grow are reported as info only. A node that reboots while watched (its counters drop) counts from zero again.
- **Values as text.** A topic shows its stringified value; without `DataBus::RegisterStringifier()` it shows `"?"`.
- **Repeated names.** Two boards may use the same node name (both Pumptron controllers are `Controller`): nodes and topics are listed as `name@ip`, and threads are told apart by the sender's IP address. `read_topic` takes either form.

## Install and Register

Python 3.10 or newer.

> **Not published yet.** Until the first `dmq-mcp` release, the commands below that fetch it from PyPI don't work: run it [from a clone](#from-a-clone).

The server's PyPI package is [`dmq-mcp`](https://pypi.org/project/dmq-mcp/). With [uv](https://docs.astral.sh/uv/) there is nothing to install first: `uvx` fetches it on first use. Register it with Claude Code:

```shell
claude mcp add delegatemq -- uvx dmq-mcp
```

Other clients take the same command in their MCP configuration, for example:

```json
{
  "mcpServers": {
    "delegatemq": {
      "command": "uvx",
      "args": ["dmq-mcp"]
    }
  }
}
```

For `--mqtt-broker`, which needs `paho-mqtt`, take the `mqtt` extra: `uvx --from "dmq-mcp[mqtt]" dmq-mcp`. Without uv, `pip install "dmq-mcp[mqtt]"` (or plain `dmq-mcp`) installs a `dmq-mcp` command to register instead of `uvx dmq-mcp`.

It is also listed in the [MCP Registry](https://registry.modelcontextprotocol.io) as `io.github.DelegateMQ/dmq-mcp`, so clients and directories that read the registry can install it from there.

### From a Clone

To run the copy in this repository (to change it, or to match a library version on a branch), install its dependencies and register the script; from the repository root (use an absolute path to run it from elsewhere):

```shell
pip install -r tools/mcp/requirements.txt
claude mcp add delegatemq -- python tools/mcp/dmq_mcp.py
```

This installs `mcp` and `paho-mqtt`; the second is only needed with `--mqtt-broker`.

### Options

Options go after the command (`uvx dmq-mcp`, `dmq-mcp` or the script path):

| Option | Default | Meaning |
|---|---|---|
| `--spy-port` | 9999 | Port the spy reporter sends to (`dmq-spy`'s) |
| `--node-port` | 9998 | Port the node reporter sends to (`dmq-monitor`'s and `dmq-thread`'s) |
| `--bind` | `0.0.0.0` | Address to listen on |
| `--multicast-group` | none | Join this group (e.g. `239.0.0.1`) when the reporters send multicast |
| `--interface` | `0.0.0.0` | Local interface for the multicast group |
| `--mqtt-broker` | none | Broker of the application's `MqttBridge` (`tcp://host:1883`); adds `mqtt_state`. No TLS |
| `--mqtt-prefix` | `dmq` | The bridge's `MqttBridge::Options::topicPrefix` |
| `--allow-commands` | off | Adds `send_command` (needs `--mqtt-broker`) |
| `--command-topics` | all accepted | Comma-separated topics or patterns `send_command` may use, e.g. `thermostat/*,pump/cmd` |
| `--max-commands-per-minute` | 30 | `send_command` rate limit |

With unicast, only one program can listen on a port: close `dmq-spy`/`dmq-monitor`/`dmq-thread`, or send to a multicast group so the consoles and the server all receive. A port that's taken shows in `get_status` as a bind error.

## Tools

| Tool | Returns |
|---|---|
| `get_status` | Ports, packets received, decode errors. Call it first: no data means the application isn't reporting to these ports |
| `diagnose` | Likely problems: silent nodes, health errors (since boot and while watched), queues near their limit, slow dispatch or handlers, low stack, a nearly full allocator pool, error logs, topics that stopped |
| `list_nodes` | Each node's host, IP, uptime, topics (`omitted`: how many a long list left out) and health counters (DataBus errors, ACK timeouts, delivery failures, cap/pending exceeded, last problem, pool peak) |
| `list_topics` | Topics per sending node, with count, rate and latest value |
| `read_topic` | A topic's latest values (up to 50), from every node or one |
| `sample_traffic` | The messages that arrive in the next few seconds (up to 30), optionally for one topic prefix |
| `thread_table` | Per thread: queue depth now/peak/limit, dispatch latency and handler time, dispatch count, stack free |
| `recent_logs` | `DMQ_LOG_*` lines by level and tag |
| `mqtt_state` | With `--mqtt-broker`: the bridge's exposed JSON topics with their latest values, and whether the bridge is online |
| `send_command` | With `--allow-commands`: sends a JSON command to an accepted topic, then returns what changed (see below) |

Values are what the application's stringifiers produce (`DataBus::RegisterStringifier`); a topic without one shows `"?"`. A message's `node` is the reporter's node ID, or the sender's IP address when it set none.

## Driving the System (Commands)

Started with `--mqtt-broker` and `--allow-commands`, the server adds `send_command(topic, payload, watch_seconds)`. It publishes the JSON `payload` to `<prefix>/<topic>/set`, which `MqttBridge` hands to the application's `JsonTopics::Accept<T>(topic, fromJson)` handler. It then watches for `watch_seconds` and returns what changed: MQTT topics, DataBus traffic (with the spy) and new WRN/ERR log lines. One call is a full experiment: stimulus and response.

```shell
claude mcp add delegatemq -- uvx --from "dmq-mcp[mqtt]" dmq-mcp --mqtt-broker tcp://127.0.0.1:1883 --mqtt-prefix thermo --allow-commands --command-topics "thermostat/*"
```

Commands change a real system, which may move hardware. The limits, from the application outward:

1. **The application decides what can be commanded.** Only topics it registers with `Accept<T>()` have a handler, and its `fromJson` validates every payload (range, units, state). This is the real safety boundary: write `fromJson` as if anyone on the broker could call it, because anyone can.
2. **The server is read-only unless started with `--allow-commands`.** Without it, `send_command` doesn't exist.
3. **`--command-topics`** narrows the topics further, and `--max-commands-per-minute` caps the rate. Payloads must be JSON, and wildcards and `/set` are refused.
4. **The client asks before each call.** The tool is marked destructive (not read-only), so Claude Code asks you to approve every `send_command` unless you allow it.
5. **Every command is logged** to the server's stderr, with its result.

Nothing confirms that the application accepted a command. A topic it didn't `Accept()` is ignored, and a payload `fromJson` rejects is reported only through `JsonTopics::OnEvent()`. To let the agent see rejections, forward those events to the log, which the spy carries with `SpyLogSink`:

```cpp
auto eventConn = JsonTopics::OnEvent().Connect(dmq::MakeDelegate([](const std::string& text) {
    DMQ_LOG_WRN("Bridge", "%s", text.c_str());
}));
```

Otherwise the agent judges the effect from the changes `send_command` returns: for example, a setpoint command followed by no change on the status topic.

The thermostat sample (`example/sample-projects/databus/mqtt-gateway`) is a quick way to try it, with any local broker (Mosquitto, or Python's `amqtt`).

## Files

- `dmq_mcp.py`: the server.
- `dmq_mqtt.py`: the MQTT link for `mqtt_state` and `send_command`.
- `dmq_wire.py`: decoders for the diagnostic packets (standard library only). The field order follows `SpyPacket.h`, `NodePackets.h` and `ThreadMonitorSer.h`; a change to those packets needs the same change here.
- `test_dmq_wire.py`: decoder and broker-URI tests, `python tools/mcp/test_dmq_wire.py`.
- `test_package.py`: package tests: the version in `dmq_mcp.py` and `server.json` match, `PYPI.md` names the registry entry, and the server starts over stdio and lists its tools, `python tools/mcp/test_package.py`.
- `pyproject.toml`, `PYPI.md` (the PyPI page), `LICENSE` (a copy of the repository's): the `dmq-mcp` package.
- `server.json`: the package's [MCP Registry](https://registry.modelcontextprotocol.io) entry.

## Versions and Releases

`dmq-mcp` has its own version, `__version__` in `dmq_mcp.py`, separate from the library's: a release of the library doesn't publish it, and it is released only when this folder changed. It reads the reporters' packets as DelegateMQ 4.0.0 and later send them; a change to those packets that it can't read the old way needs a new major version.

To release it (`master` changes only through pull requests):

1. In the pull request that takes the change into `master` (normally the library's release PR), set the new version in `dmq_mcp.py` and in `server.json` (both `version` fields); `test_package.py` checks they match.
2. After it merges, tag the `master` merge commit `dmq-mcp-vX.Y.Z` and push the tag. Workflow `dmq-mcp` (`.github/workflows/dmq_mcp.yml`) tests it, publishes it to PyPI, then publishes `server.json` to the MCP Registry.

The first release needs, once: a pending trusted publisher on PyPI for project `dmq-mcp` (owner `DelegateMQ`, repository `DelegateMQ`, workflow `dmq_mcp.yml`, environment `pypi`), and the environment `pypi` in the repository's settings. The registry login uses the workflow's GitHub token, which may publish under `io.github.DelegateMQ` because the repository belongs to that organization.
