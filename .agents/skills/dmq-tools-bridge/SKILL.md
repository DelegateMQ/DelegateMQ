---
name: dmq-tools-bridge
description: DelegateMQ tools/bridge rules. Use when adding or changing a bridge under tools/bridge/ (SpyBridge, NodeBridge, MqttBridge, JsonTopics, a new JSON bridge).
---

# DelegateMQ tools bridges

`tools/` is desktop-only diagnostic code: `std::` primitives are fine here (see "Port Exception" in skill `dmq-library`).

- `tools/bridge/` is split by purpose: `common/` (shared JSON layer: `JsonTopics`, `BridgeJson.h`), `spy/` (`SpyBridge`), `node/` (`NodeBridge`), `mqtt/` (`MqttBridge`). Put a new bridge in its own `tools/bridge/<name>/` with a `<Name>Bridge.cmake` helper (`dmq_add_<name>_bridge(target)`), following `mqtt/MqttBridge.cmake`.
- **JSON bridges are `JsonTopics::ISink`s.** Applications declare their JSON view once with `JsonTopics::Expose<T>()` / `Accept<T>()`; a bridge serves whatever is registered and must not grow its own per-topic Publish/Subscribe API.
- A bridge sends on its own thread (`FullPolicy::DROP`, drops reported rate-limited), so a slow peer can't hold up the JsonTopics thread or other bridges. It must not queue sends while disconnected; replay `JsonTopics::LatchedValues()` on (re)connect instead, after marking itself connected, so the newest value always goes out last.
- Inbound commands go to `JsonTopics::Inbound()` directly on the bridge's receive thread, never through the DROP send queue, so a command can't be dropped behind outbound traffic.
- Report through `JsonTopics::OnEvent()`, prefixed with the bridge name (e.g. `"MQTT: "`).
- User docs for the tools: `tools/TOOLS.md`.
