# transport/tcp-mcu: lwIP TCP on an ESP32-S3, driven from a PC

`ArmLwipTcpTransport` on an **ESP32-S3-DevKitC-1** over Wi-Fi (ESP-IDF's network stack is lwIP), tested from a PC with the desktop TCP transport: `Win32TcpTransport` on Windows, `LinuxTcpTransport` on Linux. All of them use the same wire format (`[10-byte DmqHeader][payload]`), so an MCU and a PC talk TCP directly, with `LinkNode` on both ends.

| Folder | Holds |
| :--- | :--- |
| `TcpMcuProtocol.h` | Ports, frame ids, DataBus topics and the service id both sides use |
| `esp32s3/` | The firmware: an ESP-IDF project PlatformIO builds. It reuses the sensor node's `Wifi.cpp` |
| `host/` | The PC test driver (CMake, Windows or Linux) |
| `run.py` | Builds both, flashes the board, waits for its address on the console, runs the host |

## What the board runs

- **Raw `ArmLwipTcpTransport` SERVER on port 9300:** echoes every `ID_ECHO` frame, answers `ID_STATUS` with its connected client count, and on `ID_CONNECT_BACK` opens a CLIENT-mode `ArmLwipTcpTransport` to the PC (port 9302) and echoes there until `ID_BYE`.
- **`LinkNode<ArmLwipTcpTransport>` SERVER on port 9301:** receives `pc/value`, publishes `mcu/value` (the value + 1000) back RELIABLE, and serves service 501 (`x * 5 + 2`) through `ServiceLink`.
- A `TCPMCU STATS` line every 5 s: clients, frames, echoes, link values and requests, delivery failures, free heap.

## What the host tests

1. Echo of 15 payload sizes from 0 to 1526 bytes (the most a 1536-byte `DMQ_TCP_BUFFER_SIZE` frame holds), each ACKed exactly once by the board's transport.
2. A burst of 64 frames sent back to back, all echoed in order and intact, then 100 timed round trips of 1000 bytes.
3. An oversized frame (1736 bytes): the board drops that connection, logs why, and keeps serving.
4. Multi-client SERVER: `DMQ_TCP_MAX_CLIENTS` (4) clients, the fifth refused, replies broadcast to all of them, ACKs only to the sender, slots freed when clients close.
5. Ten connect / echo / close cycles.
6. The board as a CLIENT: it connects back to the PC and echoes 20 frames sent by the PC's server.
7. `LinkNode` on both ends: 50 RELIABLE DataBus values each way, in order, and 20 `ServiceLink` requests, with no delivery failures.
8. Link supervision: heartbeats on both ends (500 ms, 2 s timeout). The host drops its connection under the running `LinkNode`: `OnLinkStateChanged` reports it down, `SetReconnect()` reconnects on its own (about 2.1 s), and requests flow again. The board prints `TCPMCU LINK up` / `TCPMCU LINK down`.

## Run it

Set the Wi-Fi network once. The SSID and password go in `esp32s3/sdkconfig.esp32s3`, which git ignores:

```bash
cd example/sample-projects/transport/tcp-mcu/esp32s3
pio run -t menuconfig            # "tcp-mcu" menu
```

Then, with the board's two USB ports connected:

```bash
cd example/sample-projects/transport/tcp-mcu
python run.py                    # build, flash, reset, run the host
python run.py --no-flash         # reset and run again
python run.py --board-ip <ip>    # the board is already up; just run the host
```

`run.py` passes when the host prints `TCP-MCU HOST: ALL TESTS PASSED` and the board's console shows no panic. If the "UART" port won't open (a wedged CH343 driver reports "Incorrect function" on Windows), it reads the console through the chip's own USB port instead.

From Linux, build the host and point it at the board:

```bash
cmake -S host -B host/build && cmake --build host/build
./host/build/tcp_mcu_host <board-ip>
```

Test 6 needs the board to reach the PC on TCP port 9302. If a firewall blocks it, pass `--no-connect-back`.

## Results

Verified on an ESP32-S3-DevKitC-1 N8R8 (ESP-IDF 5.4.1) over 2.4 GHz Wi-Fi, from Windows 11 (`Win32TcpTransport`) and Ubuntu 24.04 (`LinuxTcpTransport`): all eight tests pass (test 8, link supervision, added later and run three times in a row), the first seven five runs in a row from Windows. 1000-byte round trips average 9-27 ms (max about 90 ms) over Wi-Fi; a `ServiceLink` request averages about 10-13 ms. The firmware is 352 KB of flash, 33 KB of static RAM.

## What this sample found

**A busy link was reported silent.** `LinkNode`'s first heartbeat build compared frame times as unsigned 32-bit values. The receive thread could stamp a frame just after the monitor read the clock, so the age came out negative, wrapped to about 49 days, and the link went down mid-traffic, followed by a needless reconnect. The unit tests' in-memory link rarely hit it; real traffic did. Ages are now signed, and after a successful reopen the next attempt waits a heartbeat timeout, so a new connection gets the time to hear the peer.

**A Wi-Fi pause in the middle of a frame dropped the connection.** The MCU TCP transports read the rest of a frame with the same timeout `Receive()` uses to wait for one to start (`DMQ_TCP_RECV_TIMEOUT_MS`, 100 ms). Over Wi-Fi a stream can stall longer than that between segments (retransmits, block-ack sessions), and since TCP has no resync point after a partial frame, the transport closed the link. The burst test failed in about half the runs, at a different frame each time. With the bound forced back to 100 ms the board logged it directly: `frame stalled (114 of 861 bytes in 100 ms), dropping connection`.

The fix, in all three MCU TCP transports (`ArmLwipTcpTransport`, `ZephyrTcpTransport`, `NetXTcpTransport`): a started frame now has `DMQ_TCP_FRAME_TIMEOUT_MS` (default 2000) to finish, read in 10 ms slices so `Close()` still wakes a blocked `Receive()` promptly. A dropped connection now logs why: a stalled frame, a bad header, a frame too large for `DMQ_TCP_BUFFER_SIZE`, or a socket error.

The desktop transports have the same coupling: `Win32TcpTransport` and `LinuxTcpTransport` poll for 1 ms, so `SetRecvTimeout()` only sets how long a started frame may stall. Their 2 s default is safe. Setting it low (the host first used 50 ms) drops the link the same way, so the host keeps the default.
