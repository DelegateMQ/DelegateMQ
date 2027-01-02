# DelegateMQ Wireshark Dissector

A [Wireshark](https://www.wireshark.org/) Lua plugin that decodes DelegateMQ remote delegate traffic on UDP and TCP.

Without it, DelegateMQ packets show as raw UDP/TCP data. With it, each message shows its header fields, an ACK flag, an optional topic label and the payload, and Wireshark's filters and statistics work on those fields.

![Wireshark decoding live DelegateMQ UDP traffic](wireshark.png)

```
DelegateMQ, node=2 ID=103 (cell/status/run) seq=42 len=22
    Marker: 0xaa55
    Node ID: 2
    Version: 1
    Remote ID: 103 (0x0067)
    [ACK: False]
    [Topic: cell/status/run]
    Sequence: 42
    Payload Length: 22
    Payload: 0a1f...
```

## What It Decodes

Every DelegateMQ message on a network transport starts with a 10-byte header, big-endian (`src/delegate-mq/port/transport/common/DmqHeader.h`):

| Offset | Field | Notes |
|--------|-------|-------|
| 0 | Marker (`uint16`) | Always `0xAA55` |
| 2 | Node ID (`uint8`) | Sender's node ID (`DMQ_NODE_ID`). `0` = unset |
| 3 | Version (`uint8`) | Wire protocol version. Currently `1` |
| 4 | Remote ID (`uint16`) | `DelegateRemoteId`. `0` is an ACK |
| 6 | Sequence (`uint16`) | Per-sender sequence number. An ACK echoes the sequence it acknowledges |
| 8 | Length (`uint16`) | Payload length in bytes. `0` for an ACK |
| 10 | Payload | Serializer output (`serialize`, MessagePack, ...) |

- **UDP:** one message per datagram.
- **TCP:** a stream of back-to-back messages. The dissector reassembles messages that span TCP segments. In a capture started mid-stream, it skips to the next header and decodes from there.
- **Payloads are not decoded.** The wire carries no type information, so the payload is shown as bytes.
- **Not supported:** the serial transport (it adds a CRC and is rarely captured by Wireshark), and transports with their own framing (ZeroMQ, NNG, MQTT).

## Install

1. Find your personal Lua plugins folder: **Help > About Wireshark > Folders > Personal Lua Plugins**. Typically:
   - Windows: `%APPDATA%\Wireshark\plugins`
   - Linux / macOS: `~/.local/lib/wireshark/plugins`
2. Copy `dmq.lua` into it.
3. Optional: copy a topic table next to it (see [Topic Labels](#topic-labels)).
4. Restart Wireshark, or use **Analyze > Reload Lua Plugins** (`Ctrl+Shift+L`).

Check it loaded: **Analyze > Enabled Protocols** lists `DMQ` and `DMQ_TCP`.

## Finding the Traffic

- **UDP, no setup:** a heuristic recognizes DelegateMQ on any UDP port by the `0xAA55` marker and a length field matching the datagram size. A peer with another protocol version is claimed too, and flagged. Turn it off under **Edit > Preferences > Protocols > DMQ > Detect on any UDP port** if it ever claims unrelated traffic.
- **UDP or TCP, fixed ports:** set **Edit > Preferences > Protocols > DMQ > UDP ports / TCP ports** (e.g. `5010-5013`).
- **One-off:** right-click a packet, **Decode As...**, and pick `DMQ` (UDP) or `DMQ_TCP` (TCP).

TCP has no heuristic: set the TCP port preference or use Decode As.

**Capturing on localhost** (e.g. all nodes on one PC, like Cellutron): on Windows this needs Npcap's loopback adapter, installed with Wireshark when "Support loopback traffic" is checked. Capture on **Adapter for loopback traffic capture**. On Linux, capture on `lo`.

## Display Filters

| Filter | Shows |
|--------|-------|
| `dmq` | All DelegateMQ messages |
| `dmq && !dmq.ack` | Data messages only |
| `dmq.ack` | ACKs only |
| `dmq.id == 103` | One remote ID |
| `dmq.node == 2` | One sending node |
| `dmq.topic contains "heartbeat"` | Messages whose topic label matches (needs a topic table) |
| `dmq.seq == 42` | A message and its ACK |
| `_ws.expert && dmq` | Malformed messages (see below) |

**Statistics > Conversations** and **Statistics > I/O Graphs** (with a `dmq.id == N` filter) show traffic per peer and per remote ID over time.

## Warnings

The dissector flags problems in Wireshark's **Expert Information**:

| Warning | Meaning |
|---------|---------|
| Invalid DelegateMQ marker | First two bytes aren't `0xAA55`. On TCP, the bytes up to the next header, shown as skipped: usually the capture started mid-stream or missed a segment |
| Unsupported DelegateMQ protocol version | Valid marker, but a version this dissector doesn't know. Usually a peer built from an older or newer DelegateMQ |
| Datagram shorter than a DelegateMQ header | UDP datagram under 10 bytes, on a port set as DelegateMQ |
| Payload shorter than header length | Header length claims more bytes than the UDP datagram held. A packet that only the capture cut short (a snapshot length) isn't flagged |
| Extra bytes after payload | UDP datagram longer than header plus payload |
| ACK with non-zero payload length | Remote ID 0 with a payload |

## Topic Labels

DelegateMQ has no discovery protocol, so nothing on the wire says which topic a remote ID carries (unlike DDS, whose discovery traffic lets Wireshark name topics automatically). Supply the mapping with a small Lua file that fills the global `dmq_topics` table:

```lua
dmq_topics = dmq_topics or {}
dmq_topics[100] = "cell/cmd/run"
dmq_topics[103] = "cell/status/run"
```

Copy it into the same plugins folder as `dmq.lua`. Load order doesn't matter.

A remote ID is a channel, not a topic. One ID can carry several topics (Cellutron's controller sends five sensor topics on one ID), so an entry is a free-form label.

Example: [`example/cellutron/wireshark/cellutron_topics.lua`](../../example/cellutron/wireshark/cellutron_topics.lua). Write one per project from its `RID_*` constants and the topics each node sends on them.

**Diagnostic consoles' traffic is labeled already.** DelegateMQ's reporters (`SpyReporter`/`SpyBridge`, `NodeReporter`/`NodeBridge`) send each packet for `dmq-spy`, `dmq-monitor` and `dmq-thread` as a DelegateMQ message with a reserved remote ID, which `dmq.lua` names: 65534 (0xFFFE) `[dmq-spy] SpyPacket`, 65533 `[dmq-monitor] NodeInfoPacket`, 65532 `[dmq-monitor] NodeHealthPacket`, 65531 `[dmq-thread] ThreadStatsPacket`. 65530 (0xFFFA) is `[LinkNode] heartbeat`, the link check between two `LinkNode`s. The reporters' packets usually go to UDP ports 9999 (spy) and 9998 (monitor and thread, often multicast 239.1.1.1). Filter them and the heartbeats out with `dmq && dmq.id < 65530`.

## Limitations

- Payloads are shown as bytes, not decoded fields.
- Topic labels need a hand-written table per project.
- Only the header-framed network transports are decoded (UDP, TCP).

## Tests

`python tools/wireshark/test_dmq_lua.py` builds small captures and checks what `tshark` (installed with Wireshark) decodes from them. Run it after changing `dmq.lua`.
