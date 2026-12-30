# Transports (DelegateMQ Abstraction Layer)

This directory contains the transport part of the **DelegateMQ Abstraction Layer**: the `ITransport` implementations that enable remote function invocation across various physical media and protocols.

## Core Interfaces

* **`dmq::transport::ITransport`**: The abstract base class that all transport implementations must inherit from. Defines the `Send()` and `Receive()` contract.
* **`dmq::transport::DmqHeader`**: Defines the protocol header structure (Marker, ID, Sequence Number, Length) used for framing messages.
* **`dmq::transport::ITransportMonitor`**: Interface for reliability monitoring (ACKs, timeouts, and retries).
* **`common/TransportAck.h`**: The ACK step a transport runs after receiving a message: a received ACK clears its entry in the `ITransportMonitor`, any other message is ACKed back whenever a send path exists. A new transport calls `AckReceived(header, monitor, sendTransport)`, or `HandleAck()` and `EncodeAck()` if it writes the ACK to the peer itself.

## Decision Matrix

Use this side-by-side comparison when weighing transport tradeoffs (for a quick scenario-first picker, see [CHOOSING.md](../../../../docs/CHOOSING.md#transport)):

| Transport | Targets | Native Order / Reliable | Topology | Reconnect / Start Order | Default Max Payload | Fits DMQ Node | Deps & Hidden Threads |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **UDP** (`Win32`/`Linux`/`lwIP`/`NetX`/`Zephyr`) | Desktop + MCU | No / No *(opt-in `ReliableTransport`)* | 1:1, 1:N, N:N, Multicast | Stateless | Desktop: `DMQ_MAX_MESSAGE_SIZE`, up to 65507 B per datagram; MCU: `DMQ_UDP_BUFFER_SIZE` | `NetworkNode`, `Participant` | None / None |
| **TCP** (`Win32`/`Linux`/`lwIP`/`NetX`/`Zephyr`) | Desktop + MCU | Yes / Yes *(HOL blocking)* | 1:1 *(Win32/Linux/lwIP/Zephyr SERVER: up to `DMQ_TCP_MAX_CLIENTS` peers, `Send()` broadcasts)* | Manual | `DMQ_TCP_BUFFER_SIZE` *(desktop: `DMQ_MAX_MESSAGE_SIZE`; MCU: 1536 B incl. header)* | `LinkNode`, `Participant` | None / None |
| **ZeroMQ** (`PAIR` / `PUB`-`SUB`) | Desktop | Yes / Yes *(HOL blocking)* | 1:1, 1:N *(opt-in `filterById`)* | Automatic | `DMQ_MAX_MESSAGE_SIZE` | `LinkNode` (`PAIR`), `Participant` | `libzmq` / ZMQ I/O thread |
| **NNG** | Desktop | Yes / Yes *(HOL blocking)* | 1:1, 1:N | Automatic | `DMQ_MAX_MESSAGE_SIZE` | `LinkNode`, `Participant` | `nng` / NNG threads |
| **MQTT** | Desktop *(MCU via broker)* | Yes / Broker QoS | N:N via broker | Broker-managed | `DMQ_MAX_MESSAGE_SIZE` | `Participant` | `paho-mqtt` / Client thread |
| **Named Pipe / UDS** (`Win32Pipe` / `LinuxUds`) | Same host (IPC) | Yes / Yes *(pipe)* or Local dgram *(UDS)* | 1:1 | Pipe: manual; UDS: stateless | `DMQ_MAX_MESSAGE_SIZE` | `Participant`, `RemoteDispatcher` | None / None |
| **Shared Memory** (`ShmRing` / `Win32Shm` / `LinuxShm`) | Same host IPC / Dual-core MCU | Yes / No-drop unless full | 1:1 | Stateless | Configurable (`DMQ_SHM_MAX_PAYLOAD`) | `LinkNode`, `Participant` | None / None |
| **RPMsg** (`OpenAmpRpmsg` / `LinuxRpmsg`) | Linux ⇄ MCU AMP | Yes / VirtIO vring | 1:1 | Endpoint lifecycle | 486 B (`DMQ_RPMSG_MAX_PAYLOAD`) | `LinkNode`, `Participant` | OpenAMP (MCU) / None (Linux) |
| **Serial / UART / USB-CDC / RS-485** (`Serial` / `Stm32Uart` / `Esp32Uart` / `ZephyrUart` / `TinyUsbCdc` / `Stm32UsbCdc` / `Esp32UsbSerialJtag` / `Rs485`) | Desktop ⇄ MCU, MCU ⇄ MCU | Yes / CRC-16 *(can lose frames)* | 1:1 *(or half-duplex RS-485)* | Stateless | Configurable (`DMQ_UART_MAX_PAYLOAD`) | `LinkNode`, `Participant` | `libserialport` (PC) / None (MCU) |
| **SPI Inter-MCU** (`SpiTransport` on `FramedStream`) | MCU ⇄ MCU, MCU ⇄ FPGA | Yes / CRC-16 *(single-transfer coalescing)* | 1:1 Master/Slave | Stateless | Configurable (`DMQ_UART_MAX_PAYLOAD`) | `LinkNode`, `Participant` | None / None |
| **CAN / CAN-FD (ISO-TP)** (`IsoTpTransport` + `SocketCan`/`Stm32Fdcan`/`Stm32Bxcan`/`Esp32Twai`) | Linux ⇄ MCU, MCU ⇄ MCU | Yes / ISO 15765-2 `FF`/`FC`/`CF` + CAN CRC | 1:1 per CAN ID pair *(shared bus)* | Stateless | 512 B (`DMQ_CAN_MAX_PAYLOAD`, up to 4085 B) | `LinkNode`, `Participant` | None / None |

## Transport Verification

How far each transport has been exercised. **Hardware** means a sample or stress test run on the boards listed in [Platform Support](../../../../README.md#platform-support), not in CI; **host or simulator** means a sample run on Windows, Linux or an RTOS simulator. Details for each transport: [Implementations](#implementations).

| Transport | Unit tests | Host or simulator | Hardware |
| :--- | :---: | :--- | :--- |
| UDP: Windows, Linux | ✓ | Desktop samples, stress tests | PC side of the ESP32-S3 and NUCLEO-H755ZI-Q stress tests |
| UDP: lwIP (socket API) | | lwIP Unix port | ESP32-S3 over Wi-Fi ([sensor-node](../../../../example/sensor-node/README.md)); NUCLEO-H755ZI-Q over Ethernet ([Pumptron](../../../../example/pumptron/PUMPTRON.md), stress test) |
| UDP: lwIP (netconn API) | | lwIP Unix port | |
| TCP: Windows, Linux | ✓ | Desktop samples | PC side of [tcp-mcu](../../../../example/sample-projects/transport/tcp-mcu/README.md) |
| TCP: lwIP | ✓ | lwIP Unix port | ESP32-S3 over Wi-Fi, against Windows and Linux ([tcp-mcu](../../../../example/sample-projects/transport/tcp-mcu/README.md)) |
| UDP and TCP: NetX Duo | ✓ (TCP) | ThreadX Linux port | |
| UDP and TCP: Zephyr | ✓ (TCP) | Zephyr `native_sim` | |
| ZeroMQ, NNG, MQTT | | Desktop samples | |
| Multicast: Windows, Linux | ✓ | Desktop samples | |
| Named pipe (Windows), Unix domain socket (Linux) | ✓ | Desktop samples | |
| Shared memory (`ShmRingTransport`) | ✓ | Between Windows or Linux processes | NUCLEO-H755ZI-Q, between its two cores |
| Serial port (PC, libserialport) | | | PC side of the STM32F4 Discovery stress test and Pumptron |
| UART: STM32 HAL | | | STM32F4 Discovery stress test, interrupt and DMA; NUCLEO-H755ZI-Q |
| UART: ESP-IDF | | | ESP32-S3, UART loopback ([stream-loopback](../../../../example/sample-projects/transport/stream-loopback/README.md)) |
| RS-485 | ✓ | | ESP32-S3 UART loopback with a GPIO DE pin; DE pin on STM32F4 Discovery and NUCLEO-H755ZI-Q |
| SPI | ✓ | | ESP32-S3, SPI DMA loopback; STM32 boards over a software link |
| USB: ESP32 USB-Serial/JTAG | | | ESP32-S3 against a PC |
| USB: STM32 USB-CDC | ✓ | | STM32F4 Discovery and NUCLEO-H755ZI-Q, with the USB driver simulated |
| CAN / CAN-FD (ISO-TP) | ✓ | Linux `vcan0` | Controller in loopback mode: NUCLEO-H755ZI-Q (FDCAN, CAN-FD), STM32F4 Discovery (bxCAN), ESP32-S3 (TWAI) ([can-loopback](../../../../example/sample-projects/transport/can-loopback/README.md)). Not yet on a bus with a second node |
| RPMsg (OpenAMP, Linux) | ✓ | | Not yet on Linux + MCU hardware |
| USB: TinyUSB CDC; UART: Zephyr | | | Not yet: no test or sample uses them |

## Implementations

The subdirectories contain ready-to-use transport implementations for specific platforms and libraries:

### Network (IP-based)
* **`zeromq`**: High-performance asynchronous messaging using **ZeroMQ** (`PAIR` and `PUB`/`SUB` over `tcp://`, `ipc://`, or `inproc://`), with optional shared `zmq_ctx`, pre-bind/connect `Options` (HWM, TCP keepalive, `ZMQ_CONFLATE`, `onSocketCreated` hook for CURVE/custom options), opt-in sender-side `PUB`/`SUB` filtering by `DelegateRemoteId` (`filterById` + `SubscribeId()`/`UnsubscribeId()`), and sliced `zmq_poll()` receive waits so concurrent `PAIR` sends and `Close()` are not stalled.
* **`nng`**: Scalability protocols using **NNG** (Nanomsg Next Gen).
* **`mqtt`**: Publish/Subscribe messaging using **Paho MQTT**.
* **`linux-tcp` / `linux-udp`**: Standard BSD socket implementations for Linux. `linux-udp` also has `MulticastTransport`.
* **`win32-tcp` / `win32-udp`**: Winsock implementations for Windows. `win32-udp` also has `MulticastTransport`.
* The desktop TCP transports are thin adapters on `common/SocketTcpTransport.h`, the same code as the MCU TCP transports: `SERVER` or `CLIENT`, up to `DMQ_TCP_MAX_CLIENTS` clients (16 on the desktop), a whole message per frame.
* **`arm-lwip-udp`**: Lightweight IP (lwIP) socket-API UDP implementation for embedded targets (needs `LWIP_SOCKET` and `LWIP_SO_RCVTIMEO`). Built and run on the host, over lwIP's Unix port and loopback interface, by `example/sample-projects/transport/serializer` (`-DSAMPLE_TRANSPORT=lwip`), and on an ESP32-S3 over Wi-Fi (ESP-IDF's network stack is lwIP) by `example/sensor-node`. Despite the name, nothing in it is ARM specific.
* **`arm-lwip-netconn-udp`**: lwIP netconn-API UDP implementation for RTOS targets (selected via `DMQ_TRANSPORT_ARM_LWIP_NETCONN_UDP`). Built and run the same way (`-DSAMPLE_TRANSPORT=lwip-netconn`).
* **`netx-udp`**: Azure RTOS **NetX / NetX Duo** implementation for ThreadX (selected via `DMQ_TRANSPORT_THREADX_UDP`). Built and run on ThreadX's Linux simulation port, over NetX Duo's loopback interface, by `example/sample-projects/transport/netx-udp`.
* **`zephyr-udp`**: Native **Zephyr Networking** (BSD Socket API) implementation for Zephyr RTOS.
* **`arm-lwip-tcp`**, **`zephyr-tcp`**, **`netx-tcp`**: MCU TCP transports (`DMQ_TRANSPORT_ARM_LWIP_TCP`, `DMQ_TRANSPORT_ZEPHYR_TCP`, `DMQ_TRANSPORT_THREADX_TCP`) with the same wire format as `win32-tcp`/`linux-tcp` (`[DmqHeader][payload]`), so a PC peer talks to them directly. `SERVER` or `CLIENT` mode, fixed buffers (`DMQ_TCP_BUFFER_SIZE`), zero heap, ACKs written back to the sending peer, `LinkNode`-compatible. lwIP and Zephyr `SERVER` accept up to `DMQ_TCP_MAX_CLIENTS` peers; NetX `SERVER` is 1:1 and relistens after a disconnect. lwIP needs `LWIP_SOCKET`, `LWIP_TCP`, `LWIP_SO_RCVTIMEO` and `LWIP_SOCKET_POLL` or `LWIP_SOCKET_SELECT`; Zephyr needs `CONFIG_NET_TCP`, `CONFIG_NET_SOCKETS` and `CONFIG_NET_CONTEXT_RCVTIMEO` (not with offloaded sockets, `CONFIG_NET_SOCKETS_OFFLOAD`). `SetRecvTimeout()` (`DMQ_TCP_RECV_TIMEOUT_MS`) is how long `Receive()` waits for a frame to start; a started frame then has `DMQ_TCP_FRAME_TIMEOUT_MS` (2 s) to finish before the connection is dropped, with the reason logged. A frame waits at most `DMQ_TCP_SEND_TIMEOUT_MS` (2 s) for the TCP send window; lwIP and Zephyr then shut the connection down (a part-written frame can't be recovered), NetX fails the send. Opt-in keepalive: `DMQ_TCP_KEEPALIVE_IDLE_S` (with `_INTERVAL_S`, `_COUNT`). All TCP transports have `IsConnected()`, which `LinkNode` uses for its link state. Verified on hardware and on each real stack: `ArmLwipTcpTransport` on an ESP32-S3 over Wi-Fi against Windows and Linux peers ([`transport/tcp-mcu`](../../../../example/sample-projects/transport/tcp-mcu/README.md), including `LinkNode` + `ServiceLink`) and on lwIP's Unix port with `poll()` and `select()` (`transport/serializer`, `lwip-tcp`); `NetXTcpTransport` on NetX Duo under ThreadX's Linux port (`transport/netx-udp`, `-DNETX_TCP=ON`); `ZephyrTcpTransport` on Zephyr `native_sim` (`transport/zephyr-udp`, `-DZEPHYR_TCP=ON`). Unit tests against in-memory socket mocks: `test/unit-tests/McuTcp*Tests.cpp`. A NetX `SERVER` completes connections only while `Receive()` is polled (NetX sends the SYN-ACK from `nx_tcp_server_socket_accept()`).

### IPC & Serial
* **`win32-pipe`**: Inter-Process Communication (IPC) using Windows Named Pipes (message mode, duplex). `Receive()` waits up to 100 ms by default (`SetRecvTimeout(0)` checks once).
* **`linux-uds`**: Inter-Process Communication (IPC) using Linux Unix domain datagram sockets (`AF_UNIX`, `SOCK_DGRAM`). Duplex, path-addressed, no start-order dependency. A stale socket file left by a crashed process is reused; a path still bound by a live process makes `Create()` fail. Socket access follows the directory's permissions, so prefer a per-user directory such as `$XDG_RUNTIME_DIR` over `/tmp` when other local users must not be able to send. Selected via `DMQ_TRANSPORT_LINUX_UDS`. `Receive()` waits up to 100 ms by default (`SetRecvTimeout(0)` checks once).
* **`shm-ring`**: Shared memory between two cores of an AMP MCU, two processes, or two threads (`ShmRingTransport`). Two lock-free single-producer, single-consumer rings of fixed-size slots in one shared control block, no locks between the sides, no heap, no OS calls. The peer is woken through an `IShmSignal` (a cross-core interrupt, an event, a semaphore), or not at all (polling). Sized by `DMQ_SHM_SLOT_COUNT` / `DMQ_SHM_MAX_PAYLOAD`; a full ring fails `Send()` and is counted. Failures return a `ShmRingError`, which a remote delegate's error handler receives as the aux code of `ERR_DISPATCH`; a malformed received slot goes to `SetRecvErrorHandler()`. Header-only, not selected by `DMQ_TRANSPORT_*` and not included by `DelegateMQ.h`: include `port/transport/shm-ring/ShmRingTransport.h` beside any other transport.
  * **`Stm32HsemSignal.h`** *(hardware-verified on NUCLEO-H755ZI-Q)*: Header-only `IShmSignal` doorbell for dual-core STM32H7 MCUs (CM7/CM4) using HSEM interrupts. Uses `dmq::Semaphore` on RTOS ports (or a plain-atomic wake counter on bare metal) and owns neither `HSEMx_IRQHandler` nor `HAL_HSEM_FreeCallback` — forward both from the app to `OnFreeFromIsr()`. See [Shared-Memory AMP & Cache Setup](../../../../docs/PORTING.md#shared-memory-amp--cache-setup) for STM32H7 SRAM4 placement, M7 D-cache, and MPU configuration.
* **`win32-shm`** / **`linux-shm`**: `ShmRingTransport` between two processes: a named file mapping and events (Windows), or `shm_open` and named semaphores (Linux). Run by `example/sample-projects/transport/shm-ring`.
* **`openamp-rpmsg`** / **`linux-rpmsg`** *(unit-tested via mock endpoint / `socketpair`; not yet validated on Linux+MCU RPMsg hardware)*: Message-oriented `ITransport` pair for asymmetric Linux (Cortex-A) <-> MCU (Cortex-M) SoCs (STM32MP1/MP2, i.MX 8M/93, Zynq, TI AM62x). `OpenAmpRpmsgTransport` wraps an OpenAMP `rpmsg_endpoint` with an `SpscRing` RX buffer and `dmq::Semaphore` wait (no heap, no RMW atomics); `LinuxRpmsgTransport` wraps `/dev/rpmsgX`, `/dev/rpmsg_ctrlX` (`RPMSG_CREATE_EPT_IOCTL`), or an attached fd (`AttachFd()`). Default payload is `DMQ_RPMSG_MAX_PAYLOAD` (486 B = 512 - 16 RPMsg hdr - 10 `DmqHeader`). Prefer `Reliability::UNRELIABLE` (no `RetryMonitor`) since VirtIO vrings do not drop frames in transit. Header-only; include explicitly.
* **`framed-stream`**: DelegateMQ messages over any byte stream: UART, USB-CDC, RS-485, a BLE serial service, a PC serial port (`FramedStreamTransport`). The frame (`0xAA 0x55` marker, header, payload, CRC-16), resync after line noise, locking, ACKs and timeouts are here once (`FrameCodec.h`, unit-tested on the PC), with no OS or hardware code. A link supplies an `IByteStream`: `Write()` bytes, and `Read()` what has arrived with a timeout. For an interrupt-driven UART, `IsrByteStream` is the receive side: the interrupt calls `PutFromIsr()` and `Read()` sleeps on a `dmq::Semaphore` (any RTOS port; it polls on bare metal). `Receive()` returns `RECEIVE_NO_DATA` after `DMQ_UART_RECV_TIMEOUT_MS` with nothing; a dropped frame (bad CRC, bad header, oversized, truncated) returns -1, is counted and goes to `SetRecvErrorHandler()` with its `StreamError`; the bytes of a dropped frame are searched again for the next marker, so a frame swallowed by a corrupt length isn't lost. Problems a stream counts inside `Read()` (receive ring full, UART line errors) are handed back by `IByteStream::TakeError()` and reported by `Receive()` after it unlocks (`dmq::ReportError`, `TRANSPORT`). A new link is an adapter of about 50 lines, like the two below. Header-only; include it directly.
* **`serial`**: A PC serial port (`SerialTransport`): a `framed-stream` adapter over **libserialport**.
* **`stm32-uart`**: An STM32 HAL UART, interrupt-driven both ways (`Stm32UartTransport`, selected via `DMQ_TRANSPORT_STM32_UART`): a `framed-stream` adapter, on any RTOS port. `Send()` starts `HAL_UART_Transmit_IT()` and sleeps until the frame is out (wire `HAL_UART_TxCpltCallback()` to `OnTxCplt()` to wake it at once; without it, within 1 ms); bare metal uses the polled `HAL_UART_Transmit()`. Reception that an interrupt couldn't re-arm (`HAL_BUSY`) is re-armed by the next `Receive()`. `Close()` aborts reception with the blocking `HAL_UART_AbortReceive()`. Ring overflows and UART line errors are reported by `Receive()`. `CreateDma()` receives by circular DMA with idle-line detection (`HAL_UARTEx_ReceiveToIdle_DMA()`, one interrupt per burst; `HAL_UARTEx_RxEventCallback()` -> `OnRxEvent()`), and a UART with `hdmatx` linked sends by DMA; on a Cortex-M7 the transport keeps the DMA buffers cache-coherent. `GetUartErrorCount()` counts UART line errors. Verified on an STM32F4 Discovery by `test/stress-tests/stm32f4`, by interrupt and by DMA (`--dma`): no frame errors, no loss, no heap after init (same throughput as the old blocking transmit with `OnTxCplt()` wired, about 9% lower without). It includes the first family HAL on the include path (H7, F4, F7, G4, L4), or the header named by `DMQ_STM32_HAL_HEADER`.
* **`esp32-uart`**: An ESP-IDF UART (`driver/uart.h`) `framed-stream` adapter (`Esp32UartTransport`, plus composable `Esp32UartByteStream` with `WaitTxDone()`). Uses ESP-IDF's built-in ISR-driven RX ring buffer. Pass the UART driver's event queue to `Create()`/`Attach()` to have FIFO overflows, full buffers, framing and parity errors reported by `Receive()`. Header-only; include explicitly.
* **`zephyr-uart`**: A Zephyr RTOS UART (`<zephyr/drivers/uart.h>`) `framed-stream` adapter (`ZephyrUartTransport`, plus composable `ZephyrUartByteStream`). Supports interrupt-driven RX (`CONFIG_UART_INTERRUPT_DRIVEN` -> `IsrByteStream`) and polled fallback (`uart_poll_in`). Header-only; include explicitly.
* **`usb-cdc`**: USB-CDC `framed-stream` adapters that interoperate directly with PC `SerialTransport`: `TinyUsbCdcTransport.h` (TinyUSB `tud_cdc_n_*`, flushes once per frame in `EndWrite()`), `Stm32UsbCdcTransport.h` (STM32 CubeMX `CDC_Transmit_FS/HS` + `OnRxFromIsr` with `USBD_BUSY` retry), and `Esp32UsbSerialJtagTransport.h` (ESP-IDF built-in `driver/usb_serial_jtag.h` for ESP32-S3/C3/C6/H2). Header-only; include explicitly.
* **`rs485`**: Half-duplex RS-485 `IByteStream` decorator and `FramedStreamTransport` wrapper (`Rs485ByteStream` / `Rs485Transport`). Wraps any underlying UART `IByteStream` to assert DE/!RE once per frame (`BeginWrite()`), flush the TX shift register + apply turnaround delays + unconditionally release DE (`EndWrite()`), and optionally discard local RX echo bytes (`discardLocalEcho`): the receiving side drops as many bytes as were sent, whenever they arrive, and reports echo that never came (`TRANSPORT_ERR_ECHO_MISSING`). Header-only; include explicitly.
* **`spi`**: SPI inter-MCU / MCU-to-FPGA `framed-stream` adapter (`SpiTransport` over a minimal 2-method `ISpiLink` interface). Coalesces each frame into one contiguous SPI transfer via `BeginWrite()`/`EndWrite()`, supports full-duplex master/slave exchange, IRQ-gated or periodic master RX polling (`IsPeerReady()`), and DMA/IRQ slave reception (`OnRxFromIsr()`), automatically skipping SPI idle filler bytes (`0xFF`/`0x00`) outside frames (inside a frame every byte is kept). `OnRxFromIsr()` must be the receive ring's only producer: it faults when `captureRxDuringTx` or master polling is also on. Header-only; include explicitly.
* **`can`**: Header-only **ISO 15765-2 (ISO-TP)** transport (`IsoTpTransport`) over Classic CAN (8 B) and CAN-FD (64 B), segmenting arbitrary DelegateMQ payloads up to `DMQ_CAN_MAX_PAYLOAD` (default 512 B, max 4085 B) with `SF`/`FF`/`FC`/`CF` flow control, full-duplex concurrent `Send()`/`Receive()`, zero heap, and zero libatomic RMWs. Includes four `ICanBus` hardware adapters (`SocketCanBus` for Linux `vcan0`/`can0`, `Stm32FdcanBus` for STM32H7/G4/H5, `Stm32BxcanBus` for STM32F4/F1/F7/L4, `Esp32TwaiBus` for ESP32/S3/C3/C6) plus `CanLoopbackDemux` for zero-wiring single-controller self-tests. See [`can/README.md`](can/README.md) and [`example/sample-projects/transport/can-loopback/`](../../../../example/sample-projects/transport/can-loopback/README.md).

## Usage

To use a specific transport, simply include the corresponding header in your application and inject it into your `dmq::Dispatcher` or `dmq::DelegateRemote`.

```cpp
// Example: Using UDP on Windows
#include "delegate-mq/port/transport/win32-udp/Win32UdpTransport.h"

dmq::transport::Win32UdpTransport transport;
transport.Create(dmq::transport::Win32UdpTransport::Type::PUB, "127.0.0.1", 5000);

// Link transport to the dispatcher
dispatcher.SetTransport(&transport);
```
