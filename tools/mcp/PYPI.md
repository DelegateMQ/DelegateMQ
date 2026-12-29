# dmq-mcp: MCP Server for a Running DelegateMQ System

<!-- mcp-name: io.github.DelegateMQ/dmq-mcp -->

`dmq-mcp` is a [Model Context Protocol](https://modelcontextprotocol.io) server that lets a coding agent (Claude Code, Cursor, VS Code Copilot, or any MCP client) observe a running [DelegateMQ](https://github.com/DelegateMQ/DelegateMQ) system: DataBus traffic, nodes and their health, thread queues and latency, and log lines. With it, "why does my controller stall?" is answered from the live queue depths and drop counters instead of from the source code alone.

It listens for the UDP packets that DelegateMQ's diagnostic reporters send (`SpyReporter`/`SpyBridge` on port 9999, `NodeReporter`/`NodeBridge` on port 9998), the same ones the `dmq-spy`, `dmq-monitor` and `dmq-thread` consoles read, so an application that reports to those consoles needs nothing new. It runs on a PC on the same network as the devices: a desktop application, or an ESP32 or STM32 board over Wi-Fi or Ethernet.

**Read-only by default:** it never sends anything to the application. Started with `--mqtt-broker` and `--allow-commands`, it can also drive the system through the application's `MqttBridge`, only on topics the application accepts with `JsonTopics::Accept<T>()`.

## Install and Register

Python 3.10 or newer. With [uv](https://docs.astral.sh/uv/), nothing to install first; register it with Claude Code:

```shell
claude mcp add delegatemq -- uvx dmq-mcp
```

Other MCP clients take the same command in their configuration:

```json
{
  "mcpServers": {
    "delegatemq": { "command": "uvx", "args": ["dmq-mcp"] }
  }
}
```

Or install it with pip (`pip install dmq-mcp`) and run `dmq-mcp`. For the MQTT tools, install the extra: `uvx --from "dmq-mcp[mqtt]" dmq-mcp` or `pip install "dmq-mcp[mqtt]"`.

## Tools

| Tool | Returns |
|---|---|
| `get_status` | Ports, packets received, decode errors. Call it first |
| `diagnose` | Likely problems: silent nodes, health errors, queues near their limit, slow dispatch, low stack, a nearly full pool, error logs, stopped topics |
| `list_nodes` | Each node's host, IP, uptime, topics and health counters |
| `list_topics` | Topics per node, with count, rate and latest value |
| `read_topic` | A topic's latest values |
| `sample_traffic` | The messages that arrive in the next few seconds |
| `thread_table` | Per thread: queue depth, dispatch latency, handler time, stack free |
| `recent_logs` | `DMQ_LOG_*` lines by level and tag |
| `mqtt_state` | With `--mqtt-broker`: the `MqttBridge`'s JSON topics and their latest values |
| `send_command` | With `--allow-commands`: a JSON command to an accepted topic, then what changed |

## Options

`--spy-port` (9999), `--node-port` (9998), `--bind`, `--multicast-group` and `--interface` (when the reporters send multicast), `--mqtt-broker tcp://host:1883` and `--mqtt-prefix`, `--allow-commands`, `--command-topics` and `--max-commands-per-minute`. `dmq-mcp --help` lists them.

The full guide (what the application has to start, what the server can and can't see, the command limits) is in `tools/mcp/README.md` in the [DelegateMQ repository](https://github.com/DelegateMQ/DelegateMQ).

## Versions

`dmq-mcp` has its own version numbers, separate from the DelegateMQ library's. It reads the reporters' packets as DelegateMQ 4.0.0 and later send them.

## License

MIT, like DelegateMQ.
