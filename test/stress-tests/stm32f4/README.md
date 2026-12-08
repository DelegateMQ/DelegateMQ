# STM32F4 Discovery Comms + Hardware ISR + Static-Pool Zero-Heap Stress Test

Standalone full-speed stress test exercising DelegateMQ across a **Windows/Linux Host** and an **STM32F4 Discovery (`STM32F407VG`, 168 MHz)** over **USART6 / RS-232** simultaneously:

```text
Host (SerialTransport, COM3 / /dev/ttyUSB0, 115200 8N1)
  <==> STM32F407VG USART6 IRQ (PC6 TX, PC7 RX) -> Stm32UartTransport (FramedStreamTransport)
         -> UartRxTask -> DataBus ("f4/ping")
         -> WorkerA / WorkerB (even/odd seq, FullPolicy::TIMEOUT) -> XOR 0xA5 + FNV-1a
         -> DataBus ("f4/pong") -> NetTxThread -> Stm32UartTransport -> Host
       + TIM6 1 kHz HW Timer IRQ -> IsrDelegate + SpscRing<uint32_t, 64>
         -> IsrDrainTask -> IsrWorker
```

## What It Stresses
- **`Stm32UartTransport` / `SerialTransport` (`FramedStreamTransport` + `IsrByteStream`)** full-duplex over real 115200-baud USART6 with AIMD sliding-window flow control (`[1..maxWindow]`), CRC-16 frame verification, and end-to-end 32-byte payload XOR (`^ 0xA5`) + FNV-1a integrity verification.
- **Static `xallocator` pools (`DMQ_XALLOCATOR_STATIC_POOLS`) with zero post-init heap proof:** wraps `malloc`/`calloc`/`realloc` and newlib's `_malloc_r`/`_calloc_r`/`_realloc_r` (`-Wl,--wrap=...`) plus `operator new`, and checks that FreeRTOS `xPortGetMinimumEverFreeHeapSize()` does not drop between `CMD_START` and `CMD_STOP` — the test **fails** if any dynamic heap allocation occurs during the stress session.
- **Real 1 kHz hardware timer interrupt (`TIM6_DAC_IRQn`)** firing concurrently with `USART6_IRQn`, posting through `dmq::util::IsrDelegate` and lock-free `dmq::util::SpscRing<uint32_t, 64>` and verifying monotonic order, true ISR context (`__get_IPSR() != 0`), and zero drops.
- **Multi-thread FreeRTOS V11 + `DataBus` contention** across `UartRxTask`, `WorkerA`, `WorkerB`, `NetTxThread`, `IsrDrainTask`, and `IsrWorker`, with static stacks and static queues, `dmq::Init()`, `dmq_check_atomic_shared_ptr()` (`_S_atomic` `std::shared_ptr` verification), and `Thread::WatchdogCheckAll()`.

## Hardware Setup
- **STM32F4 Discovery (`STM32F407G-DISC1`)** connected via ST-LINK/V2 USB.
- **USART6 (`PC6` TX, `PC7` RX, 115200 8N1)** connected to the PC (`COM3` on Windows / `/dev/ttyUSB0` on Linux — e.g. via the Keyspan USB-UART adapter on `COM3` or the `STM32F4DIS-BB` RS-232 port).

## Build & Run

```powershell
# Build firmware + host, flash the Discovery board, and run a 30s stress test
python test/stress-tests/stm32f4/run.py --duration 30

# The same with USART6 by DMA (Stm32UartTransport::CreateDma(): DMA2 stream 1
# RX circular + idle line, stream 6 TX; built in build-fw-dma/)
python test/stress-tests/stm32f4/run.py --duration 30 --dma
```

Or build and run manually:

```powershell
# 1. Build STM32F4 firmware
cmake -S test/stress-tests/stm32f4/firmware -B test/stress-tests/stm32f4/build-fw -G Ninja
cmake --build test/stress-tests/stm32f4/build-fw

# 2. Build Windows host app
cmake -S test/stress-tests/stm32f4/host -B test/stress-tests/stm32f4/build-host
cmake --build test/stress-tests/stm32f4/build-host --config Release

# 3. Flash and run
python test/stress-tests/stm32f4/run.py --duration 30 --no-build
```
