# Code Size: DelegateMQ vs. Hand-Coded

The same small application written twice, once with DelegateMQ and once by hand with the standard library and sockets, so the code each needs can be counted rather than estimated. Both versions pass the same test.

## What Both Versions Do

1. **Threads:** the main thread makes three asynchronous calls to a `Controller` on a worker thread: `SetSpeed(int)`, `SetMode(std::string, int)` and `Calibrate(float, float)`. The arguments are copied.
2. **Network:** a sender process sends the same three commands to a receiver process over UDP. Each one is acknowledged; an unacknowledged one is retried every second, up to three times; a retry of a command already delivered is dropped; the receiver runs each command on its worker thread.
3. **Failure:** after the receiver exits, a fourth command is reported to the sender's application as undeliverable once its retries run out.

`run.py` runs both versions with loss injected: the sender's first data frame and the receiver's first ACK are dropped, so the retry and the duplicate filter both have to work. A version passes when both of its processes check their results and exit 0.

## Result

Lines of code, without blank lines or comments, counted by `run.py`:

| DelegateMQ | Lines | Hand-coded | Lines |
|---|---|---|---|
| | | `Worker.h`: a thread with a call queue | 51 |
| `Messages.h`: the three commands, their serialization and topics | 49 | `Protocol.h`: frame format, byte-order-safe encoding, the three commands with encode and decode | 131 |
| | | `ReliableSender.h`: sequence numbers, pending table, ACK handling, retries, failure report | 114 |
| | | `ReliableReceiver.h`: receive loop, ACKs, duplicate filter | 67 |
| `SenderApp.h` | 81 | `SenderApp.h` | 37 |
| `ReceiverApp.h` | 55 | `ReceiverApp.h`: including the message-type dispatch | 41 |
| **Total** | **185** | **Total** | **441** |

**The hand-coded version is 2.4 times the size.**

Not counted, for either version: `common/Controller.h` (the application object both call), `common/Harness.h` and the `*_main.cpp` files (the test), `dmq/TestTransport.h` (loss injection), and `hand/UdpSocket.h` (the Windows/Linux socket layer; a single-platform project needs less of it, so leaving it out favors the hand-coded version).

## Reading the Numbers

- **The gap is infrastructure, written once.** About 300 of the hand-coded lines are a thread queue, a reliable sender, a reliable receiver and an encoder: code an application writes once and then maintains. Per message the two are closer: a fourth command costs about 18 lines with DelegateMQ (a message struct with its serialization, its topic, `Send`/`Receive`/`Subscribe`) and about 21 by hand (a struct, encode and decode, a dispatch case). So with many more messages and nothing else added, the ratio falls.
- **Each feature added widens it again.** The hand-coded version stops at what the test checks. DelegateMQ also has, at no extra application code here: several peers per node, heartbeats that detect a silent peer, a report for every malformed frame or failed socket call, per-attempt send status, the `dmq-spy`/`dmq-monitor` tools, and the same code on an MCU without the heap. Each of those is more hand-written code.
- **On the desktop the thread part is close.** With `std::function` and lambdas, a hand-written call queue is 51 lines and each call is one line, as with DelegateMQ. On an MCU without the heap, where `std::function` and `std::deque` aren't available, the hand-written queue is a different and larger piece of code; DelegateMQ's calls stay the same.
- **The DelegateMQ side pays its own overhead,** counted here: the serializer and connection members, thread start and stop, and the loop that drives the library's timers (`Timer::ProcessTimers()`), which `NetworkNode` runs on.

## Build and Run

```
cmake -B build
cmake --build build --config Release
python run.py build
```

Windows (MSVC) or Linux (GCC, Clang). `run.py` prints each process's output, `PASSED` or `FAILED` for each version, then the line counts.
