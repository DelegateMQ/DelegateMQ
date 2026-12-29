# DataBus

`dmq::databus::DataBus` is a high-level middleware built on top of DelegateMQ's core delegates. It provides a topic-based data distribution system (DDS Lite) that works across threads and remote nodes with full location transparency.

## Quick Start

Three steps to send data between components:

**1. Define a message type**
```cpp
struct TemperatureMsg : public serialize::I {
    float celsius = 0.0f;
    dmq::ByteWriter& write(serialize& ms, dmq::ByteWriter& os) override { return ms.write(os, celsius); }
    dmq::ByteReader& read (serialize& ms, dmq::ByteReader& is) override { return ms.read (is, celsius); }
};
```

**2. Subscribe**
```cpp
auto conn = dmq::databus::DataBus::Subscribe<TemperatureMsg>(
    "sensor/temperature",
    [](const TemperatureMsg& msg) { printf("Temp: %.1f C\n", msg.celsius); });
```

**3. Publish**
```cpp
TemperatureMsg msg;
msg.celsius = 36.6f;
dmq::databus::DataBus::Publish("sensor/temperature", msg);
```

> **Note:** Deriving from `serialize::I` is only needed to send the type to another node; local pub/sub works with any copyable type. With no thread argument, the subscriber runs synchronously on the publisher's thread.
>
> **Note:** `Subscribe` returns a `dmq::ScopedConnection`. You must store this object (e.g., as a class member); if it goes out of scope, the subscription is automatically removed.
>
> **Setup Note:** This quick start assumes the DelegateMQ infrastructure (threads, timers, etc.) is already running. See [System Initialization](#system-initialization) for details.

## Core Concepts

- **Topic**: A unique string identifier for a data stream (e.g., `"sensor/battery_voltage"`).
- **Participant**: A bridge to a remote node. Manages topic mappings and transport integration.
- **QoS (Quality of Service)**: Per-subscription configuration (e.g., Last Value Cache, rate limiting).
- **Data Model**: Each topic carries one typed value `void(T)`.

## System Architecture

### High-Level View

The diagram below shows how the `DataBus` reaches remote nodes. It holds up to `dmq::MAX_PARTICIPANTS` participants. Each `Participant` sends and receives through one `ITransport`, using an `ISerializer` per topic. A `NetworkNode` creates participants for its peers and registers them with `DataBus::AddParticipant()`. Local subscribers are kept per topic in `m_signals`.

![DataBus Architecture](images/DataBusArchitecture.svg)

## System Initialization

Before using the `DataBus`, the underlying DelegateMQ infrastructure must be initialized.

### 1. Threading (for Async Subscribers)
If you use `Subscribe` with a thread argument, that thread must be created and running.
```cpp
dmq::os::Thread workerThread("Worker");
workerThread.CreateThread();
// ...
DataBus::Subscribe<float>("topic", handler, &workerThread);
```

### 2. Timer Loop (for QoS Features)
**Deadline Monitoring** (`dmq::databus::DeadlineSubscription<T>`) relies on the `dmq::util::Timer` system. Call `Timer::ProcessTimers()` periodically (e.g., every 1-10ms) from a main loop or dedicated task, or sleep until the next timer is due using `Timer::GetNextExpiry()` and `Timer::SetScheduleChangedHandler()` for event-driven / low-power processing (see [`Timer.h`](../src/delegate-mq/extras/util/Timer.h) and [`databus/local`](../example/sample-projects/databus/local/README.md)).
```cpp
while (app_running) {
    dmq::util::Timer::ProcessTimers();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
}
```

### 3. Remote Node Polling (for Remote Distribution)
The `DataBus` does not create internal threads. To receive data from remote participants, you must manually poll `ProcessIncoming()` on your participant instances or use a helper like `NetworkNode`.
```cpp
// participant is a shared_ptr<dmq::databus::Participant>
while (app_running) {
    participant->ProcessIncoming();
}
```

### 4. Memory Allocator (Optional)
On embedded systems, you may want to enable the fixed-block allocator (`DMQ_ALLOCATOR`) to prevent heap fragmentation during high-frequency pub/sub.

## Component Reference

### DataBus (`dmq::databus::DataBus`)
The central registry. Manages topic-to-signal mappings, the Last Value Cache (LVC), and the participant registry.

### Participant (`dmq::databus::Participant`)
A bridge to a remote entity. Maps topic strings to numeric IDs and uses an `ITransport` and `ISerializer` for network communication.

### Transport (`dmq::transport::ITransport`)
Low-level communication interface (e.g., UDP, Serial, TCP).

### NetworkNode (`dmq::databus::NetworkNode`) & LinkNode (`dmq::databus::LinkNode`)
Helper templates that bundle transports, participants (one receive participant, plus reliable and unreliable outbound participants), ACK/retry reliability, and `ServiceLink` behind one `Send()`/`Receive()` API. `NetworkNode` manages multiple UDP-style peers on one receive thread; `LinkNode` wraps a single-peer full-duplex transport (UART, shared memory, or RPMsg) with a send thread and either an internal receive thread (`INTERNAL_THREAD`) or caller-driven `Poll()` (`EXTERNAL_POLL`).

## Internal Data Flow

- **Publish**: Captures timestamp → Updates LVC → Notifies Monitor → Dispatches to local subscribers (Sync/Async) → Iterates Participants for remote Send → Fires "unhandled" if no interests.
- **Receive**: Polling → Transport Read → Header Validation (marker, version) → ACKs consumed by the transport → Duplicate Filtering (per sender and remote ID) → Deserialization → Re-Publish (local only, or also forwarded to other links with `Delivery::RELAY` / `AddRelayTopic`).

> **Local vs. Remote Paths:** Local pub/sub dispatches typed C++ values directly into `m_signals` with no `DmqHeader`, framing, or serializer — keeping inter-thread communication as fast as a regular delegate call. Serialization and `DmqHeader` framing happen only at a `Participant` boundary when data crosses a transport to another process or node.

## Remote Integration

### Setup Checklist
Remote distribution requires these specific calls (silent failure if missed):

**For Sending (this node → remote):**
1. `participant->AddRemoteTopic(topic, remoteId)`: Maps topic string to a network ID.
2. `DataBus::AddParticipant(participant)`: Registers the remote node with the bus.
3. `DataBus::RegisterSerializer<T>(topic, serializer)`: Required for network serialization.

**For Receiving (remote → this node):**
1. `DataBus::AddParticipant(participant)`: Registers the remote node with the bus.
2. `DataBus::AddIncomingTopic<T>(topic, remoteId, participant, serializer)`: Maps the incoming network ID to the topic.
3. **Polling Loop**: You must call `participant->ProcessIncoming()` in a loop (or use `NetworkNode`) to drive the receive side and dispatch data to local subscribers.

**Serializers (including `raw::Serializer`):**
Each remote topic uses any `dmq::ISerializer<void(T)>` — the built-in serializer, MessagePack, Cereal, Bitsery, RapidJSON, or [`dmq::serialization::raw::Serializer<void(T)>`](../src/delegate-mq/port/serialize/raw/RawSerializer.h). `raw::Serializer` is always available regardless of `DMQ_SERIALIZE_*` and copies each argument's bytes directly with no encoding overhead (useful for high-rate PODs or large `std::array` payloads between same-ABI peers built from the same headers, such as two cores of one chip over shared memory, two processes of one build, or identical boards). Every field must be trivially copyable (checked at compile time); use fixed-width types (`int32_t`, enums with a fixed underlying type), since a type like `long` compiles but differs in size between ABIs. It provides no endianness conversion or schema versioning, so use a portable serializer across differing ABIs.

### Relay Nodes
A relay (gateway) node receives a topic on one link and forwards it out others, for example to bridge UDP to a local IPC link or UART to Ethernet. All of the node's links share its one DataBus; each link sends only the topics registered on it. Mark the topic as relayed where it comes in, and as outgoing on each link it should go out on:

| Using | Inbound (relay) | Outgoing |
|---|---|---|
| `NetworkNode` or `LinkNode` | `Receive<T>(topic, id, ser, Delivery::RELAY)` | `Send<T>(topic, id, ser)` on the other link(s) |
| Bare `Participant`s | `DataBus::AddRelayTopic<T>(topic, id, participant, ser)` | `participant->AddRemoteTopic(topic, id)` + `RegisterSerializer<T>` |

For example, a controller with Ethernet peers (GUI, Safety) and a serial MCU, passing MCU telemetry to the GUI and GUI commands to the MCU:

```cpp
m_mcu.Receive<TempMsg>(topics::MCU_TEMP, RID_MCU_TEMP, serTemp, Delivery::RELAY);  // in from the MCU...
m_network.Send<TempMsg>(topics::MCU_TEMP, RID_MCU_TEMP, serTemp);                  // ...out to the peers

m_network.Receive<PumpCmd>(topics::PUMP_CMD, RID_PUMP_CMD, serCmd, Delivery::RELAY); // in from the GUI...
m_mcu.Send<PumpCmd>(topics::PUMP_CMD, RID_PUMP_CMD, serCmd, Reliability::RELIABLE);   // ...out to the MCU
```

- **The relay uses the data too.** `AddRelayTopic` does a full `Publish`, so relayed data also reaches the relay node's own local subscribers. A gateway can log, display or act on what it forwards with an ordinary `DataBus::Subscribe`.
- **Transform before forwarding.** To filter or modify data on the way through, don't use `AddRelayTopic`. Receive the topic with `AddIncomingTopic`, subscribe to it, and publish the result on a different topic that is outgoing on the other link. It must be a different topic: a subscriber that republishes on its own topic receives that publish again, an endless local loop.
- **Each hop is independent.** The relay deserializes each message and serializes it again, so it needs the message type and a serializer for each relayed topic. Remote IDs only have to match between the two ends of one hop. Reliability is per hop too: with `ReliableTransport`, an ACK means the relay received the message, not that the final destination did.
- **One outgoing serializer per topic.** `DataBus::RegisterSerializer<T>(topic, ser)` sets one send serializer per topic across the whole bus (`NetworkNode::Send()` registers it; the last registration wins), while receive serializers are per link. If a gateway must forward the same message type out two links using different serializers (for example, `raw::Serializer` on a same-ABI link and the built-in serializer over Ethernet to a different ABI), use two topic names (receive with `AddIncomingTopic` and republish on the second topic).
- **The topic list is fixed.** The relay forwards only the topics registered in its code. There is no discovery across the bridge.
- **Topic names are global on the bus.** Every link delivers into the same DataBus, so two MCUs that both send `temp` are indistinguishable at the relay and beyond. Give each source its own topic (`mcu1/temp`, `mcu2/temp`). Remote IDs, by contrast, only have to be unique per link.
- **Participants are shared.** Every link's participants count against one `dmq::MAX_PARTICIPANTS` (`DMQ_MAX_PARTICIPANTS`, default 8). `NetworkNode` and `LinkNode` use two per peer (reliable and unreliable), so two Ethernet peers and two serial MCUs already use all 8. Raise it in the gateway's config; exceeding it reports `ERR_CAPACITY_EXCEEDED` and calls `FaultHandler`.
- **Send to some peers only.** `Send<T>(topic, id, ser, rel, {"GUI"})` maps a topic onto the named peers only; without the list it goes to every peer of the `NetworkNode`. Use it when a peer doesn't `Receive()` a topic: it would report each frame as `ERR_NO_DISPATCHER`. A relayed topic follows the same list.
- **One `NetworkNode` is one inbound link.** All of its peers arrive on a single receive participant. A topic relayed in from one of its peers and also `Send()` on the same `NetworkNode` goes back to every peer, including the sender. It isn't a loop (the sender receives it with `Delivery::LOCAL`), but the sender gets its own data back. Relay between different links.

[`databus/relay`](../example/sample-projects/databus/relay/README.md) is a worked example: a gateway relaying one topic each way between UDP and a named pipe (Windows) or Unix socket (Linux), and logging both. With `--shm` the local hop is shared memory (`ShmRingTransport`) instead: the layout of a dual-core MCU, where the network core relays to the real-time core.

### Relay Loop Hazard
A relay loop occurs when a node re-broadcasts a message back to its originator.
- **Prevention**: Use `AddIncomingTopic` / `Delivery::LOCAL` (local dispatch only, the default) for standard nodes. Use `AddRelayTopic` / `Delivery::RELAY` only on dedicated bridge/relay nodes that have no return path to the originator.
- `AddRelayTopic` forwards to the participants that list the topic as outgoing (`AddRemoteTopic`); it never makes the inbound participant outgoing for that topic, so relayed data is not echoed back out a duplex link it arrived on. Wire each relayed topic one way: inbound on one link, outgoing on the other(s). [`databus/relay`](../example/sample-projects/databus/relay/README.md) is a worked example.

## Topologies

`NetworkNode` doesn't impose a shape: a topology is just which nodes `AddPeer()` which other nodes, over any `ITransport`. Point-to-point, star, mesh, broadcast/multicast, bridging between different transports (e.g. UART ↔ Ethernet), same-box IPC, and broker-mediated setups are all just different `AddPeer()` wiring and transport choices, not distinct library features — including mixed reliability, since `Reliability::RELIABLE`/`UNRELIABLE` is a per-`Send()`-call choice, not a per-topology one. `example/cellutron`'s three-node mesh (see [`CELLUTRON.md`](../example/cellutron/CELLUTRON.md#hardware-topology)) is one concrete instance. Bridging between transports is explicit: a node that receives a topic delivers it locally only, unless it receives that topic with `Delivery::RELAY` (`NetworkNode`) or `AddRelayTopic` (bare `Participant`); see [Relay Nodes](#relay-nodes) and [Relay Loop Hazard](#relay-loop-hazard). [`databus/relay`](../example/sample-projects/databus/relay/README.md) is a three-node UDP ↔ local IPC example.

`NetworkNode::AddPeer()` takes an address and port, so it fits multi-peer UDP-style transports: one listen socket plus one socket per peer. Point-to-point full-duplex transports with `SetTransportMonitor()` and `Close()` — UART (`SerialTransport`, `Stm32UartTransport`), shared memory (`ShmRingTransport`, `Win32ShmTransport`, `LinuxShmTransport`), or RPMsg (`OpenAmpRpmsgTransport`, `LinuxRpmsgTransport`) — carry both directions to one peer over a single transport object. Use [`dmq::databus::LinkNode<Transport>`](../src/delegate-mq/extras/databus/LinkNode.h) (`#include "delegate-mq/extras/databus/LinkNode.h"`): it exposes the same `Send()`/`Receive()`/`Services()` API, `Reliability`/`Delivery` options, and status signals as `NetworkNode` (plus `OnSendDropped` for send-queue overflow and `RecvMode::INTERNAL_THREAD` vs `EXTERNAL_POLL` / `Poll()`), so topology and error-reporting code can be written once as a template and applied to either link type.

The hard constraints are compile-time capacities, not grown as peers join: each `NetworkNode`'s `MaxPeers`/`MaxTopics` (see [Template parameters](../src/delegate-mq/extras/databus/README.md#template-parameters)), and the process-wide `dmq::MAX_PARTICIPANTS`, which every link draws from (two participants per peer). Peers can be removed at runtime with `NetworkNode::RemovePeer(name)` (freeing its participants, `ServiceLink` route via `RemoveRoute()`, monitors, socket, and fixed slot for reuse by subsequent `AddPeer()` calls; check active count with `GetPeerCount()`). `LinkNode` is restartable after `Stop()`: re-open `GetTransport().Create(...)` and call `Start()` again — all `Send()`/`Receive()` topics and `Services()` registrations are preserved automatically.

## Error & Status Reporting

DataBus reports two structurally different things: **errors** (`dmq::DelegateError` — something is wrong with a topic/type/serializer/transport) and **status** (delivery/backpressure health for RELIABLE messages — nothing is wrong yet, but worth watching). For a single process-wide hook that observes DataBus errors together with transport, reliability, service, thread, timer, and reporter errors, register `dmq::SetErrorHandler()` (`extras/util/Error.h`); it fires unlatched alongside the DataBus and `NetworkNode` signals below.

### Errors — `DataBus::SubscribeError`

```cpp
auto conn = dmq::databus::DataBus::SubscribeError(
    [](const dmq::xstring& topic, dmq::DelegateError error) {
        std::cerr << "DataBus error on " << topic << ": " << (int)error << "\n";
    });
```

Fires for (non-exhaustive):
- `ERR_TYPE_MISMATCH` — the same topic string used with two different C++ types across `Publish`/`Subscribe`/`RegisterSerializer`/`RegisterStringifier` calls. A **local programmer-error detector**: `T` is a compile-time template parameter, so this can never be triggered by a remote peer's wire bytes, only by your own process's source code.
- `ERR_NO_SERIALIZER` / `ERR_SERIALIZE` / `ERR_DESERIALIZE` — a topic has remote interest but no serializer registered, or serialization/deserialization itself failed.
- `ERR_BUFFER` — the message's `ByteWriter` or `ByteReader` was left failed (bad or truncated data).
- `ERR_MESSAGE_TOO_LARGE` — the serialized message is larger than `dmq::MAX_MESSAGE_SIZE` (`DMQ_MAX_MESSAGE_SIZE`). Nothing is sent.
- `ERR_NO_DISPATCHER` — a message arrived with a remote ID that has no incoming topic registered on that participant.
- `ERR_NO_TARGET` — a remote delegate received a message but has no function bound to call.
- `ERR_TRANSPORT_RECEIVE` — a `Participant` encountered a transport receive error (`ITransport::Receive()` returned `< 0`, e.g. corrupt framing, truncated packet, or closed/broken socket). Routine empty polls (`ITransport::RECEIVE_NO_DATA`) are *not* reported. Call `participant.SetStopping(true)` before closing a transport when driving `Participant::ProcessIncoming()` directly so shutdown does not report a spurious `ERR_TRANSPORT_RECEIVE`.
- `ERR_CAPACITY_EXCEEDED` — a fixed-size capacity limit was reached (e.g. `dmq::MAX_PARTICIPANTS`, or a participant's duplicate-detection histories, `DMQ_SEQ_HISTORY_MAX_KEYS`).

The topic a participant's error names is the topic itself when it knows one: mapped by `AddRemoteTopic()`, or registered with `DataBus::AddIncomingTopic()`/`AddRelayTopic()`. A remote ID with a handler but no topic (`Participant::RegisterHandler()` alone) is named `RemoteId:<id>`, and one with no handler at all `UnknownRemoteId:<id>`. Those last IDs come from the network, so all of them share one latch entry.

`ERR_TYPE_MISMATCH`, and `ERR_CAPACITY_EXCEEDED` for `dmq::MAX_PARTICIPANTS`, are followed by a hard fault (`DMQ_ASSERT()`) immediately after the report — the report is a last diagnostic before `FaultHandler` runs, not a chance to recover. A full duplicate-detection table is not a fault: the participant reports `ERR_CAPACITY_EXCEEDED`, evicts the history heard from least recently, and keeps running. Errors are latched per (topic, error code) — reported once unless `DataBus::EnableContinuousErrors(true)` is set. Per-participant errors reach `DataBus::SubscribeError` for every participant added via `DataBus::AddParticipant()`; for receive-only participants that are not outbound publish targets, use `DataBus::ForwardParticipantErrors(participant)` (note: this enables continuous-error mode on the participant so `DataBus` owns latching dynamically, without consuming a `MAX_PARTICIPANTS` slot).

For non-error diagnosis of silent drops, `DataBus::SubscribeUnhandled` fires whenever a `Publish()` has no local subscribers and no interested remote participants (useful for catching misspelled topic strings; note it also fires when seeding an LVC topic before any subscriber connects, and again once a topic's last subscriber has disconnected):

```cpp
auto unhandledConn = dmq::databus::DataBus::SubscribeUnhandled(
    [](const dmq::xstring& topic) {
        printf("No subscribers on topic: %s\n", topic.c_str());
    });
```

### Status — `NetworkNode` signals

If you use `NetworkNode` (see [Multi-Process Quickstart](../src/delegate-mq/extras/databus/README.md#multi-process-quickstart--networknode) in the module README), it automatically forwards receive-participant errors into `DataBus::SubscribeError` and exposes six additional signals with no `DataBus::SubscribeError` equivalent:

```cpp
auto failConn = g_net.OnDeliveryFailed.Connect(
    [](const dmq::xstring& peer, dmq::DelegateRemoteId id, uint16_t seq) {
        std::cerr << "Delivery to " << peer << " failed (retries exhausted): id=" << id << " seq=" << seq << "\n";
    });
auto statusConn = g_net.OnPeerSendStatus.Connect(
    [](const dmq::xstring& peer, dmq::DelegateRemoteId id, uint16_t seq, dmq::util::TransportMonitor::Status status) {
        if (status == dmq::util::TransportMonitor::Status::TIMEOUT)
            std::cerr << "Still retrying delivery to " << peer << ": id=" << id << " seq=" << seq << "\n";
    });
auto capConn = g_net.OnPeerCapExceeded.Connect(
    [](const dmq::xstring& peer, size_t count) {
        std::cerr << peer << ": " << count << " unacked messages\n";
    });
```

- `OnDeliveryFailed(peerName, remoteId, seqNum)` — a `Reliability::RELIABLE` message exhausted its retry budget without being ACKed. Fires **once**, only after retries are exhausted — distinct from the repeated `TIMEOUT` status an individual retry attempt produces along the way. If you never see this for a topic, either it's delivering fine or it's `UNRELIABLE` (no retry/ack tracking at all).
- `OnPeerSendStatus(peerName, remoteId, seqNum, status)` — fires on every per-attempt outcome for a `RELIABLE` message: `SUCCESS` when an ACK arrives, or `TIMEOUT` on each retry attempt before the budget is exhausted. A message can report `TIMEOUT` several times while still being retried before either succeeding or finally firing `OnDeliveryFailed` once. `SUCCESS` fires on every acked message, so most apps only care about the `TIMEOUT` case.
- `OnPeerCapExceeded(peerName, count)` / `OnPeerPendingExceeded(peerName, remaining)` — backpressure health: too many unacked messages queued for a peer, or the retry monitor falling behind draining expired entries. Not errors by themselves — a widening trend across repeated calls is the signal to watch for, not a single occurrence.
- `OnDuplicateDropped(remoteId, seqNum, nodeId)` — a frame whose sequence number was already seen from the same sender (node ID) for that remote ID was filtered on receive (normal during retries; a steady stream can indicate a misconfigured duplicate `DMQ_NODE_ID`).
- `OnPeerStateChanged(peerName, up)` — a peer started or stopped answering heartbeats. Needs `SetHeartbeat(interval, timeout)`; `IsPeerUp(name)` reads the same state on demand.

Routine `ITransport::RECEIVE_NO_DATA` returns during `NetworkNode`'s short-timeout polling are **not** reported as errors — only genuine receive failures (`result < 0`) report `ERR_TRANSPORT_RECEIVE`.

## Design Philosophy

- **No Hidden Threads**: `DataBus` and `Participant` create no threads; all work happens on application threads. Opt-in link helpers are the exceptions: `NetworkNode` owns one receive thread, and `LinkNode` owns one send thread plus an optional receive thread (`RecvMode::INTERNAL_THREAD`), created by `Start()` and exposed for priority/stack/affinity configuration.
- **Minimal Metadata**: Each remote message carries only a small `DmqHeader` (marker, node ID, version, remote ID, sequence number, payload length). No timestamps go on the wire; the application adds what it needs.
- **Data-Centric**: Focused on the **State** of the system.

## Pub/Sub vs. RPC

| | `dmq::databus::DataBus` (Pub/Sub) | `dmq::databus::ServiceLink` (Request/Reply) | `dmq::RemoteChannel` (RPC) |
|:---|:---|:---|:---|
| **Paradigm** | Data-centric (State) | Confirmed command or query | Call-centric (Action) |
| **Arguments** | One typed value `void(T)` | One request `Req`, one reply `Rep` | Arbitrary `RetType(A, B, C, ...)` |
| **Addressing**| Topic string | Remote ID, to one peer | Remote ID |
| **Return Value**| None | The reply, or a status saying why not | None (`RemoteInvokeWait()` can block until the remote ACKs) |
| **Link** | Any DataBus link | The same DataBus link as the topics | Its own (`RemoteDispatcher`) |

## Request/Reply (`ServiceLink`)

Publish/subscribe is one-way. When the sender needs the answer (read a parameter from an I/O board, open a valve and know it opened), use request/reply on the same link (`extras/databus/ServiceLink.h`):

```cpp
// Both sides, before or after Start(): the service's remote ID and serializers
node.Services().AddService<ReadParamReq, ReadParamRep>(READ_PARAM_ID, reqSer, repSer);

// Server: the handler's result goes back to the requester
node.Services().Serve<ReadParamReq, ReadParamRep>(READ_PARAM_ID, MakeDelegate(this, &Io::ReadParam), &ioThread);
RequestResult<ReadParamRep> Io::ReadParam(const ReadParamReq& req) {
    if (!Valid(req)) return RequestStatus::REJECTED;
    return ReadParamRep{ ... };                         // OK
}

// Client: blocking, with a deadline ...
auto r = node.Services().Request<ReadParamReq, ReadParamRep>(READ_PARAM_ID, req, 200ms);
if (r) Use(*r.value); else Report(ToString(r.status));

// ... or asynchronous: the result (or TIMEOUT, CANCELLED, ...) on a thread of yours
node.Services().RequestAsync<ReadParamReq, ReadParamRep>(READ_PARAM_ID, req, 200ms,
    MakeDelegate(this, &Process::OnReadParam, processThread));
```

- **Where:** `NetworkNode::Services()`, `LinkNode::Services()`, or a `ServiceLink` on any `Participant` (`ServiceLink link(participant, transport)`). Requests and replies share the link with its topics: one serial line, shared-memory ring, or UDP port.
- **A status, always:** `RequestResult<Rep>` holds the reply's value, or a `RequestStatus`: `TIMEOUT`, `CANCELLED`, `REJECTED` (the server's handler refused), `NO_SERVER`, `UNKNOWN_SERVICE`, `TABLE_FULL`, `NO_ROUTE`, `WOULD_DEADLOCK`, `SEND_FAILED`, `BAD_MESSAGE`, `HANDLER_FAILED`.
- **On the wire:** the service's own serializers write the payload, followed by an 8-byte trailer (request ID, requester node ID, request or reply, status, version). Any serializer works, and the `DmqHeader` is unchanged.
- **Several requesters:** a reply goes back by the requester's node ID (`DmqHeader::SetLocalNodeId()`, `NetworkNode::AddPeer(name, addr, port, nodeId)`). One peer without a node ID works; with several, give each one, or a reply fails with `NO_ROUTE` rather than reach the wrong node.
- **Threads:** the link's receive thread receives requests and replies. A blocking `Request()` on it returns `WOULD_DEADLOCK`; a slow server handler belongs on a handler thread (`Serve(..., &thread)`) so it doesn't hold up the link's other traffic. `RequestAsync()` timeouts are swept by `ProcessTimeouts()` (`NetworkNode` calls it on its thread).
- **Memory:** fixed tables, `DMQ_SERVICE_MAX_PENDING` (8) requests in flight, `DMQ_SERVICE_MAX_SERVICES` (8), `DMQ_SERVICE_MAX_ROUTES` (4). Each pending slot's `dmq::Semaphore` is created lazily on its first blocking `Request()`, so a `NetworkNode` (or async-only link) that never makes blocking requests creates no semaphores. A full pending table fails the request with `TABLE_FULL`. `AddRoute()` faults when the route table is full; `TryAddRoute()` returns `false` instead (`NetworkNode` uses it per peer and logs a warning rather than faulting if `MaxPeers > DMQ_SERVICE_MAX_ROUTES`, with requests to that peer failing with `NO_ROUTE`). Late or unroutable replies are counted (`GetDroppedCount()`) and reported (`OnDropped()`).
- **Retries:** send through a reliable transport (`NetworkNode` and `LinkNode` do). A transport retry is dropped as a duplicate on the server, but a request the application sends again after a timeout runs the handler again: make commands set a state, not toggle one.
- **Cancel:** `Cancel(id)`, `CancelAll()` (e.g. on an E-stop); `Stop()` cancels the requests in flight.

Pumptron's GUI self-test asks the controller for its status this way (`GetStatus`, `RID_GET_STATUS`): over UDP to the simulator and the ESP32-S3, and over RS-232 to the STM32F4. Thread ports only (it waits on semaphores); not with `DMQ_THREAD_NONE`.

## Features

- **Location Transparency**: Same API for inter-thread and inter-node communication.
- **Type Safety**: Runtime checks prevent mismatched data types on the same topic.
- **Content Filtering**: `DataBus::SubscribeFilter<T>(topic, handler, predicate, thread, qos)` delivers only messages matching a predicate (evaluated with the handler on the target thread if one is given).
- **Spying and Monitoring**: Observe all local bus traffic with human-readable formatting, with no serializer required.
  - **Stringifiers**: Use `RegisterStringifier<T>(topic, func)` to format custom message types.
  - **Monitor Hook**: `DataBus::Monitor(handler, thread)` receives a `SpyPacket` (topic, stringified value, timestamp) for every publish.
  - **Spy Tool**: Forward traffic to [`dmq-spy`](../tools/TOOLS.md) via `dmq::databus::SpyReporter` (embedded targets, over any `ITransport`) or `SpyBridge` (desktop wrapper in `tools/bridge/spy/`).
- **Duplicate Protection**: Automatic filtering of redundant network packets.

## Threading and Performance

- **No hidden threads**: You control the CPU via application threads (`NetworkNode` owns one receive thread; `LinkNode` owns a send thread plus an optional receive thread).
- **No threads at all**: on bare metal (`DMQ_THREAD_NONE`, with `DMQ_DATABUS` `ON`, off by default there) local topics work in a super loop: every `Publish()` runs its subscribers before it returns. [`bare-metal/databus-local`](../example/sample-projects/bare-metal/databus-local/README.md) runs modules joined only by topics, with a late subscriber and a rate-limited one, on a Cortex-M4 under QEMU. `NetworkNode`, `LinkNode`, `SpyReporter`, `NodeReporter` and `ServiceLink` need a thread port.
- **Publishing**: Runs on the caller's thread. Synchronous subscribers are called there, async subscribers are queued to their own thread, and remote sends happen there too unless the participant has a send thread (`NetworkNode` and `LinkNode` set one).
- **Receiving**: Polled via `Participant::ProcessIncoming()`.
- **Latency**: Dominated by transport timeouts and OS scheduler wake-ups.
- **Queue Policy**: Configurable `FullPolicy` (FAULT, DROP, TIMEOUT) for async subscribers.

## Quality of Service (QoS)

- **Last Value Cache (LVC)**: New subscribers receive the latest snapshot immediately. With an async `thread` on `Subscribe()`, a fresher live publish can arrive before the cached snapshot (LVC rewind — see [Ordering and Guarantees](#ordering-and-guarantees), or use `SubscribeLatest()`).
- **Lifespan**: Capped age for LVC values; skip delivery if stale.
- **Min Separation**: Rate-limits delivery to specific subscribers (e.g., throttle 1kHz to 20Hz). Note that publishes arriving inside the throttle window are silently dropped, so a burst that ends inside the window can leave the subscriber on an earlier value — use **`DataBus::SubscribeLatest()`** instead when the final value must always arrive.
- **Latest-Value Coalescing (`DataBus::SubscribeLatest<T>(topic, fn, thread, qos)`)**: `KEEP_LAST(1)` async delivery backed by `dmq::util::LatestDelegate<void(const T&)>` (thread ports only; zero template cost for `Subscribe()` callers that don't use it). At most one wake-up message is queued on `thread` at any time; newer publishes overwrite any undelivered value so the subscriber always receives the freshest snapshot without queue buildup. Supports `lastValueCache`/`lifespan` (using `DeliverIfEmpty()` so a stale LVC snapshot never overwrites a newer live publish); mutually exclusive with `minSeparation` (`DMQ_ASSERT_TRUE`). To inspect per-subscription overwrite counts (`GetOverwrittenCount()`), construct a `LatestDelegate<void(const T&)>` directly and connect it via `DataBus::Subscribe()` (`thread = nullptr`).
- **Deadline Monitoring**: Detects when a publisher goes silent via `dmq::databus::DeadlineSubscription<T>`.
  - **Note**: Requires calling `dmq::util::Timer::ProcessTimers()` periodically for the deadline to fire: from a main loop or a task, or from a SysTick handler on bare metal only. On an RTOS, call it from a task, not an ISR (see `Timer.h`).

## Ordering and Guarantees

`DataBus` intentionally does **not** hold a per-topic reorder buffer on the receiver: keeping middleware RAM and latency minimal means the transport handles framing and duplicate suppression while the application handles stale/out-of-order filtering where order matters.

### Local vs. Remote Ordering

- **Single Node (single publisher):** Strict FIFO order for a single producer-consumer pair (sync or async on one subscriber thread).
- **Multi-Publisher:** Concurrent publishers to the same topic can interleave arbitrarily; add a timestamp or sequence number if order across publishers matters.
- **Async LVC Rewind:** When subscribing with `lastValueCache = true` and a target `thread`, a newer live publish can be queued and delivered *before* the cached LVC snapshot arrives on that thread. Guard state topics with `MonotonicGuard` below, or use `DataBus::SubscribeLatest()` (whose `DeliverIfEmpty()` never lets a cached snapshot overwrite a newer live value).
- **Unsubscribe is not a barrier:** Destroying a subscription's `dmq::ScopedConnection` stops future deliveries, but a delivery already in progress on a publisher's thread, or already queued on the subscriber's thread, can still run once. If the callback captures an object that is destroyed right after unsubscribing, guard its lifetime; see [SIGNALS.md](SIGNALS.md#disconnect-and-calls-already-in-progress).

### Transport Impact & Retries

- **UDP:** Can drop, duplicate, and reorder datagrams.
- **Serial / UART / Shared Memory / RPMsg:** Preserves FIFO order on the wire, though lossy serial links can drop frames.
- **TCP / ZeroMQ:** Delivers reliably and in order on a single connection. For single-publisher topics without async LVC rewind or application-level resend after reconnect, an application sequence number is usually unnecessary. You still need one if you use async `Subscribe()` with LVC, have multiple publishers on one topic, or resend state/commands after a reconnect.
- **`Reliability::RELIABLE` retries:** Lost frames are retransmitted by `ReliableTransport` without blocking subsequent publishes, so a retried message (`#2`) can arrive *after* a newer message (`#3`) even on an otherwise ordered link.

### Transport vs. Application Sequence Numbers

`DmqHeader::seqNum` is a **16-bit, per-hop transport counter** used internally for ACK matching (`ReliableTransport`) and duplicate suppression (`Participant`). It is not exposed to subscribers, does not reorder out-of-order arrivals, and is stamped fresh on each hop of a relay node.

- **Duplicate suppression & sender restarts:** `Participant` tracks recently seen `(nodeId, remoteId, seqNum)` tuples for `dmq::SEQ_HISTORY_EXPIRY` (`DMQ_SEQ_HISTORY_EXPIRY_MS`) to drop transport retries. If a peer reboots and restarts `DmqHeader::seqNum` from 1, its new messages can be dropped as duplicates until that window expires. The history keeps only the last `DMQ_SEQ_HISTORY_SIZE` (default 8) numbers per sender and remote ID, so a retry is caught only if fewer newer messages on that ID arrived since the original: about 4 msg/s per reliable ID at the default 2 s ACK timeout. Faster reliable topics need `DMQ_SEQ_HISTORY_SIZE` of at least msg/s × ACK timeout, or a retry after a lost ACK can be handled twice. A participant keeps at most `DMQ_SEQ_HISTORY_MAX_KEYS` (64) of these histories, one per (sender node ID, remote ID): when full, the least recently heard one is dropped, and dropping one heard within the expiry window reports `ERR_CAPACITY_EXCEEDED`. Keep it at least senders × incoming remote IDs.
  - Tune `participant->SetSeqHistoryExpiry(expiry)` to match the sender's retry window (ACK timeout × retries) — long enough to catch retries, and short enough both to recover quickly after a restart and to stay below `65536 / (per-sender msg/s)` so high-rate 16-bit sequence numbers do not wrap inside the window.
  - Watch `OnDuplicateDropped` (or `DuplicatesDropped()`) to spot unexpected drops after a peer restart or a duplicate `DMQ_NODE_ID`.
  - For traffic that must survive a sender restart cleanly, include an application-level session/sequence field in the message payload (see `example/sensor-node`'s `MessageBase` and [APP-GUIDE.md](APP-GUIDE.md#pitfalls)).

### Handling Out-of-Order Messages (`#3` arrives before `#2`)

How you respond to out-of-order delivery depends on the topic's data model:

- **Latest-state topics (telemetry, setpoints, status) — drop stale:** Embed a monotonic counter in the payload and discard anything older than the last accepted value using [`dmq::util::MonotonicGuard`](../src/delegate-mq/extras/util/MonotonicGuard.h) (handles unsigned wraparound for 32-bit and smaller types; not thread-safe, so keep it on the subscriber's thread):

```cpp
#include "delegate-mq/extras/util/MonotonicGuard.h"

dmq::util::MonotonicGuard<uint32_t> guard;

auto conn = dmq::databus::DataBus::Subscribe<SetpointMsg>(
    "pump/setpoint",
    [&guard](const SetpointMsg& msg) {
        if (!guard.IsNewer(msg.seq))
            return; // Drop stale or out-of-order arrival (#2 after #3)
        ApplySetpoint(msg.targetRpm);
    },
    &controlThread);
```

- **Ordered event/delta streams (where `#2` cannot be skipped):** Prefer an ordered transport (TCP, ZeroMQ, serial, shared memory) — or, over UDP, detect gaps (`msg.seq != expected`) and either buffer/reorder in the subscriber or request a full state resync via `ServiceLink`. Make state-changing commands idempotent (set a target state rather than toggling one).

See [APP-GUIDE.md](APP-GUIDE.md#checklist) for the full production checklist covering sequence expiry, LVC rewind, and restart handling.

## Examples

### Local Pub/Sub
```cpp
auto conn = dmq::databus::DataBus::Subscribe<int>("status", [](int s) { /* ... */ });
dmq::databus::DataBus::Publish<int>("status", 1);
```
See [`databus/local`](../example/sample-projects/databus/local/README.md) for a complete single-process sample (no transport or serializer between threads) covering LVC/lifespan, sync vs. async delivery, `minSeparation`, `SubscribeFilter`, `DeadlineSubscription`, `SubscribeUnhandled`, and `dmq-spy`.

### Async Dispatch (Thread)
```cpp
auto conn = dmq::databus::DataBus::Subscribe<int>("status", handler, &myThread);
```

### Remote Distribution
```cpp
auto participant = std::make_shared<dmq::databus::Participant>(transport);
participant->AddRemoteTopic("telemetry", 100);
dmq::databus::DataBus::AddParticipant(participant);
dmq::databus::DataBus::RegisterSerializer<MyData>("telemetry", serializer);
```
See [`databus/basic`](../example/sample-projects/databus/basic/README.md) for a client/server UDP example, and [DataBus samples](../example/sample-projects/databus/README.md) for the full list (multicast, relay, FreeRTOS, Zephyr, MQTT, interop).

### Advanced: Cellutron System
See the [Cellutron Example](../example/cellutron/CELLUTRON.md) for a comprehensive, real-world system architecture using DataBus across multiple threads and nodes.
