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

## Install

Python 3.10 or newer:

```shell
pip install -r tools/mcp/requirements.txt
```

This installs `mcp` and `paho-mqtt`; the second is only needed with `--mqtt-broker`.

## Register With an MCP Client

Claude Code, from the repository root (use an absolute path to run it from elsewhere):

```shell
claude mcp add delegatemq -- python tools/mcp/dmq_mcp.py
```

Other clients take the same command in their MCP configuration, for example:

```json
{
  "mcpServers": {
    "delegatemq": {
      "command": "python",
      "args": ["/path/to/DelegateMQ/tools/mcp/dmq_mcp.py"]
    }
  }
}
```

Options go after the script path:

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
| `diagnose` | Likely problems: silent nodes, health errors, queues near their limit, slow dispatch or handlers, low stack, a nearly full allocator pool, error logs, topics that stopped |
| `list_nodes` | Each node's host, IP, uptime, topics and health counters (DataBus errors, ACK timeouts, delivery failures, cap/pending exceeded, last problem, pool peak) |
| `list_topics` | Topics with count, rate and latest value |
| `read_topic` | A topic's latest values (up to 50) |
| `sample_traffic` | The messages that arrive in the next few seconds (up to 30), optionally for one topic prefix |
| `thread_table` | Per thread: queue depth now/peak/limit, dispatch latency and handler time, dispatch count, stack free |
| `recent_logs` | `DMQ_LOG_*` lines by level and tag |
| `mqtt_state` | With `--mqtt-broker`: the bridge's exposed JSON topics with their latest values, and whether the bridge is online |
| `send_command` | With `--allow-commands`: sends a JSON command to an accepted topic, then returns what changed (see below) |

Values are what the application's stringifiers produce (`DataBus::RegisterStringifier`); a topic without one shows `"?"`. A message's `node` is the reporter's node ID, or the sender's IP address when it set none.

## Driving the System (Commands)

Started with `--mqtt-broker` and `--allow-commands`, the server adds `send_command(topic, payload, watch_seconds)`. It publishes the JSON `payload` to `<prefix>/<topic>/set`, which `MqttBridge` hands to the application's `JsonTopics::Accept<T>(topic, fromJson)` handler. It then watches for `watch_seconds` and returns what changed: MQTT topics, DataBus traffic (with the spy) and new WRN/ERR log lines. One call is a full experiment: stimulus and response.

```shell
claude mcp add delegatemq -- python tools/mcp/dmq_mcp.py --mqtt-broker tcp://127.0.0.1:1883 --mqtt-prefix thermo --allow-commands --command-topics "thermostat/*"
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
