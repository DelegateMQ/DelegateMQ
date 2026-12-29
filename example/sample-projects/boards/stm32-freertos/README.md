# DelegateMQ STM32F4 Discovery Example (FreeRTOS)

This project demonstrates the use of the **DelegateMQ** C++ library on embedded hardware using the **STM32F4 Discovery Board** (STM32F407VGT6). It runs on top of the STM32 HAL and showcases delegates, signals, and asynchronous messaging within a FreeRTOS environment.

## Overview

`server/Src/main.cpp` starts FreeRTOS and runs one test mode, each in its own file under `server/Src/`: `simple_tests.cpp`, `stress_tests.cpp`, `network_tests.cpp` or `databus_tests.cpp`. Together they verify the following DelegateMQ features on bare-metal/RTOS hardware:
* **Unicast Delegates:** Binding to free functions and lambdas.
* **Multicast Delegates:** Broadcasting events to multiple listeners.
* **Signals & Slots:** RAII-based connection management using `ScopedConnection`.
* **Thread Safety:** Using Mutex-protected delegates.
* **Async Dispatch:** Dispatching delegates across thread boundaries (if FreeRTOS is enabled).
* **Remote Messaging:** Serializing and transporting delegates over UART to a PC client.

## 🛠️ Hardware Prerequisites

### 1. Core Board (Required)
* **STM32F4 Discovery Board** (STM32F407G-DISC1)
    * This is the main MCU board where the FreeRTOS application runs.

### 2. Remote Communication (Required for Network Tests only)
To run the `RUN_NETWORK_TESTS` mode (Client-Server demo), you need the following additional hardware to provide an RS-232 serial interface:

* **STM32F4DIS-BB (Discovery Base Board)**
    * Provides the RS-232 DB9 connector connected to **USART6**.
* **Null Modem Cable** (DB9 Female to Female)
    * To connect the Base Board to your PC.
* **USB-to-Serial Adapter** (if your PC lacks a native RS-232 port).

> **Note:** If you only want to run the local `SIMPLE_TESTS` or `STRESS_TESTS` (internal loopback), the Base Board is **not** required.

## 💻 Software Prerequisites

* **IDE:** STM32CubeIDE (Tested on v2.0.0), or no IDE: the firmware also builds with CMake (see [Building Without the IDE](#building-without-the-ide-cmake)).
* **Firmware:** STM32Cube FW_F4 V1.28.3 (or compatible).
* **Library:** [DelegateMQ](../../../../README.md) (Source code must be available locally).
* **PC Client:** The companion `ClientApp` (built via Visual Studio/CMake) running on Windows/Linux is required for Network Tests.

## ⚙️ Configuration

### 1. STM32Cube Firmware Path (`STM32_REPO`)
The project files contain no absolute paths. DelegateMQ sources are found relative to the project, and the STM32Cube F4 firmware (HAL, CMSIS, BSP, USB device library) through one path variable, `STM32_REPO`, that you define once in your own workspace:

1.  **Window** > **Preferences** > **General** > **Workspace** > **Linked Resources**.
2.  Click **New...** and add:
    * *Name:* `STM32_REPO`
    * *Location:* your STM32Cube F4 firmware folder, e.g.
      * *Windows:* `C:\Users\YourName\STM32Cube\Repository\STM32Cube_FW_F4_V1.28.3`
      * *Linux/Mac:* `/home/yourname/STM32Cube/Repository/STM32Cube_FW_F4_V1.28.3`
3.  Click **Apply and Close**, then import the project (**File** > **Import** > **Existing Projects into Workspace**, select `server/STM32CubeIDE`), or refresh it if it's already open.

The setting lives in your workspace, not the repository, so it never shows up as a change in git. The project links the firmware's source files under `Drivers/` and `Middlewares/`, and its include folders under `STM32Cube/` (excluded from the build; the compiler include paths point at them).

### Building Without the IDE (CMake)
`server/CMakeLists.txt` builds the same firmware from the same sources, with the Arm GNU Toolchain (`arm-none-eabi-gcc` on the PATH, or the GCC bundled with STM32CubeIDE, found automatically) and Ninja:

```
cd server
cmake -B build -G Ninja
cmake --build build
```

It finds the STM32Cube FW_F4 package in `~/STM32Cube/Repository` (the newest version there), or pass `-DSTM32_REPO=<path>`. Output: `build/stm32_freertos_server.elf`, `.hex` and `.bin`; flash with STM32CubeProgrammer or OpenOCD, or debug the `.elf` from STM32CubeIDE. The test mode is chosen in `Src/main.cpp`, as for the IDE build, or per build directory with `-DSTM32_TEST_MODE=SIMPLE` (or `STRESS`, `NETWORK`, `DATABUS`).

### Running on the Board (`run.py`)

`run.py` tests the board in two steps, from two builds of `server/`:

1. **Tests** (`STM32_TEST_MODE=SIMPLE`): `Src/simple_tests.cpp` checks each kind of call (unicast, multicast, thread-safe multicast, a one-shot timer, a signal, async calls to a worker thread) and prints `ALL TESTS PASSED` or `TESTS FAILED`. Outside network mode, `printf` goes to USART6 as well as SWV ITM, so the result can be read on the PC's serial port.
2. **Network demo** (`STM32_TEST_MODE=NETWORK`): the PC client (`client/`) runs for 30 s; data from the board must arrive.

```
python run.py --tests-elf <build>/stm32_freertos_server.elf --network-elf <build-network>/stm32_freertos_server.elf --client <client exe>
```

It needs USART6 (PC6 TX, PC7 RX) wired to the PC's COM3 (a USB-UART adapter, or the base board's RS-232 port), and finds the board's ST-LINK by its target (an STM32F407), so another board's ST-LINK on the same PC is never flashed. `build_all.py` on Windows builds both firmware variants and the PC client and, when the board and COM3 are connected, runs this.

In network mode the console is SWV ITM only (USART6 carries the messages). Without the IDE, STM32CubeProgrammer reads it: `STM32_Programmer_CLI -c port=SWD sn=<ST-LINK serial> mode=UR -swv freq=168 portnumber=0 swv.log -RA`. That is how the network firmware's startup fault was found: `NetworkMgr` gave the dispatcher thread a static stack after `RemoteDispatcher` had already started it, which `SetStackMem()` refuses. `RemoteDispatcher` now creates that thread in `Attach()`, so `NetworkMgr` gives it the stack first.

### 2. Selecting the Test Mode
Open `server/Src/main.cpp` and uncomment exactly **ONE** of the following lines to choose the operating mode:

```cpp
// ============================================================================
// TEST SELECTION (Uncomment ONE)
// ============================================================================
#define RUN_SIMPLE_TESTS      // Self-checking tests (delegates, timers); the default
//#define RUN_STRESS_TESTS      // Runs high-load async dispatch tests
//#define RUN_NETWORK_TESTS     // Runs Remote Client-Server Demo (Requires RS-232)
//#define RUN_DATABUS_TESTS     // Publishes sensor and actuator topics on the DataBus
```

The CMake build's `-DSTM32_TEST_MODE=<mode>` overrides this without editing the file.

## 🚀 Running Network Tests (Remote Demo)

This mode turns the STM32 into a **Server** that streams telemetry to a PC **Client**.

### 1. Hardware Setup
* Mount the Discovery Board onto the **STM32F4DIS-BB**.
* Connect the **RS-232 port** on the Base Board to your PC using a **Null Modem Cable**.
* Power the board (via USB Mini-B).

### 2. STM32 Setup
* Select `#define RUN_NETWORK_TESTS` in `main.cpp`.
* Build and Flash the board.
* **Verify:** The **Green LED (LD4)** should turn ON.

### 3. PC Client Setup
* Navigate to the `client` folder in this repository.
* Build the `ClientApp` using CMake or Visual Studio.
* Run the client executable.
* **Verify:** The client should print `Client start!` and begin displaying Sensor Data received from the STM32.

### 4. Success Indicator
* The **Blue LED (LD6)** on the STM32 toggles each time the server sends a `DataMsg` to the PC (once per poll, while polling is started).

## 💡 LED Status Indicators

* 🟠 **Orange (LED3):** On when `main()` starts; once the selected test mode has started, blinks once a second as the heartbeat of `MainTask`. The simple tests also toggle it when their one-shot timer fires.
* 🟢 **Green (LED4):** On once `MainTask` runs. Simple and stress tests: stays on for PASS. Network mode: on while the client has polling started, off after STOP.
* 🔵 **Blue (LED6):** Test activity: toggles on each `DataMsg` sent (network mode) or each DataBus publish (DataBus mode).
* 🔴 **Red (LED5):** **ERROR**, steady on: a simple or stress test failed, or a fatal fault stopped the board (heap exhausted, stack overflow, a failed `configASSERT()`, a HAL init error). Blinking fast: the FreeRTOS scheduler did not start.

## 📝 Configuring printf Output (SWV ITM)

This project redirects `printf` to the **SWV ITM Data Console**. To view debug logs:

1.  **Debug Configurations** > **Debugger** > **Serial Wire Viewer (SWV)**:
    * Check **Enable**.
    * Set **Core Clock** to **168.0 MHz**.
2.  Start Debugging.
3.  **Window** > **Show View** > **SWV** > **SWV ITM Data Console**.
4.  Click **Configure Trace** (🔧) -> Enable **Port 0**.
5.  Click **Start Trace** (🔴).

## Troubleshooting

### "ClientApp::Start() failed!" (PC Side)
* Ensure the Null Modem cable is connected.
* Ensure the STM32 is running `RUN_NETWORK_TESTS`.
* Check that the PC COM port matches the one configured in `ClientApp`.

### Orange LED never blinks
* The Scheduler is likely not receiving ticks. Check `stm32f4xx_it.c` to ensure `SysTick_Handler` calls `xPortSysTickHandler`.

### Red LED On
* A test failed (see its output), or the board stopped in `vAssertCalled()` (`Src/main.cpp`): break in with the debugger, its `pcFile`/`ulLine` arguments name the failed check. Heap exhausted (`vApplicationMallocFailedHook`): increase `configTOTAL_HEAP_SIZE` in `FreeRTOSConfig.h`. Stack overflow: the hook prints the task's name; increase that task's stack.

### Red LED Blinking Fast
* `vTaskStartScheduler()` returned: FreeRTOS could not start (not enough heap for its own objects).

### Linker Error: `undefined reference to xTimerCreate`
* Ensure `#define configUSE_TIMERS 1` is set in `FreeRTOSConfig.h`.