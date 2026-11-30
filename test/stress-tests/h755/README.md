# NUCLEO-H755ZI-Q Comms Stress Test (Windows/Linux <-> Cortex-M7 <-> Cortex-M4)

Standalone full-speed DelegateMQ DataBus & transport stress test across all three nodes:

```text
Host (Windows/Linux)  <==[Ethernet UDP]==>  Cortex-M7 (400 MHz, lwIP + FreeRTOS)  <==[SRAM4 ShmRing + HSEM]==>  Cortex-M4 (200 MHz, FreeRTOS)
```

> Not hooked into the main repository CMakeLists or CI yet — build and run directly from this directory.

## How It Works

1. **Dynamic session handshake (`StressControl` / `StressControlAck`):**
   - The host auto-detects its local IPv4 route to the board and sends `CMD_START` over UDP (`port 5050`).
   - Cortex-M7 dynamically opens its UDP reply socket to the host (`port 5051`) and forwards `CMD_START` to Cortex-M4 over SRAM4 shared memory (`ShmRingTransport<16, 256>` + HSEM doorbell interrupts).
   - Cortex-M4 resets its counters and returns `StressControlAck` back through M7 to the host.
2. **Full-speed self-regulating pipeline (backpressure at every layer):**
   - **Host:** Multiple publisher threads push `StressPacket` through `DataBus` -> `Participant` (`SetSendThread` with `FullPolicy::TIMEOUT`) -> `UdpTransport` at full speed (no sleeps), regulated by an **AIMD adaptive sliding window** (`[1 .. maxWindow]`):
     - Ramps window up (`+1`) while replies return cleanly.
     - Trims window (`-1`) when M7 or M4 flags internal SHM/UDP/queue backpressure (`FLAG_M7_BACKPRESSURE` / `FLAG_M4_BACKPRESSURE`).
     - Reclaims lost credits on packet timeout and halves the window (multiplicative decrease) if a UDP packet drops.
   - **Cortex-M7 (Gateway):** Dedicated `UdpRx` and `ShmRx` tasks dispatch onto `M7ToM4` and `M7ToHost` `dmq::os::Thread` workers (`FullPolicy::TIMEOUT`, queue depth 16). `BackpressureShmTransport` yields and retries on `SHM_ERR_RING_FULL`, and `BackpressureUdpTransport` retries on transient lwIP buffer exhaustion.
   - **Cortex-M4 (Worker):** `ShmRx` sleeps on `HSEM1_IRQn`, dispatches onto `M4Work` (`FullPolicy::TIMEOUT`, queue depth 16), verifies the Ping FNV-1a checksum, **XORs all 64 payload bytes with `0xA5`**, recomputes the checksum, stamps M4 counters, and sends Pong back through `BackpressureShmTransport` + `HSEM2_IRQn`.
3. **End-to-end verification:** The host checks that every returned packet was stamped by both M7 and M4, matches the XOR-transformed 64-byte pattern, and passes FNV-1a checksum verification, printing 1-second progress lines and a final report with M7/M4 counters.

## Build & Run (Windows)

```powershell
# 1. Build dual-core H755 firmware (Cortex-M7 + Cortex-M4)
cmake -S test/stress-tests/h755/firmware -B test/stress-tests/h755/build-fw -G Ninja
cmake --build test/stress-tests/h755/build-fw

# 2. Build Windows host app
cmake -S test/stress-tests/h755/host -B test/stress-tests/h755/build-host
cmake --build test/stress-tests/h755/build-host --config Release

# 3. Flash both cores, read DHCP IP from ST-LINK VCP, and run 30s stress test
python test/stress-tests/h755/run.py --duration 30
```

Or run the host directly against an already-flashed board:

```powershell
.\test\stress-tests\h755\build-host\Release\h755_stress_host.exe --board 192.168.0.69 --duration 30
```
