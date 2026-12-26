# Dispatcher Layer

This directory contains the dispatch logic for **DelegateMQ**, serving as the critical bridge between the high-level serialization layer and the low-level physical transport.

## Overview

The `dmq::Dispatcher` is responsible for taking the serialized payload (function arguments) and preparing it for transmission over the network or IPC link. It decouples the "what" (serialized data) from the "how" (transport mechanism).

## Key Components

* **`Dispatcher.h`**: The concrete implementation of the `dmq::IDispatcher` interface.
* **`RemoteChannel.h`**: An aggregator that owns a `dmq::Dispatcher`, a `dmq::ByteWriter` (serialization buffer), and borrows an `dmq::ISerializer` for a single function signature. Use `dmq::RemoteChannel` to configure a remote endpoint (it owns a `dmq::DelegateFunctionRemote`) without manually wiring each component.

### Responsibilities

#### dmq::Dispatcher
1. **Protocol Framing**: It constructs the `dmq::transport::DmqHeader` for every message, assigning the correct **Remote ID** and generating a monotonic **Sequence Number**.
2. **Buffer Reset**: After the transport sends the bytes, it empties the `dmq::ByteWriter` for the next message (keeping its capacity).
3. **Transport Handoff**: It forwards the framed message (Header + Payload) to the registered `dmq::transport::ITransport` instance for physical transmission.

#### dmq::RemoteChannel
`dmq::RemoteChannel<Sig>` owns a `dmq::DelegateFunctionRemote` internally and handles all wiring automatically. Call `Bind()` once to configure the channel (for receiving), or pass the ID to the constructor (for sending), then invoke it with `operator()`.

```cpp
// Create one channel per message signature
dmq::RemoteChannel<void(AlarmMsg&, AlarmNote&)> alarmChannel(transport, alarmSerializer);

// Bind a member function and remote ID — channel owns the delegate internally
alarmChannel.Bind(this, &MyClass::ForwardAlarm, ALARM_MSG_ID);

// Register the receive endpoint with the dmq::rpc::RemoteDispatcher. This
// overload also routes the channel's errors to dispatcher.OnError, replacing
// any handler set before it
dispatcher.RegisterEndpoint(ALARM_MSG_ID, alarmChannel);

// Optionally, a per-channel error handler instead (after RegisterEndpoint())
alarmChannel.SetErrorHandler(dmq::MakeDelegate(this, &MyClass::OnError));

// Invoke (fire-and-forget)
AlarmMsg msg; AlarmNote note;
alarmChannel(msg, note);

// Or invoke with blocking wait
bool ok = dispatcher.RemoteInvokeWait(alarmChannel, msg, note);
```

Key accessors:
- `Bind(obj, func, id)` — binds a member function and configures all internal plumbing.
- `operator()(args...)` — invokes (sends) the remote message.
- `GetEndpoint()` — returns `dmq::IRemoteInvoker*` for `RemoteDispatcher::RegisterEndpoint()`.
- `GetError()` / `GetRemoteId()` — the last error raised on the channel (read-and-reset: a success doesn't clear it), and the remote ID.
- `SetErrorHandler(delegate)` — register an error notification callback. It runs on the sending thread (or the thread that handles a received message), with no lock held.

Sending is thread-safe. `Bind()`, `SetErrorHandler()` and `SetRemoteId()` are for setup, before the channel is used from other threads. `Bind()` with a null object or function faults.

`MakeDelegate(func, id, channel)` makes another remote delegate that shares the channel's dispatcher, buffer and serializer (and its send lock).
