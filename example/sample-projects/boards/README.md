# Board samples

DelegateMQ on real hardware. `build_all.py` builds these samples when the required toolchain/SDK is installed (`stm32-freertos` and `stm32h755-nucleo` with ARM GCC + STM32Cube FW packages; `esp32s3-devkitc` with PlatformIO) and flashes/runs connected boards on Windows via each sample's `run.py`.

| Sample | Board | Shows |
| :--- | :--- | :--- |
| [stm32-freertos](./stm32-freertos/README.md) | STM32F4 Discovery (STM32F407VG) | FreeRTOS on the board (STM32CubeIDE project, or CMake) and a PC client talking to it over a UART. `build_all.py` builds both |
| [stm32h755-nucleo](./stm32h755-nucleo/README.md) | NUCLEO-H755ZI-Q (STM32H755: Cortex-M7 and Cortex-M4) | Both cores from one CMake build, each with its own FreeRTOS, talking through remote delegates over `ShmRingTransport` in shared SRAM, woken by hardware-semaphore interrupts (a 77 µs round trip). The Cortex-M7 also runs the FreeRTOS test suite of `os/freertos-bare-metal` |
| [esp32s3-devkitc](./esp32s3-devkitc/README.md) | ESP32-S3-DevKitC-1 N8R8 (dual-core Xtensa LX7, 8 MB PSRAM) | ESP-IDF's FreeRTOS on both cores: a worker thread owning the RGB LED, a `Timer`, and the BOOT button's interrupt through an `IsrDelegate` (PlatformIO or `idf.py`) |

Hardware-free versions of the same ideas run under QEMU in [../bare-metal](../bare-metal/README.md) and [../os](../os/README.md).
