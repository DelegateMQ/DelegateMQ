# RPC Layer

This directory contains **DelegateMQ**'s point-to-point RPC pattern: synchronous or fire-and-forget calls to a specific remote endpoint, as opposed to the topic-based publish/subscribe pattern in [`extras/databus`](../databus/README.md).

## RemoteDispatcher vs. DataBus — Remote Function Invoke vs. Data Distribution

DelegateMQ has two distinct patterns for talking across threads/processes/machines. Picking the wrong one for the job shows up as awkward code, not a compile error, so it's worth knowing which is which before starting:

| | **RemoteDispatcher** (this directory) | **DataBus** ([`extras/databus`](../databus/README.md)) |
|---|---|---|
| Pattern | Point-to-point RPC (remote function invoke) | Publish/subscribe (data distribution) |
| Addressing | Remote ID → one specific registered endpoint | Topic string, many-to-many |
| Who receives | Exactly one endpoint per remote ID | Any number of subscribers (0, 1, or many) — the publisher doesn't know or care who |
| Call semantics | `RemoteInvokeWait()` blocks the caller until the remote ACKs or times out, returning success/failure directly — plus a fire-and-forget mode too | `Publish()` is always fire-and-forget from the caller's side; delivery outcome (if any) arrives later via `NetworkNode` signals (`OnPeerSendStatus`, `OnDeliveryFailed`) |
| How you use it | Compose: hold a `dmq::rpc::RemoteDispatcher` as a member (`NetworkMgr`), connect to its `OnError`/`OnStatus`/`OnDeliveryFailed` Signals — no subclassing required | Compose: hold an `ITransport&` (`Participant`), or instantiate `NetworkNode<Transport>` — no subclassing required |
| Reliability opt-in | Per-connection — the owning class decides once whether to wrap its transport in `ReliableTransport` | Per-message — pass `Reliability::RELIABLE` or `UNRELIABLE` to `Send()` |
| Multi-peer topology | One connection per `RemoteDispatcher` instance; the app manages multiple peers itself if it needs more than one | Built in — `NetworkNode` manages any number of peers |
| Typical use | Commands, remote function calls, request/response where the caller needs to know the call landed | Sensor data, telemetry, status broadcasts, state that should reach whoever's currently interested |

**Rule of thumb:** if you're asking "did that specific call succeed?" reach for RemoteDispatcher. If you're asking "who needs to know this happened?" reach for DataBus.

**A call that returns a value** (read a parameter, a command confirmed with a result): `RemoteInvokeWait()` only confirms the message arrived. DataBus's request/reply, `ServiceLink` ([`extras/databus/ServiceLink.h`](../databus/ServiceLink.h), `NetworkNode::Services()`), returns the peer handler's reply or a status, on the same link as the DataBus topics. It's there rather than here because DataBus and `RemoteDispatcher` each own a link's receive loop, and the applications that need it already run DataBus.

## Overview

`dmq::rpc::RemoteDispatcher` is designed to be held as a member (composition, not inheritance — matching `extras/databus`'s `Participant`/`NetworkNode` shape), and it owns the network thread and reliability plumbing ([`TransportMonitor`](../util/TransportMonitor.h), shared with `extras/databus`, not duplicated here) but never constructs or knows the concrete transport type. The owning, application-specific manager owns its own transport (e.g. `Win32UdpTransport`, `ZeroMqTransport`), optionally wraps it in [`ReliableTransport`](../util/ReliableTransport.h)+[`RetryMonitor`](../util/RetryMonitor.h) for ACK/retry reliability, and hands the result to `Attach()`. `RemoteDispatcher` only ever sees `dmq::transport::ITransport`, so it works with any transport that implements it — not a fixed list — and carries no per-transport branching itself.

```cpp
class NetworkMgr
{
public:
    NetworkMgr() {
        // ITransport has no Close(); SetCloseHandler() supplies the callback
        // that closes whatever concrete transport(s) this class owns. Called
        // by m_dispatcher.Stop() before the receive thread is joined.
        m_dispatcher.SetCloseHandler(MakeDelegate(this, &NetworkMgr::CloseTransports));
    }

    // Stop the dispatcher while everything it uses still exists (see below)
    ~NetworkMgr() { m_dispatcher.Stop(); }

    int Create() {
        // Construct and open the concrete transport, then hand it up. Wrap in
        // ReliableTransport first if this transport needs ACK/retry reliability.
        // Attach() creates the network thread.
        m_transport.Create(...);
        m_dispatcher.Attach(m_transport, m_transport);

        m_alarmChannel.emplace(m_dispatcher.GetSendTransport(), m_alarmSer);
        m_alarmChannel->Bind(this, &NetworkMgr::OnAlarm, ALARM_MSG_ID);
        // The channel overload also routes the channel's errors to OnError
        m_dispatcher.RegisterEndpoint(ALARM_MSG_ID, *m_alarmChannel);
        m_dispatcher.Start();   // creates the receive thread
        return 0;
    }

    // Fire-and-forget
    void SendAlarm(AlarmMsg& msg) { (*m_alarmChannel)(msg); }

    // Blocking: waits for ACK or timeout, returns success/failure
    bool SendCommandWait(CommandMsg& msg) {
        return m_dispatcher.RemoteInvokeWait(*m_commandChannel, msg);
    }

private:
    void CloseTransports() { m_transport.Close(); }
    void OnAlarm(AlarmMsg& msg) { /* handle incoming alarm */ }

    // Composed, not inherited. Declared first, so destroyed last: the
    // destructor above stops it before the channels and transport go.
    dmq::rpc::RemoteDispatcher m_dispatcher;
    dmq::transport::SomeTransport m_transport;
    dmq::serialization::serializer::Serializer<void(AlarmMsg&)> m_alarmSer;
    std::optional<dmq::RemoteChannel<void(AlarmMsg&)>> m_alarmChannel;
    std::optional<dmq::RemoteChannel<void(CommandMsg&)>> m_commandChannel;
};
```

## Key Components

* **`dmq::rpc::RemoteDispatcher.h`**: Manages the internal network thread and marshals calls onto it automatically. `RemoteInvokeWait()` blocks the caller until the message's final outcome — the one capability `DataBus::Publish()` (inherently async/fire-and-forget) doesn't provide. `true` means the remote ACKed it. With a RetryMonitor attached (`AttachRetryMonitor()`), a timeout means a retry follows, so the call waits through the retries and `false` means they ran out; without one, the first timeout returns `false`. The wait is bounded by `GetInvokeWaitLimit()` (9.4 s with the defaults); `RemoteInvokeWaitFor(channel, timeout, args...)` sets a shorter limit, in which case `false` can also mean "not ACKed yet" while retries continue.
  * `Attach(sendTransport, recvTransport)` — call once (typically from the owning class's `Create()`, after its own transport member exists) to hand `RemoteDispatcher` the `ITransport&` it sends/receives through.
  * `AttachRetryMonitor(retryMonitor)` — call once, after `Attach()`, when the owning class layered `RetryMonitor`/`ReliableTransport` on top of its transport (required then). Skip it for a self-reliable transport (e.g. ZeroMQ) that has no `RetryMonitor`: `RemoteInvokeWait()` then registers its own send with the `TransportMonitor`, so the peer's ACK still completes it.
  * `SetCloseHandler(handler)` — supply a delegate that closes the concrete transport(s) the owning class owns; `ITransport` itself has no `Close()`. Called by `Stop()` before the receive thread is joined. Optional: if never set, this is a no-op.
  * `GetThread()` / `GetTransportMonitor()` / `GetSendTransport()` — public accessors an owning class needs to marshal calls onto the network thread, wire a transport's `TransportMonitor`, and construct `RemoteChannel`s against the send transport. `GetSendTransport()` returns a thin wrapper that forwards to the attached send transport; build channels on it, not on the raw transport, or `RemoteInvokeWait()` without a `RetryMonitor` can't see the ACK. `GetRecvThread()` is the receive thread.
  * `RegisterEndpoint(id, channel)` / `UnregisterEndpoint(id)` — route received messages with that id to the channel, and stop it (after `UnregisterEndpoint()` returns the channel can be destroyed). A null endpoint, a reserved id (0, 65535) or an id already registered faults. A message for an id with no endpoint is reported as `ERR_NO_DISPATCHER`. Registered with the raw `RegisterEndpoint(id, IRemoteInvoker*)` overload, an endpoint needs its own error handler: with none, a malformed message raises `std::runtime_error` on the network thread (desktop builds) and ends the program.

### Lifecycle and threads

- **Order:** construct, `Attach()` (creates the network thread), register endpoints, `Start()` (creates the receive thread), ..., `Stop()`. Single use: `Start()` after `Stop()` faults. A thread that can't be created faults.
- **MCU stacks:** `GetThread().SetStackMem(...)` before `Attach()`, `GetRecvThread().SetStackMem(...)` before `Start()` (see `boards/stm32-freertos`'s `NetworkMgr`).
- **Network thread:** runs received messages' handlers, `RemoteInvokeWait()`'s sends, ACK timeouts and whatever the application marshals to `GetThread()`. Its queue holds `DMQ_REMOTE_DISPATCHER_QUEUE_SIZE` (25) calls; a full queue faults. The receive thread waits up to `DMQ_REMOTE_DISPATCHER_RECV_TIMEOUT_MS` (1 s) for each received message's handler to finish there; a message still waiting after that is lost and reported (`ERR_DISPATCH`).
- **Duplicates:** a retry of a message already delivered (its ACK was lost) is dropped, as DataBus's `Participant` does: per (sender node ID, remote id), for ids with an endpoint, with `dmq::util::DuplicateFilter`. Each drop fires `OnDuplicateDropped(id, seq, nodeId)` on the network thread and counts in `DuplicatesDropped()`. `SetSeqHistoryExpiry()` sets the window (default `DMQ_SEQ_HISTORY_EXPIRY_MS`; zero turns filtering off). A sender that restarts and numbers from the start again has its first messages dropped for up to one window. Give every sender a unique node ID (`DMQ_NODE_ID`, 1-255): senders left at 0 share one history per remote id, and each numbers from 0, so with two or more clients calling the same id one's real messages can be dropped as the other's retries (the first such drop logs a warning). A full history table (`DMQ_SEQ_HISTORY_MAX_KEYS`) that drops a live history reports `ERR_CAPACITY_EXCEEDED`.
- **Receive thread:** blocks in `Receive()`. A failing `Receive()` is reported once per run of failures, and retried every `DMQ_REMOTE_DISPATCHER_RECV_RETRY_MS` (100 ms).
- **Signals:** `OnError` fires on the thread that hit the error, never with `SUCCESS`. `OnStatus` fires `SUCCESS` on the thread that receives the ACK (the receive thread) and `TIMEOUT` on the network thread; `OnDeliveryFailed` on the network thread. A handler must not block. Error handlers run with no library lock held, so one may send again, but not in a loop on an error that repeats.
- **`RemoteInvokeWait()`** returns `false` for a send that fails (reported, never thrown, also with no error handler). On the network or receive thread it sends without waiting for the ACK and returns the send's result.
- **Stop:** `Stop()` sends what's queued on the network thread (up to `DMQ_STOP_FLUSH_TIMEOUT`, 2 s), calls the close handler, joins the receive thread and ends the network thread (what is still queued runs first, as failed sends or no-ops), so nothing runs on either thread once it returns. Call it from another thread than the dispatcher's own (it faults there), and before the transports, channels and handler targets are destroyed: in the owning class's destructor, as above. The destructor calls `Stop()` too, but members declared after the dispatcher are gone by then.
* **`extras/dispatcher/RemoteChannel.h`**: The recommended way to configure a remote endpoint — aggregates the dispatcher, stream, serializer, and delegate binding for one message signature into a single object. `Bind()` registers the receive-side handler; `GetEndpoint()` returns the `IRemoteInvoker*` to pass to `RegisterEndpoint()`. See [`extras/dispatcher/README.md`](../dispatcher/README.md).

## Transport Support

Any transport implementing `dmq::transport::ITransport` works — `RemoteDispatcher` never constructs or names a concrete transport type itself, so there's no per-transport list to extend. This is also what `extras/databus`'s `Participant` already does generically; `RemoteDispatcher` now follows the same shape rather than the old `NetworkEngine`'s fixed `#if`/`#elif` chain over five transports.
