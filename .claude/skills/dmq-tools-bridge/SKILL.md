---
name: dmq-tools-bridge
description: DelegateMQ tools/bridge and tools/mcp rules. Use when adding or changing a bridge under tools/bridge/ (SpyBridge, NodeBridge, MqttBridge, JsonTopics, a new JSON bridge) or the MCP server under tools/mcp/.
---

# DelegateMQ tools bridges

`tools/` is desktop-only diagnostic code: `std::` primitives are fine here (see "Port Exception" in skill `dmq-library`).

- `tools/bridge/` is split by purpose: `common/` (shared JSON layer: `JsonTopics`, `BridgeJson.h`), `spy/` (`SpyBridge`), `node/` (`NodeBridge`), `mqtt/` (`MqttBridge`). Put a new bridge in its own `tools/bridge/<name>/` with a `<Name>Bridge.cmake` helper (`dmq_add_<name>_bridge(target)`), following `mqtt/MqttBridge.cmake`.
- **JSON bridges are `JsonTopics::ISink`s.** Applications declare their JSON view once with `JsonTopics::Expose<T>()` / `Accept<T>()`; a bridge serves whatever is registered and must not grow its own per-topic Publish/Subscribe API.
- A bridge sends on its own thread (`FullPolicy::DROP`, drops reported rate-limited), so a slow peer can't hold up the JsonTopics thread or other bridges. It must not queue sends while disconnected; replay `JsonTopics::LatchedValues()` on (re)connect instead, after marking itself connected, so the newest value always goes out last.
- Inbound commands go to `JsonTopics::Inbound()` directly on the bridge's receive thread, never through the DROP send queue, so a command can't be dropped behind outbound traffic.
- Report through `JsonTopics::OnEvent()`, prefixed with the bridge name (e.g. `"MQTT: "`).
- **The MCP server (`tools/mcp/`) decodes the reporters' packets in Python** (`dmq_wire.py`), not with the C++ serializers. A change to `SpyPacket`, `NodeInfoPacket`, `NodeHealthPacket` or `ThreadStatsPacket` fields, or to a diagnostic remote ID, needs the same change there and a case in `test_dmq_wire.py`; then check it against live packets: run `dmq-target` and call the server's tools (`get_status` must show 0 decode errors). It is read-only unless started with `--allow-commands`; then `send_command` reaches only `JsonTopics::Accept<T>()` topics through `MqttBridge` (`dmq_mqtt.py`), so the application's `fromJson` stays the safety boundary. Keep the gates (`--allow-commands`, `--command-topics`, the rate cap, the destructive tool annotation) and don't add a command path that bypasses `Accept()`. A change to MqttBridge's topic scheme (`/set`, `/online`) also changes `dmq_mqtt.py`.
- **The MCP server is also the PyPI package `dmq-mcp`** (`tools/mcp/pyproject.toml`, page `PYPI.md`, MCP Registry entry `server.json`, name `io.github.DelegateMQ/dmq-mcp`), with its own version (`__version__` in `dmq_mcp.py`, the same in both `server.json` version fields; `test_package.py` checks). A new module goes in `pyproject.toml`'s `py-modules`; a new dependency in both `pyproject.toml` and `requirements.txt`; a raised `mcp` floor also in the `test` matrix of `.github/workflows/dmq_mcp.yml`. `PYPI.md` is shown without the repository, so its links are absolute and it must keep the `mcp-name:` line. Releasing it (a `dmq-mcp-vX.Y.Z` tag on `master`, separate from the library's releases): `tools/mcp/README.md`, "Versions and Releases".
- User docs for the tools: `tools/TOOLS.md`; for the MCP server, `tools/mcp/README.md`.
