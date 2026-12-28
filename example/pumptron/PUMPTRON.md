# Pumptron — Pump Controller on Real Hardware

**Pumptron** is a two-CPU DelegateMQ demo: an **STM32F4 Discovery** board runs a simulated industrial pump controller on FreeRTOS, and a **Windows/Linux** operator console (FTXUI) monitors and commands it over a **serial link** (USART6: a 3.3 V USB-UART adapter, or RS-232 via a base board). Both sides communicate only through the **DataBus**.

It is Cellutron's hardware sibling. Cellutron simulates three CPUs on one PC; Pumptron runs the controller on a real microcontroller. The exact same controller code also runs on the FreeRTOS simulator over UDP, so you can develop without the board, on an **ESP32-S3-DevKitC-1** over Wi-Fi, with its two cores split between the network and the pump (see [ESP32-S3 Firmware](#esp32-s3-firmware)), and on the Cortex-M4 of a dual-core **NUCLEO-H755ZI-Q**, whose Cortex-M7 relays it to the GUI over Ethernet (see [NUCLEO-H755ZI-Q Firmware](#nucleo-h755zi-q-firmware)).

**What it showcases:**

- **DataBus over a serial link**: the controller and the console share named topics over one UART, with RELIABLE (ACK + retry) and UNRELIABLE tiers.
- **Real embedded target**: FreeRTOS on a Cortex-M4 with static task stacks, a fixed-block allocator and no exceptions.
- **Off-target development**: the same controller code runs on the FreeRTOS simulator on Windows/Linux, linked to the console over UDP instead of serial.
- **Multithreading with active objects**: every handler runs on the pump thread, so the state machine needs no locks.
- **Signals and error handling**: every DelegateMQ error and link-health signal is handled and reported, from delivery failures to dropped frames.
- **Heartbeats and safe-stop**: `DeadlineSubscription` in both directions; the pump stops if the operator disappears.
- **Watchdogs and crash dumps**: per-thread and hardware watchdogs; a crash is captured on the board and delivered to the console, which saves it as a text file ready to decode.
- **Terminal GUI**: an FTXUI operator console for Windows and Linux.

<img src="pumptron_gui.png" width="1000" alt="Pumptron operator console connected to the STM32F4 board over a serial link">

*Operator console connected to the STM32F4 board over COM3: the pump running at 2000 RPM, live sparklines, alarm events from shaking the board, and the bus monitor.*

---

## Quick Start

Pumptron builds and runs on **Windows** and **Linux**. Steps 1–3 run the whole system on the PC, with the controller on the FreeRTOS simulator. Steps 4–6 are optional: they move the controller onto a real STM32F4 Discovery board.

1.  **Initialize Workspace**: From the repository root, fetch the dependencies (FreeRTOS, FTXUI, libserialport):
    ```bash
    python3 scripts/01_fetch_repos.py
    ```
2.  **Build Pumptron**: From this directory (`example/pumptron/`), build the GUI and the simulated controller:
    ```bash
    cmake -B build .
    cmake --build build
    ```
3.  **Run Pumptron**: Launch the controller and the GUI, each in its own terminal:
    ```bash
    python3 run_pumptron.py
    ```
    Press `s` to start the pump, `t` to stop it, `q` to quit (see [Controls](#controls)). If the simulated pump looks frozen, see the known issue under [Simulator](#simulator-no-board).
4.  **Build the firmware** *(optional, STM32F4 hardware)*: Needs `arm-none-eabi-gcc`, Ninja and the STM32Cube FW_F4 package (see [STM32F4 Firmware](#stm32f4-firmware)). From this directory:
    ```bash
    cmake -S controller/platform/f4 -B build/f4 -G Ninja
    cmake --build build/f4
    ```
5.  **Flash and wire the board** *(optional, STM32F4 hardware)*: Flash `build/f4/pumptron_f4.elf` with STM32CubeIDE or:
    ```bash
    STM32_Programmer_CLI -c port=SWD -w build/f4/pumptron_f4.elf -v -rst
    ```
    Connect a 3.3 V USB-UART adapter: adapter TX → **PC7**, RX → **PC6**, GND → **GND** (see [Hardware](#hardware)).
6.  **Run against the board** *(optional, STM32F4 hardware)*: Launch only the GUI, on the adapter's serial port:
    ```bash
    python3 run_pumptron.py --serial COM5          # Windows
    python3 run_pumptron.py --serial /dev/ttyUSB0  # Linux
    ```
    On Linux, `--serial` needs libserialport (see [Hardware](#hardware)).

    Or use an ESP32-S3-DevKitC-1 instead of the F4, over Wi-Fi with no wiring, or a NUCLEO-H755ZI-Q over Ethernet: see [ESP32-S3 Firmware](#esp32-s3-firmware) or [NUCLEO-H755ZI-Q Firmware](#nucleo-h755zi-q-firmware), then `python3 run_pumptron.py --udp <the board's address>`.
---

## What It Does

The F4 runs a centrifugal pump + motor model driven by a state machine:

```
IDLE --START--> PRIMING --(3 s)--> RUNNING
PRIMING/RUNNING --STOP or GUI link lost--> STOPPING --(stopped)--> IDLE
any --E-STOP / board button / over-temp / vibration trip--> FAULT (latched)
FAULT --RESET (stopped, cooled, button released)--> IDLE
```

| Signal | Source on the F4 | Source on the ESP32-S3 | Source on the NUCLEO-H755 | Source on the simulator |
|:---|:---|:---|:---|:---|
| Speed, flow, pressure, motor temperature | Pump model | Pump model | Pump model | Pump model |
| Ambient temperature | **MCU die temperature sensor** (ADC1) | **Chip temperature sensor** | **Chip temperature sensor** (ADC3) | Fixed 25 °C |
| Vibration | Model + **LIS3DSH accelerometer** (shake the board!) | Model only | Model only | Model only |
| Local E-STOP | **Blue USER button** | **BOOT button** | **Blue B1 button** | — |
| Status indicators | **LD3–LD6 LEDs** | **RGB LED** colours | **LD1–LD3 LEDs** | Console prints |

Demo scenarios built into the model:

- **Shake the board** while running → vibration warning, then a `VIBRATION TRIP` fault if sustained for 300 ms.
- **Run at 3000 RPM** for about a minute → motor temperature climbs past 70 °C (warning), then trips `OVER-TEMP` at 85 °C. `RESET` is refused until it cools below 60 °C.
- **Sweep through ~2200 RPM** → a mild structural resonance is visible in the vibration trace.
- **Press the blue button** → local E-STOP.
- **Hold the blue button for 5 s** → deliberate test crash; see [Crash Dumps](#crash-dumps).
- **Unplug the serial cable** while running → the controller loses the GUI heartbeat and safe-stops the pump (`GUI LINK LOST`), and the GUI shows `OFFLINE`. Plug it back in and both sides resync automatically.
- **Link state** → every link runs heartbeats of its own (`SetHeartbeat()` on the `LinkNode` or `NetworkNode`), below the application's `sys/heartbeat/*` topics. The GUI's header shows `LINK` (green) or `NO LINK` (red) and counts outages (`down N`); the controllers log `link to GUI up/DOWN`. On the NUCLEO-H755, pull the Ethernet cable: the gateway prints `Gateway: link to GUI DOWN` 3 s later, the M4 safe-stops the pump, and both come back within a second of replugging.

LEDs:

| LED | Meaning |
|:---|:---|
| **Orange** solid / blinking | Powered / link degraded (`LINK_DEGRADED`: delivery failures, dropped frames or a retry backlog in the last 10 s, while the GUI is connected; errors with no GUI, or in the first `LINK_UP_GRACE` (9 s) after it connects, are logged only) |
| **Green** | Priming or running |
| **Blue** | Toggles on every telemetry frame |
| **Red** solid | Pump fault latched, or an initialization error (board halted) |
| **Red** fast blink for 3 s at startup | The previous run crashed; a core dump is stored and will be sent to the GUI |

---

## Architecture

![Pumptron Architecture](pumptron_architecture.svg)

| Topic | Direction | Reliability | Purpose |
|:---|:---|:---|:---|
| `pump/cmd` | GUI → F4 | RELIABLE (ACK + retry) | START / STOP / ESTOP / RESET / SET_SPEED / QUERY |
| `pump/status` | F4 → GUI | RELIABLE | State, latched fault, setpoint (on change and on QUERY) |
| `pump/alarm` | F4 → GUI | RELIABLE | Alarm raised / cleared |
| `pump/telemetry` | F4 → GUI | UNRELIABLE, 10 Hz | RPM, flow, pressure, temperatures, vibration |
| `sys/heartbeat/controller` | F4 → GUI | UNRELIABLE, 2 Hz | GUI `OFFLINE` detection (`DeadlineSubscription`) |
| `sys/heartbeat/gui` | GUI → F4 | UNRELIABLE, 2 Hz | Safe-stop when the operator disappears |

All of this wiring lives in one place, [`common/util/Topology.h`](common/util/Topology.h). It is written as templates, so the same functions configure the serial link (hardware) and the UDP `NetworkNode` (simulator).

The same link also carries one request/reply service (DataBus `ServiceLink`, see [DATABUS.md](../../docs/DATABUS.md#requestreply-servicelink)):

| Service | Request → reply | Purpose |
|:---|:---|:---|
| `GetStatus` (`RID_GET_STATUS`) | `StatusRequestMsg` (GUI) → `PumpStatusMsg` (controller) | The controller's status, answered on its own thread. The GUI self-test calls it and checks the reply against `pump/status` |

Each controller's `main` calls `PumpController::Serve(link.Services())`; `ConfigureServices()` in `Topology.h` registers the service on both sides, and `LinkNode::Services()` mirrors `NetworkNode::Services()`. The GUI keeps `QUERY` for its resync on reconnect, which also republishes the active alarms. It resyncs the same way when the controller restarts, which it sees by the controller's heartbeat counter starting over, even when the restart is quicker than the heartbeat timeout: it clears the alarms it shows first, since a restart clears them without a message.

Every message carries its sender's sequence number (`MessageBase`). A RELIABLE retry can arrive after a newer message, so the GUI drops a status older than the last one it applied, and an alarm older than the last raise or clear of the same alarm (`dmq::util::MonotonicGuard`). Each controller starts its pump (`PumpController::Start()`, which returns once it has subscribed) before its link, so no command from a GUI that is already running arrives with nobody to handle it. The self-test passes on the simulator (UDP), the STM32F4 (RS-232) and the ESP32-S3 (Wi-Fi), each reply in 15-17 ms.

---

## Why DelegateMQ

What this project would need without it, and what DelegateMQ replaces:

| Concern | Hand-written | With DelegateMQ |
|:---|:---|:---|
| Message protocol | Type enum, packed structs, `switch` decoder, kept byte-compatible on both sides by hand | Typed topics + registered serializers |
| Framing, CRC | UART byte state machine | Built into the transports |
| Reliability | Seq numbers, ACKs, retry timers, give-up path | `Reliability::RELIABLE` in `Topology.h` |
| Cross-task handoff | Queue-item unions, `xQueueSend`/`switch` per task | `MakeDelegate(obj, &Fn, thread)` |
| State machine locking | Mutexes around shared state | None: every handler runs on the pump thread |
| Link supervision | Timestamps checked in loops | `DeadlineSubscription` |
| Off-target development | Separate UDP code path, or develop on hardware only | Same controller code runs on the PC FreeRTOS simulator; only the link and board in `main.cpp` change |
| Testing | Hardware in the loop, or custom test harnesses | `--selftest` drives the real controller over DataBus. The same test runs against the simulator (no board) and the F4 (over serial) |
| Bus inspection | Custom logging | `DataBus::Monitor` → GUI bus monitor |

**Net effect:** application code is domain logic only. Link choice, direction and reliability of every topic live in about 20 lines (`Topology.h`). Adding a subscriber costs one line, not a protocol change.

---

## Directory Layout

```
pumptron/
├── CMakeLists.txt            Desktop build: gui + controller (FreeRTOS simulator)
├── common/                   Shared by every node
│   ├── messages/             PumpCommand/PumpStatus/Telemetry/Alarm/Heartbeat/CoreDump messages
│   └── util/                 Constants, Serializers, Topology
├── controller/
│   ├── board/IBoard.h        Hardware abstraction used by the pump application
│   ├── pump/                 PumpController (state machine) + PumpModel (physics)
│   ├── platform/sim/         FreeRTOS simulator main + SimBoard (UDP link)
│   ├── platform/esp32s3/     ESP32-S3 firmware (ESP-IDF): main, Esp32Board, Wi-Fi
│   ├── platform/h755/        NUCLEO-H755ZI-Q firmware: cm4/ the controller (H755Board),
│   │                         cm7/ the Ethernet gateway (lwIP), common/ shared memory
│   └── platform/f4/          STM32F4 firmware: main, F4Board, CoreDump, HAL/FreeRTOS
│                             config, startup, linker script, toolchain, CMakeLists.txt
└── gui/
    ├── system/               Link selection (serial or UDP), heartbeat, link stats,
    │                         crash dump files
    ├── ui/                   FTXUI operator console
    └── selftest/             Headless end-to-end test (--selftest)
```

---

## Build Details

The commands are in [Quick Start](#quick-start); this section covers what they produce and how to change them.

### Desktop: GUI + Simulated Controller

Builds both the GUI and the controller to run on Windows or Linux, with the controller on the FreeRTOS simulator. No embedded hardware needed.

Output: `build/bin/<config>/pumptron_gui` and `pumptron_controller`. `run_pumptron.py` also looks in `build_all.py`'s output (`out/<platform>/example/pumptron/default/bin/<config>`) and launches whichever configuration is built, the newest if both are; pass `--config Debug` or `--config Release` to pick one. On Windows, the top-level project forces a Win32 build because the FreeRTOS Windows simulator port is 32-bit only. For that reason libserialport is compiled from source into the GUI build.

### STM32F4 Firmware

Needs `arm-none-eabi-gcc`, Ninja, and the STM32Cube **FW_F4** package (HAL, CMSIS, Discovery BSP), which STM32CubeIDE/CubeMX install to `~/STM32Cube/Repository/`.

Output: `build/f4/pumptron_f4.elf`, `.hex`, `.bin`, `.map`.

Options, passed to the first `cmake` command as `-D<variable>=<value>`:

| Variable | Default | Purpose |
|:---|:---|:---|
| `STM32_REPO` | `~/STM32Cube/Repository/STM32Cube_FW_F4_V1.28.3` | STM32Cube FW_F4 package |
| `ARM_TOOLCHAIN_DIR` | STM32CubeIDE's bundled GCC if found, else `PATH` | Directory containing `arm-none-eabi-gcc` |
| `CMAKE_BUILD_TYPE` | `Debug` (`-Og -g3`) | `Release` = `-Os -g` |

The toolchain file prefers STM32CubeIDE's own "GNU Tools for STM32" GCC, so command-line builds use the same compiler as the IDE.

### Flashing and Debugging

Any of these work with the `.elf`:

- **STM32CubeIDE:** *File → Import → C/C++ → STM32 Cortex-M Executable*, select `build/f4/pumptron_f4.elf`, then Debug. To see `printf` output, enable SWV (core clock **168 MHz**) and open the *SWV ITM Data Console* on port 0.
- **STM32CubeProgrammer:** `STM32_Programmer_CLI -c port=SWD -w build/f4/pumptron_f4.elf -v -rst`
- **OpenOCD:** `openocd -f board/stm32f4discovery.cfg -c "program build/f4/pumptron_f4.elf verify reset exit"`

### ESP32-S3 Firmware

The controller also runs on an Espressif **ESP32-S3-DevKitC-1** (N8R8), on ESP-IDF's FreeRTOS, talking to the GUI over **Wi-Fi** instead of a serial cable. It is the simulator's link (a UDP `NetworkNode`, the same `ConfigureControllerLink()`), pointed at the PC instead of localhost. `controller/platform/esp32s3/` is an ESP-IDF project that PlatformIO builds as is (`espressif32@6.11.0`, ESP-IDF 5.4.1, like the sensor-node example); `idf.py` builds it too.

```bash
cd controller/platform/esp32s3
pio run -t menuconfig        # "Pumptron" menu: Wi-Fi SSID and password, the PC's address
pio run -t upload            # build and flash (the board's "USB" or "UART" port)
pio device monitor           # console, 115200
```

The Wi-Fi password and the PC's address land in `sdkconfig.esp32s3`, which git ignores; the firmware image and the board's NVS also hold the password, in plain text. The board needs a 2.4 GHz network. At startup it prints its address:

```
Pumptron controller (ESP32-S3) at 192.168.0.241, UDP 5021; GUI at 192.168.0.123:5020
On the PC: pumptron_gui --udp 192.168.0.241
```

Then on the PC run `python run_pumptron.py --udp 192.168.0.241`. It opens the GUI and [`dmq-spy`](#monitoring-with-dmq-spy), which shows the traffic both ways: the GUI's commands (`pump/cmd`) and the board's telemetry (10 Hz), status and alarms. The board reports to `dmq-spy` itself too, as sender `Controller` (DelegateMQ's `SpyReporter` on its own thread, `CONFIG_APP_SPY` in menuconfig, on by default), so each message shows from both ends. Its log lines go there too (`dmq::databus::SpyLogSink`): the pump's state changes, commands, E-STOPs and alarms show as `log/INF/Pump`, `log/WRN/Pump` and so on, and the library's own warnings under their component's tag, besides the board's serial console. It also opens [`dmq-monitor` and `dmq-thread`](#monitoring-with-dmq-monitor-and-dmq-thread): the board reports its node, link health and threads to them too (`CONFIG_APP_MONITOR`). `--no-tools` leaves all three consoles out; `pumptron_gui --udp 192.168.0.241` runs the GUI alone. Windows Firewall asks the first time whether `pumptron_gui` may receive on the network: allow it on private networks, or nothing from the board arrives.

The board's hardware (`Esp32Board.h`):

| `IBoard` | ESP32-S3-DevKitC-1 |
|:---|:---|
| Ambient temperature | The chip's internal temperature sensor (the die, a few °C above the room, like the F4's) |
| Vibration | None: the board has no accelerometer, so only the pump model's vibration shows. An I²C accelerometer would plug in here |
| Local E-STOP | The **BOOT** button (GPIO 0) |
| Indicators | The one RGB LED (WS2812, GPIO 38): **red** fault, **green** priming or running, **amber** powered and idle, blinking off while the link is degraded. No activity blink |

**Threads and cores.** The ESP32-S3 has two cores. `dmq::os::Thread::SetCoreAffinity()` and `NetworkNode::SetCoreAffinity()` pin a thread to one (ESP-IDF's `xTaskCreatePinnedToCore()`), before the thread starts. `main.cpp` keeps the network on core 0, with ESP-IDF's Wi-Fi and TCP/IP tasks it works with, and gives the pump's control loop core 1 to itself, so Wi-Fi bursts never delay a control tick. One second after startup it prints the task table (`uxTaskGetSystemState()`), with ESP-IDF's own tasks:

```
Task             Prio  Core Stack free
main                6     0       5704
ThreadMonitor       3     0       4872
Pump                4     1       5380
SpyReporter         2     0       5656
NodeReporter        2     0       6524
Controller_Netw     5     0       6448
wifi               23     0       3472
tiT                18   any       2004
...
```

| Thread | Core | Does |
|:---|:---|:---|
| `Pump` (`PumpController`) | 1 | Priority 4: the state machine and the pump model, every 50 ms; publishes telemetry (10 Hz), status, alarms, heartbeats |
| `Controller_NetworkThread` (`NetworkNode`) | 0 | Priority 5: receives commands and heartbeats from the GUI, sends to it, ACKs and retries RELIABLE messages |
| `SpyReporter` | 0 | Priority 2, below the application: sends every DataBus message to `dmq-spy` (`CONFIG_APP_SPY`) |
| `NodeReporter` | 0 | Priority 2: heartbeat and link health to `dmq-monitor`, thread statistics to `dmq-thread` (`CONFIG_APP_MONITOR`) |
| `ThreadMonitor` | 0 | Priority 3: every 2 s, publishes the queue depth and dispatch latency of `Pump`, the link and both reporters (`CONFIG_APP_MONITOR`) |
| `main` (`app_main`) | 0 | Priority 6: the platform loop, `Timer::ProcessTimers()` every 10 ms (the pump's timers, the link's receive poll), the thread watchdog, and the ESP-IDF task watchdog |

Every application thread is below ESP-IDF's Wi-Fi (23) and TCP/IP (`tiT`, 18) tasks, which it sends through, and below `main`, which drives the timers and the watchdogs. A thread the application gives no priority, `ThreadMonitor`'s, takes `DMQ_FREERTOS_THREAD_PRIORITY` (3, set in `main/CMakeLists.txt`); the library's default, `configMAX_PRIORITIES - 2`, is 23 on ESP-IDF. The link's thread is raised to 5 once it starts.

If the board can't join the network within 30 s (the access point is down or out of range, or the password is wrong), it restarts 10 s later and tries again, so it comes up by itself once the network is back. With no SSID set it stops and says how to set one.

The task watchdog (TWDT) watches the `main` loop, as the F4's IWDG does, and resets the board if it stops. The F4's crash dumps (`CoreDump.cpp`) are F4-only; ESP-IDF prints its own panic backtrace on the console.

Measured: 887 KB of flash (the 1.5 MB app partition, `-Os`), 58 KB of static RAM. Of that, the spy reporter and the stringifiers are 15 KB and 4 KB; the node reporter, `ThreadMonitor` and the per-thread statistics (`DMQ_DATABUS_TOOLS`, which times every dispatch) 32 KB and 6 KB. The self-test passes over Wi-Fi with every step on time, the controller clock at 1.00× real time, and no retries.

### NUCLEO-H755ZI-Q Firmware

On an ST **NUCLEO-H755ZI-Q** (STM32H755: a Cortex-M7 at 400 MHz and a Cortex-M4 at 200 MHz) the two cores split the work the way a dual-core product would: the **M4 runs the pump controller**, the same code as on the other targets, with the core to itself; the **M7 is the gateway** to the GUI, over **Ethernet**. They talk through DelegateMQ over shared memory, so to the GUI the board is the controller, and to the controller the M7 is the GUI. Each core runs its own FreeRTOS.

```
GUI (PC) <--UDP/Ethernet--> M7 gateway <--shared memory (SRAM4)--> M4 controller
```

- **M4** (`controller/platform/h755/cm4/`): `PumpController` and `H755Board`, linked to the M7 by `dmq::databus::LinkNode` over `ShmRingTransport` instead of RS-232: `ConfigureControllerLink()`, as on the F4.
- **M7** (`cm7/`): Ethernet and lwIP 2.2 (an address from DHCP), and two links, each wired with `Delivery::RELAY` so a topic from one goes out the other: to the M4 as the GUI wires its link (`ConfigureGuiLink()`), to the GUI as the controller wires its link (`ConfigureControllerLink()`, a UDP `NetworkNode`). The GUI's `GetStatus` request is served on the M7 by asking the M4 (`ServiceLink::Request()`), so the answer is the controller's.
- **Shared memory** (`common/Shared.h`): the link's rings in SRAM4 (the D3 domain both cores reach; the M7's MPU makes it non-cacheable), and each core wakes the other with a hardware semaphore interrupt (`dmq::transport::Stm32HsemSignal`), so neither polls. The M4 has no console of its own: its `printf()` output goes into a ring there, and the M7 prints it, each line marked `[M4]`. A fault on the M4 is recorded there too and printed by the M7. The link is the one `boards/stm32h755-nucleo` checks on its own (a 77 µs round trip).
- **Supervision**: the shared-memory link runs heartbeats of its own, as every other link does (`SetHeartbeat()` on both ends). ACKs are per hop: a GUI command is ACKed by the M7, so only the M7 sees it fail on the way to the M4. While the link to the M4 is down, or for 10 s after it fails a delivery, drops a frame or backs up, the M7 raises its own alarm to the GUI, `CONTROLLER_LINK_DEGRADED` (shown as `GATEWAY-CONTROLLER LINK DEGRADED`), and sends it again when the GUI asks for the active alarms.
- **Hardware watchdogs**: each core's platform loop refreshes its own independent watchdog (IWDG1 on the M7, IWDG2 on the M4, 2 s) after `Thread::WatchdogCheckAll()`, as the F4's does. A hung loop, or a core halted by a fault, resets the chip. The M7 then reports which watchdog fired, and the fault the M4 recorded before the reset. Both watchdogs stop while a debugger halts the core.
- **Tools**, as on the ESP32-S3: the M7 reports every DataBus message it relays (both ways) to `dmq-spy`, as sender `Gateway`, and its node, both links' health and its threads to `dmq-monitor` and `dmq-thread`. The M4's threads (`Pump`, `LinkTx`) show in `dmq-thread` too, as node `Controller`: its `ThreadMonitor` sends their statistics to the M7 over the shared-memory link (topic `m4/ThreadStats`), and the M7 names them and passes them on, as the M4 has no network.

```bash
cmake -S controller/platform/h755 -B build/h755 -G Ninja -DPUMPTRON_GUI_ADDRESS=<the PC's address>
cmake --build build/h755
```

It needs the Arm GNU Toolchain, Ninja and the STM32Cube FW_H7 package (as `boards/stm32h755-nucleo`). `PUMPTRON_GUI_ADDRESS` is the PC that runs the GUI and `dmq-spy`: the M7 sends there. Plug the board's Ethernet port into the PC's network, flash both cores, and watch the console on the ST-LINK's virtual COM port (115200):

```bash
STM32_Programmer_CLI -c port=SWD sn=<ST-LINK serial> mode=UR -w build/h755/pumptron_h755_cm7.elf -v -w build/h755/pumptron_h755_cm4.elf -v -hardRst
```

```
Pumptron (NUCLEO-H755ZI-Q): gateway on the Cortex-M7, controller on the Cortex-M4
Ethernet: link up, 100 Mbit/s, full duplex
Ethernet: address 192.168.0.69 (DHCP)
SpyReporter: DataBus traffic to dmq-spy at 192.168.0.79:9999
NodeReporter: to dmq-monitor and dmq-thread at 239.1.1.1:9998
Pumptron gateway (NUCLEO-H755ZI-Q) at 192.168.0.69, UDP 5021; GUI at 192.168.0.79:5020
On the PC: pumptron_gui --udp 192.168.0.69
[M4] Pumptron controller (NUCLEO-H755ZI-Q (Cortex-M4)) running, linked to the Cortex-M7
[M4] [INF] Pump: -> IDLE
```

Then on the PC: `python run_pumptron.py --udp 192.168.0.69`, as for the ESP32-S3. With the cable out every send fails, so the gateway prints the first failed send and then every 100th; `link to GUI DOWN` / `UP` report the outage. `sn=` picks the board's ST-LINK when another board's is connected too (`STM32_Programmer_CLI -l st-link` lists them). After an OpenOCD session on this board, STM32CubeProgrammer has failed to erase the flash; OpenOCD flashed fine then: `openocd -c "adapter serial <sn>" -f board/st_nucleo_h745zi.cfg -c "init; reset halt; program build/h755/pumptron_h755_cm7.elf verify; program build/h755/pumptron_h755_cm4.elf verify; reset run; shutdown"`.

The board's hardware (`cm4/H755Board.h`):

| `IBoard` | NUCLEO-H755ZI-Q |
|:---|:---|
| Ambient temperature | The chip's temperature sensor on ADC3. Its factory calibration is in system memory, which the M4 can't read (a bus fault): the M7 copies it into the shared memory at boot |
| Vibration | None: the board has no accelerometer, so only the pump model's vibration shows |
| Local E-STOP | The blue **B1** user button (PC13) |
| Indicators | **LD1** (green) running, **LD3** (red) fault, **LD2** (yellow) powered, blinking while the link is degraded. No activity LED. The M7 leaves the LEDs to the M4 |

The M7 sets up every pin, the M4's included, before it releases the M4 (`cm7/system.c`): the M4's LEDs and button share GPIO ports with the Ethernet pins, and setting up a pin is a read-modify-write of its port's registers, with no lock between the cores. After that, each core only writes a port's set/reset register or reads its input register, which is safe from both.

The Ethernet driver (`cm7/ethernetif.c`) is ST's zero-copy one for the NUCLEO-H723ZG (same PHY, the LAN8742, same pins), on plain FreeRTOS and upstream lwIP. Its DMA descriptors and receive buffers are in the last 32 KB of the M7's AXI SRAM, which the MPU makes non-cacheable; outgoing frames are cleaned from the data cache before the DMA reads them. ST's examples put that memory in the D2 SRAM, which is the M4's here.

Measured: the M7 263 KB of flash and 297 KB of RAM (with a 192 KB FreeRTOS heap and lwIP's 32 KB), the M4 185 KB and 152 KB (a 128 KB heap). The self-test passes over Ethernet, through both cores: every step on time, `GetStatus` answered by the M4 in 12 to 32 ms, no retries.

---

## Running

### `run_pumptron.py`

```bash
python run_pumptron.py                         # simulation: controller + GUI, each in its own terminal
python run_pumptron.py --serial COM5           # hardware: GUI only, talking to the flashed board
python run_pumptron.py --udp 192.168.0.241     # ESP32-S3 or NUCLEO-H755: GUI + dmq-spy, dmq-monitor, dmq-thread
python run_pumptron.py --monitor               # any mode: also open dmq-monitor and dmq-thread
python run_pumptron.py --selftest              # simulation, headless end-to-end check
python run_pumptron.py --serial COM5 --selftest
```

Options: `--baud <rate>` (default 115200), `--config Debug|Release` (default: whichever is built), and `--spy` / `--plotjuggler` (see [Monitoring with dmq-spy](#monitoring-with-dmq-spy)).

### Hardware

**What you need**

| Item | Notes |
|:---|:---|
| **STM32F407G-DISC1** Discovery kit | ST's current order code (Active); replaces the original STM32F4DISCOVERY. Both work: the BSP detects the LIS3DSH or older LIS302DL accelerometer at startup. |
| **3.3 V USB-UART adapter** (recommended) | Any FTDI, CP2102 or CH340 type adapter with 3.3 V logic levels. |
| *or* **STM32F4DIS-BB** base board + null-modem cable | Provides an RS-232 DB9 on USART6. Discontinued (Embest/element14); only use it if you already have one. |
| Mini-USB cable | Power plus the on-board ST-LINK for flashing and debugging. |

**Wiring (USB-UART adapter)**

| Adapter | Discovery board |
|:---|:---|
| TX | **PC7** (USART6 RX) |
| RX | **PC6** (USART6 TX) |
| GND | **GND** |

Cross TX to RX, leave the adapter's VCC unconnected (the board is powered over mini-USB), and **never** connect true RS-232 voltage levels directly to the pins. With the base board instead, mount the Discovery on it and connect its DB9 to the PC with a null-modem cable. Either way the link is 115200 8N1 and appears on the PC as a COM or tty port, so no firmware or GUI changes are needed.

**Run**

1. Flash `pumptron_f4.elf` (see *Flashing and Debugging*). The orange LED turns on and the blue LED starts blinking.
2. Run `python run_pumptron.py --serial <port>`, or start the GUI directly:
   ```bash
   pumptron_gui --serial COM5          # Windows
   pumptron_gui --serial /dev/ttyUSB0  # Linux
   ```
   Run `pumptron_gui` with no arguments to list the serial ports it can see. On Linux, `--serial` needs libserialport (`libserialport-dev`, or a build in `external/libserialport/`); without it the GUI builds UDP-only.
3. Optionally check the link first with `python run_pumptron.py --serial <port> --selftest`.

### Simulator (No Board)

Run `python run_pumptron.py`, or start `pumptron_controller` and `pumptron_gui --udp` in separate terminals.

> **Simulator clock speed.** The FreeRTOS Win32 port simulates each tick with `Sleep(1)`, so simulated time runs at about **0.5× real time** on Windows. Priming, ramps and heartbeats look about 2× slower than on the board.
>
> Windows 11 ignores a process's 1 ms timer request while its window is hidden behind other windows or minimized. The tick then takes about 15.6 ms, and the simulated clock drops to about **0.065×**, so the pump looks stuck in PRIMING and the self-test fails. The simulator mains opt out of this with `SetProcessInformation(ProcessPowerThrottling, PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION)` (`KeepFullSpeedInBackground()`). Builds from before that change speed up again when the console is brought to the front.
>
> The controller's tasks also make real Windows calls (UDP sockets, console output), which the FreeRTOS Win32 port documents as unsafe. Console output is serialized through a FreeRTOS mutex (`controller/util/Logger.h`, the same approach as Cellutron). If a run still looks frozen with its console in front, restart the controller. The STM32F4 hardware target does not use this port.

### Controls

| Key | Action |
|:---|:---|
| `s` / `t` | START / STOP |
| `e` | E-STOP |
| `r` | RESET a latched fault |
| `+` / `-` | Setpoint ±100 RPM (or drag the slider) |
| `q` / `Esc` | Quit |

The on-screen buttons can also be used with Tab/arrow keys and Enter, or with the mouse.

While the screen runs, the GUI's log lines (`DMQ_LOG_*`: the link, the library) go to the Events pane, warnings and errors only, as the full-screen UI owns the console. The self-test prints them to stdout.

### Self-Test

`--selftest` replaces the UI with a scripted operator. It drives start, speed changes, stop, E-STOP and reset, and simulates a lost GUI heartbeat, then verifies every status, telemetry and alarm reply. It exits 0 on success.

```bash
python run_pumptron.py --selftest                 # simulator
python run_pumptron.py --serial COM5 --selftest   # real board
```

It measures the controller's clock against wall time first and scales its timeouts to match, so a steady half-speed simulator still passes. It fails if the simulator clock stalls (see Simulator clock speed above). On the STM32F4 board over the serial link it passes every step, with the controller clock at 1.00× real time and no retries.

### Monitoring with dmq-spy

The GUI reports to `dmq-spy` for every controller, and the ESP32-S3 controller also reports itself (the F4 has no network connection). Every message the GUI receives from the controller is re-published on the GUI's own DataBus, and `--spy` mirrors that bus to [`dmq-spy`](../../tools/TOOLS.md) over UDP. You see the controller's traffic without touching the firmware, over serial or the simulator link alike.

```bash
python run_pumptron.py --serial COM5 --spy           # GUI + dmq-spy window
python run_pumptron.py --udp 192.168.0.241           # ESP32-S3: all three consoles open by default (--no-tools to skip)
python run_pumptron.py --serial COM5 --plotjuggler   # same, plus live plots in PlotJuggler
```

`--plotjuggler` also forwards numeric values to PlotJuggler's UDP Server (port 9870, protocol JSON). Telemetry is stringified as `rpm=… flow=… pressure=… temp=… vib=…`, so each field plots as its own series (`GUI/pump/telemetry/rpm`, …). See [Live Plots in PlotJuggler](../../tools/TOOLS.md#live-plots-in-plotjuggler).

<img src="pumptron_plotjuggler.png" width="1000" alt="PlotJuggler plotting live Pumptron telemetry (RPM, flow) forwarded by dmq-spy --plotjuggler">

In PlotJuggler's Timeseries List, series are nested under the sender (`GUI`, and with the ESP32-S3 also `Controller`, the board's own copy) and topic path — expand `GUI` → `pump` → `telemetry`/`status` to find `rpm`, `flow`, `pressure`, `temp`, `vib`, `sp`, then drag one onto the plot. `timestamp` is metadata for the X-axis, not a series to plot itself.

Running the GUI directly: `pumptron_gui --serial COM5 --spy`, or `--spy-address <host:port>` to send to a `dmq-spy` on another machine or port.

Things to know:
- **Only traffic that crosses the link is visible.** Topics the controller keeps to itself never reach the GUI. `common/util/Topology.h` lists what is sent.
- **With the F4 or the simulator, every message shows sender `GUI`.** Spy sees the GUI's copy of each message, with the GUI's timestamps, taken when it re-publishes each message, so they don't show the controller's own timing or the link's delay.
- **With the ESP32-S3, each message shows twice:** once from `Controller`, the board's own copy with its own clock, and once from `GUI`. The board's heartbeat arrives exactly every 500 ms in its own timestamps, the GUI's copy 470-530 ms apart: the difference is the Wi-Fi link's jitter. The two clocks aren't synchronized, so compare the spacing within each sender, not times across them.
- **Only one `dmq-spy` can listen on port 9999.** Close any other copy first.

### Monitoring with dmq-monitor and dmq-thread

`--monitor` makes the GUI report its node to [`dmq-monitor`](../../tools/TOOLS.md#dmq-monitor--node-monitor-console) (heartbeat, message count, topics, and the link's health: ACK timeouts, abandoned messages, backlog) and its threads to [`dmq-thread`](../../tools/TOOLS.md#dmq-thread--thread-monitor-console) (queue depth and dispatch latency of `GUI_System` and the link's threads). Both consoles listen on port 9998 on the multicast group 239.1.1.1, so the GUI sends there.

```bash
python run_pumptron.py --monitor                     # simulator, with dmq-monitor and dmq-thread
python run_pumptron.py --udp 192.168.0.241           # ESP32-S3: opens them by default
```

The ESP32-S3 controller reports itself too (`CONFIG_APP_MONITOR`, on by default): `dmq-monitor` shows a `Controller` node with the board's own view of its link to the GUI, and `dmq-thread` shows `Pump`, `Controller_NetworkThread`, `SpyReporter` and `NodeReporter` with the board's address. The F4 and the simulator controller don't report; only the GUI's node and threads show.

### MQTT Gateway

`--mqtt` puts the pump on an MQTT broker as JSON, so any MQTT client can watch it, and with `--mqtt-control`, run it. MQTT Explorer or `mosquitto_sub` work directly; dashboard tools such as Node-RED, Home Assistant and Grafana need their own MQTT setup (see [Using MQTT Tools](../../tools/TOOLS.md#using-mqtt-tools)). The controller doesn't talk MQTT itself (the F4 has no network connection); the GUI is the gateway. It already re-publishes everything the controller sends on its own DataBus, and `MqttBridge` ([`tools/bridge`](../../tools/TOOLS.md#json-bridges--jsontopics-and-mqttbridge)) forwards chosen topics as JSON.

```bash
python run_pumptron.py --serial COM5 --mqtt                          # broker tcp://127.0.0.1:1883
python run_pumptron.py --serial COM5 --mqtt tcp://192.168.1.10:1883 --mqtt-control
```

Running the GUI directly: `pumptron_gui --serial COM5 --mqtt <broker-uri> [--mqtt-prefix <name>] [--mqtt-control]`.

| MQTT topic (default prefix `pumptron`) | Payload |
|------|---------|
| `pumptron/pump/status` (retained) | `{"state":"RUNNING","setpoint":1500,"fault":"NONE"}` |
| `pumptron/pump/telemetry` | `{"rpm":1500,"flow":30.00,"pressure":1.200,"motorTemp":41.2,"ambientTemp":24.0,"vibration":0.050}` |
| `pumptron/pump/alarm` | `{"code":"OVER_TEMP","text":"OVER-TEMP TRIP","severity":"FAULT","active":true}` (`code` is a stable identifier to match on; `text` is for display) |
| `pumptron/online` (retained) | `true` while the GUI is connected; `false` on exit, or via Last Will if it dies |
| `pumptron/pump/cmd/set` (with `--mqtt-control`) | `{"command":"START"}`, `{"command":"SET_SPEED","rpm":1200}`, `STOP`, `ESTOP`, `RESET`, `QUERY` |

Commands from MQTT go to the controller exactly like the GUI's own buttons: over the link, reliably, with the same setpoint limits (500–3000 RPM). Anything else is rejected and noted in the Events pane.

Things to know:
- **`--mqtt-control` is a remote control path into the pump.** Without it the gateway is read-only. Enable it only on a broker you trust. The gateway uses plain TCP with no authentication or TLS.
- **The pump's queue faults when full** (`dmq::os::FullPolicy::FAULT` on the `Pump` thread), on purpose: a pump that can't keep up with its own control loop is a fault, and the watchdogs turn it into a reset. Commands from MQTT pass through the GUI and the link, whose queue and ACKs pace them, so commands at an operator's rate don't fill it. A client that floods `<prefix>/pump/cmd/set` could: another reason to enable `--mqtt-control` only on a broker you trust.
- **The GUI must be running** for the gateway to work. It's an interactive app; an unattended gateway would need a headless mode (not built yet).
- **A status is always available.** It's retained at the broker, and re-published when the broker connection is restored, so a dashboard that connects late still shows the current state.
- **Broker:** any MQTT 3.1.1 broker. [Mosquitto](https://mosquitto.org/) is the usual choice for a local one.

---

## Crash Dumps

Any crash on the F4 stores a small core dump in RAM that survives reset, then resets the board immediately. A crash here means any of:

- a `DMQ_ASSERT` or `BAD_ALLOC` (file and line)
- a hardware exception: HardFault, MemManage, BusFault or UsageFault
- a thread watchdog timeout (names the thread that stopped responding, with its own registers and call stack)
- a FreeRTOS `configASSERT`, stack overflow (names the task) or heap exhaustion

**What happens next**

1. The fault handler writes the crash record to a `.noinit` RAM section, which the startup code never clears, and calls `NVIC_SystemReset()`. It takes no locks, uses no heap and makes no `printf` calls, so it works even with a corrupted heap or stack.
2. On the next boot the red LED blinks fast for 3 s: a crash was detected.
3. Once the GUI connects (its first heartbeat arrives), the controller publishes a `CoreDumpMsg` on `sys/coredump` (RELIABLE).
4. The GUI writes `dump_YYYYMMDD_HHMMSS.txt` to its working directory and logs the file name in the Events pane. When started with `run_pumptron.py`, that directory is `build/bin/<config>/`.
5. The controller clears the stored record only after the GUI ACKs the message. If delivery fails, it resends on the next heartbeat.

**What a dump contains**

| Field | Contents |
|:---|:---|
| Type | Assertion, hardware exception, thread watchdog or FreeRTOS fault |
| File / Line, Exception, Unresponsive thread, Task | Depends on the type: where the fault was raised. A thread watchdog dump also gives how long the thread had not responded |
| Active context | What was running at the time of the fault: a task name, `ISR <n>`, or `main` before the scheduler started. A thread watchdog dump shows a *captured context* instead: the unresponsive thread, where it was last switched out |
| Uptime at crash, Crash number | Time since boot when the fault hit, and a count of crashes since power-up. They make every crash distinct, so the GUI can tell a resend of the same dump (skipped, with an Events entry) from a new crash that happens to be identical, such as the button test |
| Build ID | GNU build ID of the firmware that crashed, so the dump can be matched to the exact `pumptron_f4.elf` |
| R0–R3, R12, LR, PC, xPSR | Hardware exceptions: the registers the CPU stacked on entry. Thread watchdog: the unresponsive thread's registers, as FreeRTOS saved them when it was switched out |
| CFSR, HFSR, MMFAR, BFAR | Hardware exceptions only: fault status registers, with the set bits named (`UNDEFINSTR`, `PRECISERR`, …). MMFAR/BFAR are shown only when valid |
| Call stack | Up to 12 addresses, innermost first: the faulting PC (if in flash), then return addresses found by scanning the active stack. A word counts as a return address only if it directly follows a `BL`/`BLX` instruction |

**Try it:** hold the blue button for 5 s. `F4Board::IsLocalStopPressed()` executes an undefined instruction from the Pump thread, which raises a UsageFault.

To try a thread watchdog dump instead, build the firmware with `-DPUMPTRON_TEST_HANG=ON`: the same button hold makes the Pump thread spin forever. About 10 s later (`WATCHDOG_TIMEOUT`) the thread watchdog catches it and the board resets. The dump names the Pump thread, gives how long it had not responded, and its PC and call stack decode to `TriggerTestFault()`, called from `F4Board::IsLocalStopPressed()` and `PumpController::OnControlTick()`, where the thread was stuck.

**Sample dump** (from the button test):

```text
Pumptron controller core dump
Received: 2026-09-25 08:36:26
Type: Hardware exception
Exception: UsageFault (vector 6)
Active context: Pump
Build ID: 19adab3c919fca2dc3ff11

R0: 0x00001388
R1: 0x00000001
R2: 0x00000000
R3: 0x00001387
R12: 0x00000000
LR: 0x08015481
PC: 0x0801543c
xPSR: 0x21000000
CFSR: 0x00010000  UNDEFINSTR
HFSR: 0x00000000  -

Call stack (innermost first):
  0: 0x0801543d  (PC)
  1: 0x08015481
  2: 0x0801c337
  3: 0x080182eb
  4: 0x0801830f
  5: 0x08003aad
  6: 0x08003ab9
  7: 0x080073f5
  8: 0x08007425
  9: 0x0800f08b
  10: 0x080146a9
  11: 0x0801470f

Decode (with the pumptron_f4.elf whose build ID matches):
  arm-none-eabi-addr2line -f -C -p -e pumptron_f4.elf 0x0801543c 0x0801547f 0x0801c335 0x080182e9 0x0801830d 0x08003aab 0x08003ab7 0x080073f3 0x08007423 0x0800f089 0x080146a7 0x0801470d
```

**Decoding**

1. Check that the build ID matches the image you are decoding against:

   ```
   arm-none-eabi-readelf -n build/f4/pumptron_f4.elf
       Build ID: 19adab3c919fca2dc3ff11853dbff465d1404386
   ```

   The dump stores the first 22 hex digits. Keep the `.elf` of any firmware you hand out; without the matching image, the addresses cannot be decoded.

2. Run the `addr2line` command from the end of the dump. The GUI has already adjusted each address. The PC is used as is. Each return address becomes `(addr & ~1) - 1`, which clears the Thumb bit and steps back into the call instruction; decoding the address after the call can name the wrong line, or the next function if the callee never returns.

Output for the sample, with paths and template arguments shortened:

```text
pumptron::board::TriggerTestFault() at controller/platform/f4/F4Board.cpp:129
pumptron::board::F4Board::IsLocalStopPressed() at controller/platform/f4/F4Board.cpp:142
pumptron::pump::PumpController::OnControlTick() at controller/pump/PumpController.cpp:146
std::__invoke_impl<void, void (PumpController::*&)(), ...> at bits/invoke.h:74
std::__invoke<void (PumpController::*&)(), ...> at bits/invoke.h:96
dmq::UnicastDelegate<void ()>::operator()() const at delegate/UnicastDelegate.h:77
dmq::util::TimerDelegate::InvokeTarget(std::shared_ptr<dmq::util::DispatchToken>) at extras/util/TimerDelegate.h:174
std::__invoke_impl<void, void (TimerDelegate::*&)(...), ...> at bits/invoke.h:74
std::__invoke<void (TimerDelegate::*&)(...), ...> at bits/invoke.h:96
dmq::DelegateMemberAsync<TimerDelegate, void (std::shared_ptr<DispatchToken>)>::operator()(...) at delegate/DelegateAsync.h:633
std::__invoke_impl<void, void (DelegateMember<TimerDelegate, ...>::*)(...), ...> at bits/invoke.h:74
std::__invoke<void (DelegateMember<TimerDelegate, ...>::*)(...), ...> at bits/invoke.h:96
```

Read it from the bottom up. The Pump thread's control timer fired, and DelegateMQ dispatched it asynchronously to the Pump thread (`DelegateMemberAsync` → `TimerDelegate::InvokeTarget`). The timer called `PumpController::OnControlTick()`, which polled the board button, and `IsLocalStopPressed()` called `TriggerTestFault()`. CFSR `UNDEFINSTR` confirms the cause: an undefined instruction at the PC. The 12-entry limit cut off the outermost frames (the Pump thread's message loop).

**Reading a hardware exception.** CFSR usually names the cause directly. Common ones:

| CFSR bit | Meaning |
|:---|:---|
| `PRECISERR` + `BFARVALID` | Bad data address; BFAR holds it (for example a null or dangling pointer) |
| `DACCVIOL` + `MMARVALID` | MPU/data access violation at MMFAR |
| `UNDEFINSTR` / `INVSTATE` | Executed garbage or an ARM-mode address: a corrupted function pointer or return address |
| `DIVBYZERO`, `UNALIGNED` | Only when trapping is enabled; the CubeIDE debug launch can enable it (Startup tab, exception settings) |
| `STKERR` / `MSTKERR` | Fault while stacking: usually a stack overflow |

HFSR `FORCED` means a lower-priority fault escalated to HardFault; CFSR still has the original cause. HFSR `DEBUGEVT` with a PC in RAM (`0x2000xxxx`) is not an application crash: the debugger's flash loader hit a breakpoint without a debugger attached, typically when flashing a running board. The firmware never executes `BKPT`, so it now resets on a `DEBUGEVT` HardFault without storing a core dump; a dump like this only comes from older firmware.

The implementation is in `controller/platform/f4/CoreDump.cpp`/`CoreDumpReporter.h` and `gui/system/CoreDumpFile.cpp`. It is adapted from [CoreDump](https://github.com/endurodave/CoreDump), which explains the technique in detail.

**Limitations**

- For a thread watchdog timeout, the dump holds the stuck thread's own registers and call stack, read from the context FreeRTOS saved when the thread was switched out. DelegateMQ's watchdog hook (`dmq::os::SetWatchdogHook()`, set in `main.cpp`) stores it before `WatchdogHandler()` resets the board; the handler alone runs in the watchdog checker (the `Startup` task) and could only capture that task's stack. If several threads hang at once, the dump shows the first one reported.
- Only the active thread's stack is captured, not every FreeRTOS task's.
- The stack scan is heuristic. The `BL`/`BLX` check rejects nearly all non-addresses, but a stale return address left behind by an earlier call can still appear.
- Only the first crash is kept until it has been delivered; a second crash before then is not recorded.
- A power cycle loses an undelivered dump. RAM survives a reset, not a power loss.
- A hang that the thread watchdog does not catch ends in an IWDG reset with no dump. The boot log reports `restarted by hardware watchdog`.

**Future expansion: call stacks for all FreeRTOS tasks**

Today only one thread's stack is captured: the active one, or for a thread watchdog dump the stuck one (step 2 below, already done for that case in `CoreDump_StoreHungTask()`). Capturing every task would also show where every other task was blocked at the time of a crash, which is what diagnosing a deadlock or starvation needs. The outline:

1. **Enumerate the tasks from the fault handler.** `uxTaskGetSystemState()`/`vTaskGetInfo()` are not usable there: they suspend the scheduler and enter critical sections, which assert from handler mode on the CM4F port. Instead, set `configINCLUDE_FREERTOS_TASK_C_ADDITIONS_H 1` and add a `freertos_tasks_c_additions.h`. FreeRTOS compiles that header into `tasks.c`, where it can walk the ready, delayed, pending-ready, suspended and waiting-termination lists and read TCB fields at their correct offsets. Set `configRECORD_STACK_HIGH_ADDRESS 1` too, so each TCB records `pxEndOfStack` and each stack scan can stop at that task's exact bounds.
2. **Recover each blocked task's context.** `pxTopOfStack`, which FreeRTOS guarantees is the first TCB member, points at the context saved by PendSV (`GCC/ARM_CM4F/port.c`): r4–r11 and EXC_RETURN, then s16–s31 if EXC_RETURN bit 4 is clear, then the hardware frame (r0–r3, r12, LR, PC, xPSR, plus the FP words). That gives each task's PC (where it was switched out, usually inside a kernel call such as `xQueueReceive`) and its LR. The rest of its stack, up to `pxEndOfStack`, is scanned with the same `BL`/`BLX` filter.
3. **Special cases.** The running task keeps today's live capture, since its saved context is stale. For a fault inside an ISR, the interrupted task's live frame is on the PSP and could be captured from there too, closing today's gap where an ISR fault shows only the main stack. Before the scheduler starts there are no tasks.
4. **Cheap extras per task.** State (Running/Ready/Blocked/Suspended/Deleted, from the list it is on), priority, and the stack high-water mark (untouched `0xA5` fill words from the stack base), which flags a task close to overflowing.
5. **Size.** There are 6 tasks today (Startup, Pump, LinkTx, LinkRx, Tmr Svc, IDLE). At about 80 bytes per task (name, state, high-water mark, 12 addresses), a cap of 8 tasks is about 640 bytes of `.noinit` RAM and about 1 KB on the wire. That still fits in one `CoreDumpMsg`: the F4 send path has no fixed cap, and the GUI's serial receive buffer is 4096 bytes. One message keeps "clear only after the GUI's ACK" simple.
6. **Robustness.** Kernel lists may be corrupt after a crash, and a bad pointer read inside the fault handler locks up the CPU. The IWDG then resets the board and the whole dump is lost. So commit the active-thread record first, with a valid CRC, and then append the task section and recompute the CRC. Check every pointer before reading it (in RAM, aligned), cap every list walk, and check that each list item points back to the list being walked.
7. **Coupling.** The additions header depends on `tasks.c` internals (`pxReadyTasksLists` and so on). Pin it to the kernel version in use (V11.1.0); a kernel upgrade that renames them fails to compile rather than misbehaving.

Changes, all on the F4: `FreeRTOSConfig.h` (the two options), a new `freertos_tasks_c_additions.h` (task walk and context recovery), `CoreDump.cpp` (a tasks section and the two-phase commit), `CoreDumpMsg.h` (a task array), and `gui/system/CoreDumpFile.cpp` (one section and one `addr2line` command per task).

---

## Porting Notes

- **New board.** Implement `board::IBoard` and write a `platform/<board>/main.cpp` that creates the link and calls `ConfigureControllerLink()`. Nothing in `pump/` or `common/` changes. `platform/esp32s3` is the smallest example: a header-only `Esp32Board`, Wi-Fi, and a `main.cpp` of about 100 lines.
- **New link.** Any type with NetworkNode-style `Send<T>()`/`Receive<T>()` works with `Topology.h`.
- **UART error recovery.** `Stm32UartTransport` does not restart interrupt-driven reception after a UART error (overrun, framing, noise). `platform/f4/main.cpp` re-arms it from `HAL_UART_ErrorCallback()`. The frame CRC rejects any frame corrupted by the error.
