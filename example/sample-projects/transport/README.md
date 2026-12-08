# Transport samples

Remote delegates: a delegate call is serialized, sent over a transport, and invoked in another process or processor. DelegateMQ doesn't tie a transport to a serializer, so any transport works with any serializer.

| Sample | Shows | External libraries |
| :--- | :--- | :--- |
| [serializer](./serializer/README.md) | One sender/receiver app, built for the transport (`udp`, `tcp`, `pipe`, `uds`, `lwip`, `lwip-netconn`, `lwip-tcp`, `zeromq`, `nng`) and serializer (`builtin`, `bitsery`, `cereal`, `msgpack`, `rapidjson`) chosen at configure time. Start here. | none for UDP, TCP or pipe with the built-in serializer |
| [in-process](./in-process/main.cpp) | The smallest remote delegate: both ends in one process, the "transport" a shared `std::stringstream`. | none |
| [shm-ring](./shm-ring/README.md) | Two processes over shared memory (`Win32ShmTransport` / `LinuxShmTransport`): the desktop version of two cores on an AMP MCU. Side A starts side B itself. | none |
| [serialport](./serialport/README.md) | A sender and a receiver on two serial ports. | libserialport |
| [mqtt](./mqtt/README.md) | Publisher and subscriber apps through an MQTT broker, with RapidJSON. | Paho MQTT, RapidJSON |
| [zephyr-udp](./zephyr-udp/README.md) | The serializer sample's UDP app on Zephyr `native_sim` (Linux only); `-DZEPHYR_TCP=ON` for `ZephyrTcpTransport`. | Zephyr |
| [netx-udp](./netx-udp/README.md) | The serializer sample's app over NetX Duo UDP on ThreadX's Linux simulator (Linux only); `-DNETX_TCP=ON` for `NetXTcpTransport`. | ThreadX, NetX Duo |
| [tcp-mcu](./tcp-mcu/README.md) | `ArmLwipTcpTransport` on an ESP32-S3 over Wi-Fi, tested from a PC (`Win32TcpTransport` / `LinuxTcpTransport`): echo, bursts, multi-client server, the board as a client, `LinkNode` + `ServiceLink`. | ESP-IDF (PlatformIO) |
| [can-loopback](./can-loopback/README.md) | One conditionally compiled CAN / CAN-FD ISO-TP loopback app (`IsoTpTransport` + `LinkNode` + `DataBus` + `ServiceLink`) for Host (Linux SocketCAN `vcan0`/`can0` or `--mock`), NUCLEO-H755ZI-Q (`FDCAN1`), STM32F4 Discovery (`bxCAN1`), and ESP32-S3 DevKitC (`TWAI`). | none (STM32Cube / ESP-IDF for MCU targets) |
| [stream-loopback](./stream-loopback/README.md) | One conditionally compiled `FramedStreamTransport` adapters sample verifying `Esp32UartTransport`, `Rs485Transport` (real GPIO DE pin + `uart_wait_tx_done` + `discardLocalEcho`), `SpiTransport` (real SPI3 DMA 1 MHz loopback + `LinkNode` RPC), `Stm32UsbCdcTransport`, and live PC ↔ ESP32-S3 `Esp32UsbSerialJtagTransport` (`--serial <COMx>`). | none (STM32Cube / ESP-IDF for MCU targets) |

Publish/subscribe across nodes, built on these transports, is in [../databus](../databus/README.md). `build_all.py` builds and runs these samples; the test scripts name them `transport/<sample>`.
