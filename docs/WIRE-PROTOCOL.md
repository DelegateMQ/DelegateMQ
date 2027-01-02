# DelegateMQ Wire Protocol

**Status:** Draft. Protocol version 1.

This document defines the bytes DelegateMQ nodes exchange, so that an implementation in another language (Rust, C, Python without the native DLL, an FPGA) can talk to a C++ DelegateMQ node. It describes what the C++ library does today. Where this document and the code disagree, the code is right and this document needs fixing.

The key words MUST, MUST NOT, SHOULD and MAY are used as in RFC 2119.

## 1. Layers

| Layer | Defined in | What it carries |
| :--- | :--- | :--- |
| Framing | [§3](#3-framing-per-transport-class) | How one message is delimited on a given transport: a datagram, a length-prefixed TCP stream, a CRC-checked serial frame |
| Header | [§2](#2-message-header) | 10 bytes in front of every message: marker, node ID, version, remote ID, sequence number, payload length |
| Reliability | [§4](#4-acknowledgement-and-reliability) | ACKs, retries and duplicate filtering, keyed on the sequence number |
| Payload | [§6](#6-payload-encoding) | The serialized arguments of one remote call, or one DataBus message. The encoding is chosen per remote ID by the application |
| Envelopes | [§7](#7-servicelink-requestreply-trailer) | Optional structure inside the payload: the ServiceLink request/reply trailer |

## 2. Message header

Every message starts with a 10-byte header. All multi-byte fields are big-endian (network byte order).

| Offset | Size | Field | Value |
| :--- | :--- | :--- | :--- |
| 0 | 2 | `marker` | `0xAA55` (bytes `AA 55`) |
| 2 | 1 | `nodeId` | Sender's node ID, 1-255. `0` = unset |
| 3 | 1 | `version` | Protocol version, `1` |
| 4 | 2 | `id` | Remote ID (`DelegateRemoteId`). `0x0000` = ACK |
| 6 | 2 | `seqNum` | Sender's sequence number |
| 8 | 2 | `length` | Payload bytes that follow the header, 0-65535 |

Source of truth: `src/delegate-mq/port/transport/common/DmqHeader.h`.

### 2.1 Validation

A receiver MUST drop a message whose `marker` is not `0xAA55` or whose `version` is not `1`. A dropped message MUST NOT be delivered or acknowledged. A well-formed marker with another version is a frame from an incompatible peer, not line noise; an implementation MAY report the two cases separately. The C++ message and TCP transports don't: both are one invalid header (`DmqHeader::IsValid()`), and `DmqHeader::HasValidMarker()` is there to tell them apart. On a byte stream ([§3.4](#34-byte-streams-uart-usb-cdc-rs-485-spi-serial-ports)) the receiver skips bytes until it finds a marker, so an invalid header there is always a wrong version.

Where the framing gives the message's total size (a datagram, an ISO-TP message, an RPMsg message), the receiver MUST drop the message unless `length` equals the total size minus 10.

### 2.2 Node ID

`nodeId` identifies the sender. It is part of the duplicate-filter key ([§4.3](#43-duplicate-filtering)) and routes ServiceLink replies ([§7](#7-servicelink-requestreply-trailer)). Every node that sends the same remote IDs to a common receiver SHOULD have a unique non-zero node ID. With `0`, a receiver can only tell senders apart by remote ID, which is correct only when each remote ID has a single sender.

An ACK carries the node ID of the node sending the ACK (the receiver of the original message).

### 2.3 Remote IDs

The remote ID names the destination endpoint (a remote delegate) or the DataBus topic's wire ID. Applications assign IDs; both ends MUST agree on the ID and the payload encoding for each.

Reserved IDs. A C++ `Participant` faults when `0x0000` or `0xFFFA`-`0xFFFF` is given as a topic's wire ID (`Participant::IsReservedRemoteId()`). The rest of `0xFF00`-`0xFFFF` is kept for future library IDs and isn't enforced:

| ID | Name | Use |
| :--- | :--- | :--- |
| `0x0000` | `ACK_REMOTE_ID` | Acknowledgement ([§4](#4-acknowledgement-and-reliability)). Never an application message |
| `0xFFFA` | `LINK_HEARTBEAT_REMOTE_ID` | `LinkNode` link heartbeat, empty payload |
| `0xFFFB` | `THREAD_STATS_REMOTE_ID` | `ThreadStatsPacket` for `dmq-thread` |
| `0xFFFC` | `NODE_HEALTH_REMOTE_ID` | `NodeHealthPacket` for `dmq-monitor` |
| `0xFFFD` | `NODE_INFO_REMOTE_ID` | `NodeInfoPacket` for `dmq-monitor` |
| `0xFFFE` | `SPY_REMOTE_ID` | `SpyPacket` for `dmq-spy` |
| `0xFFFF` | `INVALID_REMOTE_ID` | Never sent. Used internally for "no ID" |

Applications SHOULD use IDs `0x0001`-`0xFEFF` and leave `0xFF00`-`0xFFFF` to the library.

A string in a diagnostic packet (`0xFFFB`-`0xFFFE`) MUST be at most 1024 bytes, whatever the sender's `DMQ_SERIALIZE_MAX_STRING_SIZE`, and a receiver of those packets MUST accept strings up to 1024 bytes. The consoles are built with the default limit, so a longer string would lose the whole packet. `SpyReporter` and `NodeReporter` cut each string to 1024 bytes, or to the build's limit if it is smaller (`DIAG_STRING_CAP`, `SpyPacket.h`), end it with `...`, and report the cut (`ReporterError::TRUNCATED`). `NodeInfoPacket`'s topic list leaves out whole topics instead and ends with `...+N`, and `NodeHealthPacket`'s last event is at most 95 bytes; neither is reported as a cut.

### 2.4 Sequence numbers

The sender assigns `seqNum`. Retries of a message MUST reuse its original sequence number. An ACK carries the sequence number of the message it acknowledges, and nothing else identifies that message, so:

- A sender MUST use one counter for all the remote IDs it sends on one link, so that no two of its unacknowledged messages share a sequence number.
- The C++ `SpyReporter` and `NodeReporter` each number their messages with a counter of their own, so each MUST have a link (transport) to itself. On a link shared with application messages, an ACK for a reporter message could clear a pending application message with the same number: a false delivery success.
- The counter increments by one per new message and wraps from `0xFFFF` to `0x0000`. The start value is not significant: the C++ `Dispatcher` starts at 0, the interop DLL at 1.

## 3. Framing per transport class

The header and payload are the same on every transport. What differs is how a message is delimited.

### 3.1 Message transports

UDP (Windows, Linux, lwIP, NetX, Zephyr), multicast UDP, Unix domain datagram sockets, Win32 named pipes, ISO-TP over CAN, RPMsg, NNG and ZeroMQ (both with an optional ID prefix, [§3.2](#32-zeromq-and-nng)), MQTT.

```
[ header (10) ][ payload (length) ]
```

One transport message is exactly one DelegateMQ message. No padding, no trailer.

- **UDP:** the receiver ACKs to the source address of the datagram (`recvfrom()`).
- **ISO-TP:** the 10-byte header counts toward the ISO-TP message length, so a payload is at most 4085 bytes (4095 − 10).
- **MQTT:** messages travel as binary MQTT payloads on one MQTT topic that both ends configure. ACKs go back on a reply topic the sender subscribes to (see `MqttTransport.h`).
- **Win32 named pipes:** message-mode pipes (`PIPE_TYPE_MESSAGE`, `PIPE_READMODE_MESSAGE`), so one read returns one whole message. A message larger than the receiver's buffer (`ERROR_MORE_DATA`) is read to its end and dropped, so its tail isn't taken for the next message.

### 3.2 ZeroMQ and NNG

As [§3.1](#31-message-transports). With the PUB/SUB `filterById` option (`ZeroMqTransport`, `NngTransport`), each message is prefixed by 2 bytes holding the remote ID again, big-endian, so the library's subscription filter can match on it:

```
[ id (2) ][ header (10) ][ payload (length) ]
```

A receiver using the prefix MUST drop a message whose prefix doesn't equal the header's `id`.

### 3.3 TCP stream

TCP on Windows, Linux, lwIP, NetX and Zephyr.

```
[ header (10) ][ payload (length) ][ header (10) ][ payload ] ...
```

Messages are written back to back with no separator. The receiver reads exactly 10 bytes, then exactly `length` bytes. There is no resynchronization: a header that fails validation, or a `length` larger than the receiver's buffer, makes the receiver close the connection. A frame that has started MUST complete within the receiver's frame timeout (C++ default 2 s, `DMQ_TCP_FRAME_TIMEOUT_MS`) or the connection is closed.

ACKs are written back on the same connection.

### 3.4 Byte streams: UART, USB-CDC, RS-485, SPI, serial ports

```
[ header (10) ][ payload (length) ][ crc (2) ]
```

- `crc` is CRC-16/CCITT-FALSE over the header and payload: polynomial `0x1021`, initial value `0xFFFF`, not reflected, no final XOR. Check value for ASCII `123456789`: `0x29B1`. Sent big-endian.
- **Synchronization:** the receiver scans for the bytes `AA 55`. It tracks the previous byte, so `AA AA 55` syncs on the second `AA`. The marker is not escaped: an `AA 55` inside a payload can cause a false sync after line noise, which the CRC then rejects.
- **Drops:** a bad header, a `length` larger than the receive buffer, or a bad CRC drops the frame, and the receiver goes back to scanning for a marker. A frame cut short by lost bytes is dropped when the next byte doesn't arrive within the receiver's inter-byte timeout.
- **Re-scan:** the scan after a drop starts at the byte after the dropped frame's `AA`, not after the bytes it took. A false sync (an `AA 55` in line noise or a payload) whose bogus `length` swallowed the start of a real frame therefore doesn't lose that frame. Source: `FrameDecoder::Fail()`.
- **SPI:** bytes `0xFF` and `0x00` outside a frame are idle filler and are skipped by the marker scan.

Source of truth: `src/delegate-mq/port/transport/framed-stream/FrameCodec.h`, `src/delegate-mq/extras/util/crc16.h`.

### 3.5 Shared memory

`ShmRingTransport` stores the encoded header and the payload in fixed-size slots of a ring shared by two cores or two processes of the same build. The slot layout is an in-memory structure, not a wire format, and is out of scope here.

### 3.6 Payload size limits

The header allows payloads up to 65535 bytes, but each transport and build has a smaller limit (`DMQ_UDP_BUFFER_SIZE`, `DMQ_TCP_BUFFER_SIZE`, `DMQ_UART_MAX_PAYLOAD`, `DMQ_CAN_MAX_PAYLOAD`, `DMQ_RPMSG_MAX_PAYLOAD`). The limits are per deployment: both ends MUST be configured for the largest message they exchange. See the decision matrix in `src/delegate-mq/port/transport/README.md`.

## 4. Acknowledgement and reliability

### 4.1 ACK message

An ACK is a header with no payload:

| Field | Value |
| :--- | :--- |
| `id` | `0x0000` |
| `seqNum` | The acknowledged message's `seqNum` |
| `nodeId` | The ACKing node's own node ID |
| `length` | `0` |

On a byte stream the ACK carries a CRC like any frame.

### 4.2 Receiver rules

- A receiver that has a send path back to the sender MUST ACK every valid message that isn't itself an ACK. This applies whether or not the sender asked for reliability (there is no flag for it), whether or not the remote ID has a handler, and whether or not the message is a duplicate ([§4.3](#43-duplicate-filtering)): the ACK confirms arrival, not processing.
- A receiver MUST NOT ACK an ACK, or a message dropped by validation ([§2.1](#21-validation), [§3](#3-framing-per-transport-class)).
- The ACK goes back on the path the message arrived on: the datagram's source address, the same TCP connection, the reverse direction of the serial link, or (MQTT, some ZeroMQ setups) a separately configured reply channel.

### 4.3 Duplicate filtering

A retry whose original arrived (only the ACK was lost) arrives twice. A receiver SHOULD filter duplicates before delivery:

- The key is (`nodeId`, `id`). For each key the receiver remembers the last N sequence numbers it delivered (C++ default N = 8, `DMQ_SEQ_HISTORY_SIZE`) and when each arrived.
- A message whose `seqNum` matches a remembered entry younger than the expiry window is a duplicate: ACK it, don't deliver it.
- A match older than the window is a new message reusing the number (the sender restarted or wrapped). It is delivered and the entry's time refreshed.
- The receiver SHOULD bound the number of keys it keeps, since `nodeId` comes from the network (C++: 64, `DMQ_SEQ_HISTORY_MAX_KEYS`). When the table is full, the key heard from least recently is evicted. If it was heard within the window, a retry on it can now be delivered twice; the C++ receivers that filter (below) report `ERR_CAPACITY_EXCEEDED`.
- The window SHOULD equal the sender's retry window, timeout × (retries + 1). C++ default: (3 + 1) × 2 s = 8 s (`DMQ_SEQ_HISTORY_EXPIRY_MS`).

In the C++ library the DataBus `Participant` filters duplicates (and so `NetworkNode` and `LinkNode`, which are built on it), as do `RemoteDispatcher` and the interop DLL, all with `dmq::util::DuplicateFilter` (`extras/util/DuplicateFilter.h`). A receive loop that an application writes itself for a plain remote delegate or `RemoteChannel` filters only if it calls that filter before invoking the endpoint; otherwise, with a `RetryMonitor` on the sending side, a lost ACK delivers the message to its handler twice, and the handler MUST tolerate a repeat (be idempotent) or check a sequence field in the payload.

Consequence for senders: a sender that restarts and numbers from the start again has its first messages dropped as duplicates for up to one window, if the numbers collide with ones the receiver still remembers. A message that must survive a sender restart carries its own session or sequence field in the payload.

### 4.4 Sender rules (reliable sends)

Reliability is a sender-side choice per link (`RemoteDispatcher` with `ReliableTransport`) or per message (`NetworkNode`, `Reliability::RELIABLE`). For a reliable send:

1. Store the encoded message and record it as pending under its `seqNum`.
2. Send it.
3. On an ACK with that `seqNum`, report success and forget the message.
4. If no ACK arrives within the timeout (C++ default 2 s, `DMQ_TRANSPORT_MONITOR_TIMEOUT_SEC`), resend the same bytes with the same `seqNum`, up to the retry limit (C++ default 3, `DMQ_RETRY_MONITOR_MAX_RETRIES`).
5. After the last retry times out, report delivery failure and forget the message.

A sender MUST bound its pending messages (C++ default 100, `DMQ_TRANSPORT_MONITOR_MAX_PENDING`) and report a send rejected because the bound is reached, rather than drop it silently. An ACK for a sequence number that isn't pending (late, or for an unreliable send) is ignored.

An unreliable send is sent once and not tracked. The receiver ACKs it anyway ([§4.2](#42-receiver-rules)); the sender ignores the ACK.

### 4.5 Ordering

There is no reordering at this layer. On message transports and byte streams, a retried message can arrive after later messages. On TCP, messages arrive in order within one connection; a reconnect can produce a retry after newer messages, or a duplicate outside the history window.

## 5. Delivery

After validation, ACK handling and duplicate filtering, the receiver passes the payload to the handler registered for `id`. A message whose `id` has no handler is ACKed ([§4.2](#42-receiver-rules)) and reported as an error on the receiving side (`ERR_NO_DISPATCHER`); it is not delivered.

## 6. Payload encoding

The payload is the serialized arguments of one remote call, or for a DataBus topic, the one message object. The encoding is chosen per remote ID (per remote delegate, per DataBus topic) and is not identified on the wire: both ends MUST be configured with the same serializer and the same type for each remote ID.

| Serializer | Portable across languages | Notes |
| :--- | :--- | :--- |
| MessagePack (`msgpack`) | Yes | **The interop format.** [§6.1](#61-messagepack-interop-format) |
| MessageSerialize (`serialize`, the C++ default) | Possible, not yet supported | [§6.2](#62-messageserialize-informative) |
| JSON (`rapidjson`) | Yes | UTF-8 JSON text; the schema is the application's |
| Raw (`raw`) | No | Memory image of each argument; same ABI only |
| Bitsery, Cereal | No | Library-specific formats |

### 6.1 MessagePack interop format

Each argument of the call is encoded as one MessagePack object, and the objects are concatenated in argument order. There is no outer array or count.

A struct declared with `MSGPACK_DEFINE(f1, f2, ...)` encodes as a MessagePack array of its fields in declaration order; nested structs are nested arrays. A DataBus topic has one argument, the message struct, so its payload is a single array.

```cpp
struct CommandMsg { int pollingRateMs = 1000; MSGPACK_DEFINE(pollingRateMs); };
// payload: 91 CD 03 E8   (fixarray(1), uint16 1000)
```

A remote delegate `void(int, std::string)` called with `(7, "hi")` has payload `07 A2 68 69`: two top-level objects, not an array.

Strings are MessagePack `str` (UTF-8), byte buffers `bin`. Implementations SHOULD encode integers in the smallest MessagePack form; decoders MUST accept any width that fits the target type.

### 6.2 MessageSerialize (informative)

The C++ default serializer. Summarized here so a non-C++ implementation can decode it; it is not yet a stable cross-language format.

- Each argument is written in order. All numbers are **little-endian**, regardless of host (unlike the header).
- Each value is preceded by a 1-byte type tag, except primitive elements inside a container:

| Tag | Type | Body |
| :--- | :--- | :--- |
| `0x01` | Literal (integer, float, bool, enum) | `sizeof(T)` bytes, little-endian |
| `0x08` | String | `u16` byte count, then bytes (no terminator) |
| `0x09` | Wide string | `u16` count of 2-byte units, then the units, little-endian, on every platform. Where `wchar_t` is 2 bytes (Windows) a character above U+FFFF goes as its two UTF-16 units; where it is 4 bytes (Linux, `arm-none-eabi`) such a character fails to serialize (`INVALID_INPUT`) |
| `0x14` | Vector, `std::array` | `u16` element count, then elements |
| `0x15` | Map | `u16` entry count, then key, value, key, value ... |
| `0x16` | List | `u16` element count, then elements |
| `0x17` | Set | `u16` element count, then elements |
| `0x1E` | Endian marker | 1 byte, `1` = little-endian writer. Written only by an explicit `serialize::writeEndian()` call; the library never writes it, and numbers are little-endian regardless |
| `0x1F` | User-defined object | `u16` size, then its fields as the object's `write()` emits them |

- Container elements that are primitives have no tag, except in a `std::vector<bool>`: each of its elements is a tagged literal (`01 00` or `01 01`), so a `vector<bool>` can't be read as a `std::array<bool, N>`. Elements that are strings, containers or objects keep theirs.
- An object's `u16` size counts from the start of the size field itself to the end of the object. A reader that knows fewer fields skips the rest using the size, which is how a newer sender stays compatible with an older receiver.
- Limits (defaults): strings 1024 bytes, containers 64 elements, objects nested 5 deep. A build may change them; the diagnostic packets keep strings within 1024 bytes in every build ([§2.3](#23-remote-ids)).

Source of truth: `src/delegate-mq/port/serialize/serialize/msg_serialize.h`.

### 6.3 Diagnostic payloads

The reserved IDs `0xFFFB`-`0xFFFE` ([§2.3](#23-remote-ids)) carry MessageSerialize payloads that `dmq-spy`, `dmq-monitor` and `dmq-thread` read. `LINK_HEARTBEAT_REMOTE_ID` (`0xFFFA`) has an empty payload. Every number below is a tagged literal (`01`, then its bytes little-endian), every string a tagged string (`08`, `u16` length, bytes), at most 1024 bytes ([§2.3](#23-remote-ids)).

Three of them are one user-defined object (`1F`, `u16` size), whose fields follow in this order. A reader skips fields past the ones it knows using the size ([§6.2](#62-messageserialize-informative)), so new fields go at the end.

| ID | Packet | Fields, in order |
| :--- | :--- | :--- |
| `0xFFFE` | `SpyPacket` | `topic` str, `value` str (the stringified message, `?` without a stringifier), `timestamp_us` u64 (sender's clock, usually since boot), `nodeId` str |
| `0xFFFD` | `NodeInfoPacket` | `nodeId` str, `hostname` str, `ipAddress` str, `uptimeMs` u64, `totalMsgCount` u32, `topicsStr` str: topics joined by `;`. If they don't all fit, the list ends `;...+N` for the N left out (or is `...+N` alone). A `;` inside a topic name is ambiguous |
| `0xFFFC` | `NodeHealthPacket` | `nodeId` str, `ipAddress` str, `sources` u32 (bits: 1 DataBus, 2 transport, 4 retry, 8 allocator), `dataBusErrors`, `sendTimeouts`, `deliveryFailures`, `capExceeded`, `pendingExceeded` u32, `lastEvent` str, then optionally `poolBlockSize`, `poolPeak`, `poolCapacity`, `poolPeakBytes` u32. A sender built before the pool fields stops after `lastEvent`: read them as 0 |

`0xFFFB` `ThreadStatsPacket` has no object wrapper; its fields are written one after another: `cpu_name` str, `thread_name` str, `queue_depth`, `queue_depth_max_window`, `queue_depth_max_all`, `queue_size_limit` u32, `latency_avg_ms`, `latency_max_window_ms`, `latency_max_all_ms`, `invoke_avg_ms`, `invoke_max_window_ms`, `invoke_max_all_ms` f32, `dispatch_count` u64, `stack_size`, `stack_free_min` u32 (`0xFFFFFFFF`: unknown on this port).

Source of truth: `src/delegate-mq/extras/databus/SpyPacket.h`, `NodePackets.h`, `src/delegate-mq/extras/util/ThreadMonitorSer.h`. Decoder: `tools/mcp/dmq_wire.py`.

## 7. ServiceLink request/reply trailer

A `ServiceLink` request or reply is an ordinary message on the service's remote ID whose payload is the service's serialized value followed by an 8-byte trailer:

| Offset from trailer start | Size | Field | Value |
| :--- | :--- | :--- | :--- |
| 0 | 4 | `requestId` | Big-endian. Non-zero; chosen by the requester; a reply echoes it |
| 4 | 1 | `node` | The requester's node ID, in a request and in its reply |
| 5 | 1 | `kind` | `1` = request, `2` = reply |
| 6 | 1 | `status` | `0` = OK. A request MUST carry `0`. Reply codes below |
| 7 | 1 | `version` | `1` |

A reply with a non-OK status carries no value: the payload is the trailer alone. A receiver locates the trailer as the last 8 bytes of the payload. A receiver MUST drop a trailer with an unknown `version`, `requestId` 0, `kind` other than 1 or 2, a request with a non-zero status, or a status above 11.

Reply status codes (`RequestStatus`): 0 OK, 1 TIMEOUT, 2 CANCELLED, 3 TABLE_FULL, 4 NO_SERVER, 5 UNKNOWN_SERVICE, 6 REJECTED, 7 HANDLER_FAILED, 8 WOULD_DEADLOCK, 9 SEND_FAILED, 10 BAD_MESSAGE, 11 NO_ROUTE. Some are only ever produced locally by the requester (TIMEOUT, CANCELLED, WOULD_DEADLOCK, SEND_FAILED).

Source of truth: `src/delegate-mq/extras/databus/ServiceLink.h`.

## 8. Examples

Node 2 sends `CommandMsg{1000}` (MessagePack) on remote ID `0x0010`, sequence number 5:

```
Header:   AA 55 02 01 00 10 00 05 00 04
Payload:  91 CD 03 E8
```

- **UDP datagram (14 bytes):** `AA 55 02 01 00 10 00 05 00 04 91 CD 03 E8`
- **Serial frame (16 bytes):** the same, then CRC `F2 DC`

Node 1 acknowledges it:

- **UDP datagram (10 bytes):** `AA 55 01 01 00 00 00 05 00 00`
- **Serial frame (12 bytes):** the same, then CRC `C7 68`

## 9. Versioning

`version` changes only on an incompatible change to the header, framing, ACK or duplicate rules. Payload encodings and the ServiceLink trailer are versioned separately (the trailer by its own `version` byte, MessageSerialize objects by their size field). Adding a reserved remote ID in `0xFF00`-`0xFFFF` does not change the version.

## 10. Open items

- **Conformance tests:** a set of captured frames, and a test that runs a non-C++ peer against a C++ node over UDP and serial, covering ACK, retry, duplicate, bad CRC and bad version.
- **MessageSerialize:** decide whether it becomes a supported cross-language format (needs a full grammar and test vectors) or stays C++-only, with MessagePack as the interop format.
- **`nodeId` in practice:** whether a non-zero node ID should become required for multi-sender deployments.
