# FramedStream Adapters Hardware & Loopback Sample (4 Targets, 1 Codebase)

Unified sample verifying DelegateMQ's `FramedStreamTransport` adapters (`Esp32UartTransport`, `Rs485Transport`, `SpiTransport`, `Esp32UsbSerialJtagTransport`, `Stm32UsbCdcTransport`) across four targets with **zero external wiring**:

| Target | What It Runs on Real Silicon |
| :--- | :--- |
| **ESP32-S3 DevKitC** | 1) `Esp32UartTransport` on real `UART_NUM_1` silicon loopback (`115200 8N1`); 2) `Rs485Transport` on `UART_NUM_1` + real `GPIO6` DE pin + `uart_wait_tx_done()` + `discardLocalEcho`; 3) `SpiTransport` on real `SPI3_HOST` DMA (`1 MHz`, `GPIO14` MOSI=MISO matrix loopback); 4) `SpiTransport` + `LinkNode` + `ServiceLink` RPC; 5) live `Esp32UsbSerialJtagTransport` echo responder on native USB for PC ↔ ESP32-S3 testing |
| **NUCLEO-H755ZI-Q (CM7)** | `Rs485Transport` (real `PB1` DE pin readback), `Stm32UsbCdcTransport` (`USBD_BUSY` retry + `OnRxFromIsr`), and `SpiTransport` + `LinkNode` + `ServiceLink` RPC on FreeRTOS (`-fno-rtti`) |
| **STM32F4 Discovery (F407)** | `Rs485Transport` (real `PD13` DE pin readback), `Stm32UsbCdcTransport`, and `SpiTransport` + `LinkNode` + `ServiceLink` RPC on FreeRTOS (64 KB CCMRAM heap, `USART6` + SWV console) |
| **Host (Windows / Linux)** | Portable RS-485 / STM32 USB-CDC / SPI `LinkNode` self-test, or `--serial <COMx|/dev/ttyACMx>` to exchange live framed DelegateMQ messages with a connected MCU (such as the ESP32-S3's `Esp32UsbSerialJtagTransport`) |

## Build & Run

```bash
# 1. Host (portable self-test, or live PC <-> MCU USB-CDC test)
cmake -S . -B build
cmake --build build --config Release
./build/stream_loopback                          # zero-hardware self-test
./build/stream_loopback --serial COM7            # live USB-CDC test against ESP32-S3

# 2. STM32F4 Discovery
cmake -S . -B build-stm32f4 -G Ninja -DSTREAM_TARGET=stm32f4
cmake --build build-stm32f4

# 3. NUCLEO-H755ZI-Q (CM7)
cmake -S . -B build-stm32h755 -G Ninja -DSTREAM_TARGET=stm32h755
cmake --build build-stm32h755

# 4. ESP32-S3 DevKitC (ESP-IDF 5.4.1 / PlatformIO)
pio run -d targets/esp32s3
pio run -d targets/esp32s3 -t upload
```
