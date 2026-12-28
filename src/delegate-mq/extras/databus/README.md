# DataBus

The `dmq::databus::DataBus` is a central registry for topic-based communication within DelegateMQ. It provides a flexible publish-subscribe (Pub/Sub) architecture that decouples data producers from consumers.

## DataBus vs. RemoteDispatcher — Data Distribution vs. Remote Function Invoke

DelegateMQ has two distinct patterns for talking across threads/processes/machines. Picking the wrong one for the job shows up as awkward code, not a compile error, so it's worth knowing which is which before starting:

| | **DataBus** (this directory) | **RemoteDispatcher** ([`extras/rpc`](../rpc/README.md)) |
|---|---|---|
| Pattern | Publish/subscribe (data distribution) | Point-to-point RPC (remote function invoke) |
| Addressing | Topic string, many-to-many | Remote ID → one specific registered endpoint |
| Who receives | Any number of subscribers (0, 1, or many) — the publisher doesn't know or care who | Exactly one endpoint per remote ID |
| Call semantics | `Publish()` is always fire-and-forget from the caller's side; delivery outcome (if any) arrives later via signals (`OnPeerSendStatus`, `OnDeliveryFailed`) | `RemoteInvokeWait()` blocks the caller until the remote ACKs or times out, returning success/failure directly — plus a fire-and-forget mode too |
| How you use it | Compose: hold an `ITransport&` (`Participant`), or instantiate `NetworkNode<Transport>` — no subclassing required | Compose: hold a `dmq::rpc::RemoteDispatcher` as a member (`NetworkMgr`), connect to its `OnError`/`OnStatus`/`OnDeliveryFailed` Signals — no subclassing required |
| Reliability opt-in | Per topic — pass `Reliability::RELIABLE` or `UNRELIABLE` when registering an outgoing topic with `Send()` | Per-connection — the owning class decides once whether to wrap its transport in `ReliableTransport` |
| Multi-peer topology | Built in — `NetworkNode` manages any number of peers | One connection per `RemoteDispatcher` instance; the app manages multiple peers itself if it needs more than one |
| Typical use | Sensor data, telemetry, status broadcasts, state that should reach whoever's currently interested | Commands, remote function calls, request/response where the caller needs to know the call landed |

**Rule of thumb:** if you're asking "who needs to know this happened?" reach for DataBus. If you're asking "did that specific call succeed?" reach for RemoteDispatcher. If you need the answer (a value, or why there's none) on a DataBus link, use its request/reply, `ServiceLink` (below): it shares the link with the topics.

## Quickstart

Three steps to send data between components:

**1. Define a message type**
```cpp
// Any serializable struct (the Cellutron/Pumptron examples derive from their own
// MessageBase to add sequence numbers)
struct TemperatureMsg : public serialize::I {
    float celsius = 0.0f;
    dmq::ByteWriter& write(serialize& ms, dmq::ByteWriter& os) override { return ms.write(os, celsius); }
    dmq::ByteReader& read (serialize& ms, dmq::ByteReader& is) override { return ms.read (is, celsius); }
};
```

**2. Subscribe**
```cpp
// Connection owns the subscription — must stay in scope while callbacks are wanted
auto conn = dmq::databus::DataBus::Subscribe<TemperatureMsg>(
    "sensor/temperature",
    [](const TemperatureMsg& msg) {
        printf("Temp: %.1f C\n", msg.celsius);
    });
```

**3. Publish**
```cpp
TemperatureMsg msg;
msg.celsius = 36.6f;
dmq::databus::DataBus::Publish("sensor/temperature", msg);
// → subscriber lambda fires immediately on the calling thread
```

> **Connection lifetime**: `Subscribe` returns a `dmq::ScopedConnection`. Letting it go out of scope silently unsubscribes — store it in a member variable.

To dispatch to a specific thread instead of the caller's thread:
```cpp
auto conn = dmq::databus::DataBus::Subscribe<TemperatureMsg>(
    "sensor/temperature",
    dmq::MakeDelegate(this, &MySensor::OnTemp),
    &m_workerThread);   // callback executes on m_workerThread, not the publisher's thread
```

To span multiple processes over a network, see [Multi-Process Quickstart — `NetworkNode`](#multi-process-quickstart--networknode) below.

---

## Features

- **Topic-Based Communication**: Components interact via named string topics rather than direct object references.
- **Thread Dispatching**: Subscribers can specify an `dmq::IThread` to have their callbacks executed on a specific thread.
- **Quality of Service (QoS)**: Supports Last Value Cache (LVC) to provide the most recent data to new subscribers immediately upon connection.
- **Filtering**: `SubscribeFilter` allows subscribers to receive only the data that matches a specific predicate.
- **Remote Distribution**: `dmq::databus::Participant` integration allows the `dmq::databus::DataBus` to span multiple physical nodes over any supported transport (UDP, TCP, ZeroMQ, etc.).
- **Monitoring & Spying**: The `Monitor` API allows for global observation of all bus traffic, useful for logging, debugging, or UI dashboards.
- **Type Safety**: Built on C++ templates to ensure type-safe data transmission.
- **Request/Reply**: `ServiceLink` (`ServiceLink.h`, `NetworkNode::Services()`) sends a request to one peer and returns its handler's reply, or a `RequestStatus` saying why not (`TIMEOUT`, `REJECTED`, ...), blocking or async, on the same link as the topics. See [DATABUS.md](../../../../docs/DATABUS.md#requestreply-servicelink).
- **Bare Metal**: local topics work without threads (`DMQ_THREAD_NONE`), in a super loop; see `example/sample-projects/bare-metal/databus-local`.

## Basic Usage

### Subscribing to a Topic

```cpp
// Simple subscription on the current thread
auto conn = dmq::databus::DataBus::Subscribe<int>("Temperature", [](const int& value) {
    std::cout << "Temp changed: " << value << std::endl;
});

// Subscription dispatched to a specific worker thread
auto conn2 = dmq::databus::DataBus::Subscribe<int>("Temperature",
    dmq::MakeDelegate(&myObj, &MyClass::OnTempChange), &workerThread);
```

### Publishing to a Topic

```cpp
dmq::databus::DataBus::Publish<int>("Temperature", 25);
```

---

## Multi-Process Quickstart — `NetworkNode`

`dmq::databus::NetworkNode<Transport>` is a ready-made multi-peer network layer.
It handles transport setup, Participant creation, reliability stacking, and the
receive-loop thread. A new user writes only a `SetupNetwork()` function.

### Minimal two-node example

**`shared/Topics.h`** — shared between all nodes:
```cpp
#include "delegate-mq/DelegateMQ.h"
#include "messages/TemperatureMsg.h"
#include "messages/AlarmMsg.h"

namespace myapp {
    // Remote IDs — unique per message type, consistent across nodes
    static constexpr dmq::DelegateRemoteId RID_TEMPERATURE = 1;
    static constexpr dmq::DelegateRemoteId RID_ALARM       = 2;

    namespace topics {
        static constexpr const char* TEMPERATURE = "sensor/temperature";
        static constexpr const char* ALARM       = "sys/alarm";
    }

    // Serializer instances (defined in one .cpp, extern everywhere else)
    extern dmq::serialization::serializer::Serializer<void(TemperatureMsg)> serTemp;
    extern dmq::serialization::serializer::Serializer<void(AlarmMsg)>       serAlarm;
}
```

**`node_a/System.cpp`** — the sensor node (publishes temperature, receives alarms):
```cpp
#include "delegate-mq/extras/databus/NetworkNode.h"
#include "delegate-mq/port/transport/win32-udp/Win32UdpTransport.h"  // or LinuxUdpTransport
#include "Topics.h"

using Network = dmq::databus::NetworkNode<dmq::transport::Win32UdpTransport>;
static Network g_net;

void SetupNetwork() {
    g_net.Start("SensorNode", /*listenPort=*/6000);

    g_net.Receive<AlarmMsg>(myapp::topics::ALARM, myapp::RID_ALARM, myapp::serAlarm);

    g_net.AddPeer("DisplayNode", "127.0.0.1", /*udpPort=*/6001);

    g_net.Send<TemperatureMsg>(myapp::topics::TEMPERATURE, myapp::RID_TEMPERATURE,
                               myapp::serTemp);
}

// From here: DataBus::Publish<TemperatureMsg>(topics::TEMPERATURE, reading) routes
// automatically over the network to DisplayNode.
```

**`node_b/System.cpp`** — the display node (receives temperature, publishes alarms):
```cpp
void SetupNetwork() {
    g_net.Start("DisplayNode", /*listenPort=*/6001);

    g_net.Receive<TemperatureMsg>(myapp::topics::TEMPERATURE, myapp::RID_TEMPERATURE,
                                  myapp::serTemp);

    g_net.AddPeer("SensorNode", "127.0.0.1", /*udpPort=*/6000);

    g_net.Send<AlarmMsg>(myapp::topics::ALARM, myapp::RID_ALARM, myapp::serAlarm,
                         dmq::databus::Reliability::RELIABLE);  // ACK + retry
}
```

### Key points

- **Order-independent**: `Receive()` and `Send()` may be called before or after `Start()` / `AddPeer()`. Registrations are stored and applied retroactively.
- **Per-peer topics**: `Send<T>(topic, id, ser, rel, {"GUI", "Logger"})` sends a topic to the named peers only (added before or after; `Start()` warns about a name that isn't a peer by then). Without the list a topic goes to every peer, and a peer that doesn't `Receive()` it reports each frame as `ERR_NO_DISPATCHER`.
- **Reliability tiers**: `Reliability::UNRELIABLE` (default) sends raw UDP; `Reliability::RELIABLE` adds ACK + automatic retry via `RetryMonitor`.
- **Transport-agnostic**: Pass any `ITransport`-derived type as the template argument — `Win32UdpTransport`, `LinuxUdpTransport`, `ZephyrUdpTransport`, etc.
- **Local delivery by default**: a topic registered with `Receive()` reaches this node's subscribers only. Pass `Delivery::RELAY` (`Receive<T>(topic, id, ser, Delivery::RELAY)`) on a gateway node to also forward it out every other link that `Send()`s it. See [Relay Nodes](../../../../docs/DATABUS.md#relay-nodes).
- **Fixed allocation**: `MaxPeers` and `MaxTopics` template parameters control pre-allocated capacity. No heap for transport objects (`RemoteNode` members are by-value in `std::array`).
- **Participant budget**: each peer registers two participants with the DataBus (reliable and unreliable), and every link in the process draws from the same `dmq::MAX_PARTICIPANTS` (`DMQ_MAX_PARTICIPANTS`, default 8). The defaults already meet: 4 peers × 2 = 8. A process with more links needs a larger `DMQ_MAX_PARTICIPANTS`; going over reports `ERR_CAPACITY_EXCEEDED` and calls `FaultHandler`.
- **`Participant` allocation**: Uses `xmake_shared` — fixed-block allocator on embedded targets.
- **Error & status signals**: `OnDeliveryFailed(peerName, remoteId, seqNum)` fires once when a RELIABLE message exhausts its retry budget; `OnPeerSendStatus(peerName, remoteId, seqNum, status)` fires on every per-attempt outcome (SUCCESS or TIMEOUT) leading up to that, so an app can tell "still retrying" apart from "permanently abandoned"; `OnPeerCapExceeded`/`OnPeerPendingExceeded(peerName, count)` are backpressure health signals; `OnDuplicateDropped(remoteId, seqNum, nodeId)` fires when a frame whose sequence number was already seen from that sender (node ID) for that remote ID is filtered on receive. Inbound receive-participant errors are forwarded into `DataBus::SubscribeError` automatically, and DataBus, reliability, and service errors also reach `dmq::SetErrorHandler()` if registered — see [Error & Status Reporting](../../../../docs/DATABUS.md#error--status-reporting) in the full DataBus doc for the complete picture (including `DelegateError` codes) and usage examples.

### Template parameters

```cpp
template <typename Transport,
          size_t MaxPeers  = dmq::NETWORK_NODE_MAX_PEERS,   // maximum remote peers
          size_t MaxTopics = dmq::NETWORK_NODE_MAX_TOPICS>  // maximum Send() or Receive() calls each
class NetworkNode;
```

`dmq::NETWORK_NODE_MAX_PEERS` (default 4) and `dmq::NETWORK_NODE_MAX_TOPICS` (default 16) come from `DMQ_NETWORK_NODE_MAX_PEERS` / `DMQ_NETWORK_NODE_MAX_TOPICS` in `DelegateMQConfig_Default.h` — override there to change the default for all instantiations, or pass explicit template arguments to override per-instantiation (e.g. `NetworkNode<Transport, 2, 8>`).

---

For the range of network topologies `NetworkNode` supports (star, mesh, broadcast/multicast, heterogeneous-transport gateways, broker-mediated, etc.), see [Topologies](../../../../docs/DATABUS.md#topologies) in the full DataBus doc.

---

## Point-to-Point Full-Duplex Links — `LinkNode`

For single-peer full-duplex transports that implement `SetTransportMonitor()` and `Close()` — UART (`SerialTransport`, `Stm32UartTransport`), shared memory (`ShmRingTransport`, `Win32ShmTransport`, `LinuxShmTransport`), or RPMsg (`OpenAmpRpmsgTransport`, `LinuxRpmsgTransport`) — include `extras/databus/LinkNode.h` and instantiate `dmq::databus::LinkNode<Transport>`:

```cpp
#include "delegate-mq/extras/databus/LinkNode.h"
#include "delegate-mq/port/transport/serial/SerialTransport.h"

dmq::databus::LinkNode<dmq::transport::SerialTransport> link("Mcu1"); // threads "Mcu1Tx" / "Mcu1Rx"
link.GetTransport().Create("COM3", 115200);
link.Send<AlarmMsg>(myapp::topics::ALARM, myapp::RID_ALARM, myapp::serAlarm,
                    dmq::databus::Reliability::RELIABLE);
link.Receive<TemperatureMsg>(myapp::topics::TEMPERATURE, myapp::RID_TEMPERATURE, myapp::serTemp);
link.Start("SensorNode", decltype(link)::RecvMode::INTERNAL_THREAD);
```

- **API parity with `NetworkNode`**: identical `Send<T>()`, `Receive<T>()` (`Delivery::LOCAL` / `RELAY`), `Services()`, and status signals (`OnDeliveryFailed`, `OnPeerSendStatus`, `OnPeerCapExceeded`, `OnPeerPendingExceeded`, `OnDuplicateDropped`), plus `OnSendDropped` when the `FullPolicy::DROP` send queue overflows.
- **Three receive modes**: `RecvMode::INTERNAL_BLOCKING` runs `Poll()` on its own receive thread, which sleeps in the transport's `Receive()` until data arrives (event-driven, the choice on an RTOS for transports like `Stm32UartTransport` or `ShmRingTransport`; the transport needs a finite receive timeout, since `Stop()` waits for the current `Receive()`); `RecvMode::INTERNAL_THREAD` drives `Poll()` from an internal timer-triggered thread (`GetRecvThread()`), for transports whose `Receive()` returns at once; `RecvMode::EXTERNAL_POLL` lets an application task call `Poll()` directly (`Stop()` waits for a `Poll()` in progress to return). `Poll()` returns the number of frames processed (`>= 0`; `0` = idle), or `-1` when the link is not running (before `Start()` or after `Stop()`). An `EXTERNAL_POLL` loop should check for `< 0` (or `IsRunning()`) instead of spinning: sleep and retry if the link will be restarted, or exit and restart the polling task along with the next `Start()`.
- **RTOS thread tuning & naming**: pass an optional name prefix to the constructor (`LinkNode("Mcu1")`) so multiple links have distinct names in `ThreadMonitor` / `dmq-thread`, and configure `GetSendThread()` / `GetRecvThread()` (priority, static stack, core affinity) before `Start()`. Default monitor and poll intervals are configurable via `DMQ_LINK_NODE_MONITOR_PERIOD_MS` (100 ms) / `DMQ_LINK_NODE_RECV_POLL_PERIOD_MS` (5 ms) or per `Start()` call.
- **Restart / reconnect**: after `Stop()`, re-open `GetTransport().Create(...)` and call `Start()` again — all `Send()`/`Receive()` topics and `Services()` registrations are preserved and re-applied automatically.

---

## Internal Mechanics

The `dmq::databus::DataBus` uses DelegateMQ's `dmq::Signal` internally, one per topic. When you `Publish`, the bus identifies all local and remote subscribers for that topic and invokes them. Remote subscribers are handled via `dmq::IDispatcher` and `dmq::transport::ITransport` layers, making the network boundary transparent to the application logic.
