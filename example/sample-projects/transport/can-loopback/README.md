# CAN / ISO-TP Loopback Sample (4 Targets, 1 Codebase)

One shared application (`CanLoopbackApp.h` + `main.cpp`) that conditionally compiles and runs a full **ISO 15765-2 (ISO-TP) + `LinkNode` + `DataBus` + `ServiceLink` RPC** loopback self-test with **zero external CAN wiring or transceivers** on all four targets:

| Target | Adapter | Loopback Mode | Frame Modes Tested | Console / Status |
| :--- | :--- | :--- | :--- | :--- |
| **Host (Linux / Windows)** | `SocketCanBus` (Linux) / `SelfEchoCanBus` (`--mock`) | `vcan0`/`can0` (`CAN_RAW_RECV_OWN_MSGS`) or in-memory self-echo | Classic 8 B + CAN-FD 64 B | `stdout`, exit code `0`/`1` |
| **NUCLEO-H755ZI-Q (CM7)** | `Stm32FdcanBus` (ISR-driven) | `FDCAN_MODE_INTERNAL_LOOPBACK` (500 kbps / 2 Mbps BRS) | Classic 8 B + CAN-FD 64 B | ST-LINK VCP (`USART3`, 115200), LD1 green / LD3 red |
| **STM32F4 Discovery (F407)** | `Stm32BxcanBus` (ISR-driven) | `CAN_MODE_SILENT_LOOPBACK` (500 kbps, `PB8` pull-up) | Classic 8 B | `USART6` (PC6/PC7, 115200) + SWV ITM, PD12 green / PD14 red |
| **ESP32-S3 DevKitC** | `Esp32TwaiBus` | `TWAI_MODE_NO_ACK` + `selfReception=true` (500 kbps, `GPIO4` matrix loopback) | Classic 8 B | UART / USB-Serial/JTAG console (115200) |

## What It Tests

Every target wraps its single physical self-looping `ICanBus` in `CanLoopbackDemux<32>` (`EndpointA` / `EndpointB` routed by CAN ID `0x100`/`0x101` and `0x120`/`0x121`) so every CAN frame traverses the real hardware peripheral, bit-timing engine, RX FIFO, and ISR:

1. **Raw `IsoTpTransport<256>` Single Frame (`SF`)** — 6-byte Classic payload (and 36-byte CAN-FD padded to 48 B DLC on FD targets).
2. **Raw `IsoTpTransport<256>` Multi-Frame (`FF` + `FC` + `CF`)** — 150-byte Classic payload (~22 frames, `BS = 4`, sequence rollover `15 -> 0`), plus 200-byte CAN-FD multi-frame on FD targets.
3. **Full `LinkNode<IsoTpTransport<256>>` + `DataBus` + `ServiceLink`** — `Reliability::RELIABLE` multi-frame telemetry publish (`> 80 B`) + blocking `ServiceLink::Request()` RPC round-trip over CAN.

---

## Build & Run

### 1. Host (Linux SocketCAN or Windows/Linux `--mock`)

```bash
cmake -S . -B build
cmake --build build --config Release
```

Run on **Linux with `vcan0` (CAN-FD, zero hardware)**:

```bash
sudo modprobe vcan
sudo ip link add dev vcan0 type vcan
sudo ip link set up vcan0 mtu 72
./build/can_loopback --if vcan0 --fd
```

Run on **Linux with a USB-CAN adapter (`can0`)** or **Windows / zero-setup `--mock`**:

```bash
./build/can_loopback --mock          # Linux or Windows
./build/can_loopback --if can0       # Real USB-CAN interface (add --fd if FD-capable)
```

### 2. STM32F4 Discovery (`STM32F407VG`, FreeRTOS, `bxCAN1`)

Requires `arm-none-eabi-gcc`, Ninja, and STM32Cube FW_F4 (auto-detected under `~/STM32Cube/Repository` or pass `-DSTM32CUBE_F4_DIR=<path>`):

```bash
cmake -S . -B build-stm32f4 -G Ninja -DCAN_TARGET=stm32f4
cmake --build build-stm32f4
```

Outputs `build-stm32f4/can_loopback_stm32f4.elf` / `.bin`. Flash with STM32CubeProgrammer, OpenOCD, or STM32CubeIDE. Green LED (PD12) = PASS, Red LED (PD14) = FAIL; `printf` streams over SWV ITM port 0.

### 3. NUCLEO-H755ZI-Q (`STM32H755ZI` CM7, FreeRTOS, `FDCAN1` Classic + CAN-FD)

Requires `arm-none-eabi-gcc`, Ninja, and STM32Cube FW_H7 (auto-detected under `~/STM32Cube/Repository` or pass `-DSTM32CUBE_H7_DIR=<path>`):

```bash
cmake -S . -B build-stm32h755 -G Ninja -DCAN_TARGET=stm32h755
cmake --build build-stm32h755
```

Outputs `build-stm32h755/can_loopback_stm32h755.elf` / `.bin`. Flash to CM7 flash bank 1 (`0x08000000`) and open the ST-LINK Virtual COM Port at 115200 8N1. Green LED (LD1) = PASS, Red LED (LD3) = FAIL.

> **Hardware note:** `USE_PWR_DIRECT_SMPS_SUPPLY` is set in `CMakeLists.txt` to match the NUCLEO-H755ZI-Q's SMPS wiring. Do not remove it.

### 4. ESP32-S3 DevKitC (`ESP-IDF 5.4.1` / PlatformIO, `TWAI`)

```bash
pio run -d targets/esp32s3
pio run -d targets/esp32s3 -t upload
pio device monitor -d targets/esp32s3
```

Or with native `idf.py` (after sourcing `$IDF_PATH/export.sh`):

```bash
cd targets/esp32s3
idf.py set-target esp32s3
idf.py build flash monitor
```
