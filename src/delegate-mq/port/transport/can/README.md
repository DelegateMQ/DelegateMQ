# CAN / CAN-FD ISO-TP Transport (`port/transport/can`)

Header-only, zero-heap **ISO 15765-2 (ISO-TP)** `ITransport` for Classic CAN (8-byte frames) and CAN-FD (up to 64-byte frames), enabling arbitrary serialized DelegateMQ payloads, `LinkNode`, `DataBus`, and `ServiceLink` RPC over CAN bus.

## Why ISO-TP?

A raw CAN frame carries only 8 bytes (Classic CAN) or 64 bytes (CAN-FD), whereas a DelegateMQ `DmqHeader` (10 bytes) plus serialized arguments often spans tens to hundreds of bytes. `IsoTpTransport` implements the standard **ISO 15765-2** segmentation and flow-control layer:

- **Single Frame (`SF`)** — fits in one frame (CAN-FD up to 62 bytes with mandatory DLC rounding/padding to 12/16/20/24/32/48/64 B).
- **First Frame (`FF`) + Flow Control (`FC`) + Consecutive Frames (`CF`)** — automatically segments payloads up to `DMQ_CAN_MAX_PAYLOAD` (default `512` B, configurable up to `4085` B), handles `BS` (Block Size), `STmin`, `FC` statuses (`CTS` / `WAIT` / `OVFLW`), sequence rollover (`1..15, 0..15`), and `N_Bs` / `N_Cr` timeouts.
- **Full-duplex concurrent `Send()` and `Receive()`** — RX receives peer `FC` frames while assembling incoming messages, so `LinkNode<IsoTpTransport<>>` works out of the box with both `Reliability::RELIABLE` (ACKs) and `ServiceLink` blocking RPC.
- **Zero heap, zero RTTI, zero libatomic RMWs** — fixed inline buffers sized by `MaxPayload`, safe on FreeRTOS, ThreadX, Zephyr, bare metal, and desktop.

## Headers

| Header | Description |
| :--- | :--- |
| `CanFrame.h` | `CanFrame` POD (up to 64 B), `ICanBus` hardware interface, `IsoTpConfig`, CAN-FD DLC helpers (`CanFdRoundLen`, `CanLenToDlc`, `CanDlcToLen`). |
| `CanError.h` | `CanError` error codes (`CAN_ERR_CLOSED`, `CAN_ERR_TOO_LARGE`, `CAN_ERR_FC_TIMEOUT`, `CAN_ERR_CF_TIMEOUT`, `CAN_ERR_SEQ_MISMATCH`, `CAN_ERR_OVERFLOW`, etc.). |
| `IsoTpTransport.h` | `dmq::transport::IsoTpTransport<MaxPayload = DMQ_CAN_MAX_PAYLOAD>` implementing `ITransport` and the `LinkNode` transport API. |
| `CanLoopbackDemux.h` | Splits one self-looping physical `ICanBus` into two ID-routed virtual endpoints (`EndpointA()` / `EndpointB()`) for zero-wiring single-board self-tests. |
| `SocketCanBus.h` | Linux SocketCAN (`PF_CAN`, `CAN_RAW`) adapter — Classic CAN & CAN-FD, works on `vcan0` (zero hardware) and USB-CAN adapters (`can0`). |
| `Stm32FdcanBus.h` | STM32 HAL FDCAN adapter (Classic 8 B + CAN-FD 64 B, ISR-driven `SpscRing` + `dmq::Semaphore` or polled) for STM32H7, G4, H5, U5. |
| `Stm32BxcanBus.h` | STM32 HAL bxCAN adapter (Classic 8 B, ISR-driven or polled) for STM32F4, F1, F7, L4. |
| `Esp32TwaiBus.h` | ESP-IDF TWAI adapter (Classic 8 B, default and `_v2` APIs, `selfReception` flag for `TWAI_MODE_NO_ACK` loopback) for ESP32 / S3 / C3 / C6. |

## Configuration Macros (`DelegateMQConfig.h`)

| Macro | Default | Description |
| :--- | :--- | :--- |
| `DMQ_CAN_MAX_PAYLOAD` | `512` | Maximum DelegateMQ payload bytes per ISO-TP message (1..4085). |
| `DMQ_CAN_RECV_TIMEOUT_MS` | `100` | Default `Receive()` timeout before returning `RECEIVE_NO_DATA`. |
| `DMQ_CAN_FC_TIMEOUT_MS` | `1000` | `N_Bs` Flow Control wait timeout in `Send()`. |
| `DMQ_CAN_CF_TIMEOUT_MS` | `1000` | `N_Cr` Consecutive Frame inter-frame timeout in `Receive()`. |
| `DMQ_CAN_BLOCK_SIZE` | `8` | Default `BS` advertised in outgoing `FC` frames (`0` = unlimited). |
| `DMQ_CAN_STMIN_MS` | `0` | Default `STmin` advertised in outgoing `FC` frames (ms). |

## Quick Usage

```cpp
#include "delegate-mq/port/transport/can/IsoTpTransport.h"
#include "delegate-mq/port/transport/can/SocketCanBus.h"   // or Stm32FdcanBus.h / Stm32BxcanBus.h / Esp32TwaiBus.h
#include "delegate-mq/extras/databus/LinkNode.h"

dmq::transport::SocketCanBus bus;
bus.Open("vcan0", /*enableFd=*/true);

dmq::transport::IsoTpConfig cfg{};
cfg.txId  = 0x100;   // Peer sets txId = 0x101, rxId = 0x100
cfg.rxId  = 0x101;
cfg.useFd = true;

dmq::databus::LinkNode<dmq::transport::IsoTpTransport<>> link("CanNode");
link.GetTransport().Create(bus, cfg);
link.Send<SensorData>("sensor/data", 1001, serializer, dmq::databus::Reliability::RELIABLE);
link.Start("PeerNode", dmq::databus::LinkNode<dmq::transport::IsoTpTransport<>>::RecvMode::INTERNAL_THREAD);
```

## Sample Project & Unit Tests

- **Unified 4-target loopback sample** (Linux SocketCAN / `--mock`, NUCLEO-H755ZI-Q FDCAN, STM32F4 bxCAN, ESP32-S3 TWAI): [`example/sample-projects/transport/can-loopback/`](../../../../../example/sample-projects/transport/can-loopback/README.md)
- **Zero-hardware unit tests** (11 test cases covering Classic + CAN-FD segmentation, `BS`/`WAIT`/`OVFLW`, sequence errors, `N_Cr` timeout, full-duplex bursts, `LinkNode` + `ServiceLink`, and `CanLoopbackDemux`): [`test/unit-tests/CanTransportTests.cpp`](../../../../../test/unit-tests/CanTransportTests.cpp)
