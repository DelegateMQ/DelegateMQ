# ESP32-S3-DevKitC-1 Comms + Dual-Core SMP + Hardware ISR Stress Test

Standalone full-speed stress test exercising DelegateMQ across a **Windows/Linux Host** and both cores of an **ESP32-S3-DevKitC-1 (N8R8)** simultaneously:

```
Host (Win32/Linux UDP)
  <==> ESP32-S3 Core 0: NetRx task + NetTx thread (Wi-Fi lwIP UDP + DataBus)
  <==> ESP32-S3 Core 1: Worker1A + Worker1B threads (SetCoreAffinity(1<<1))
                        + 1 kHz ESP_TIMER_ISR -> IsrDelegate + SpscRing -> IsrDrain/IsrWorker
```

## What It Stresses
- **Wi-Fi UDP DataBus round-trips** at full sustainable speed with AIMD sliding-window flow control (`[1..maxWindow]`), `FullPolicy::TIMEOUT` queue backpressure, and `BackpressureUdpTransport` retry/backoff on transient lwIP TX exhaustion.
- **Dual-core FreeRTOS SMP contention** across Core 0 (`NetRx`/`NetTx`) and Core 1 (`Worker1A`/`Worker1B`/`IsrWorker`) sharing `DataBus`, `DMQ_ALLOCATOR` (`xallocator`), `dmq::Mutex`, and `std::shared_ptr` refcounts.
- **Real 1 kHz hardware timer interrupt (`ESP_TIMER_ISR`)** posting concurrently via `dmq::util::IsrDelegate` (`FreeRTOSCriticalSection` `portMUX_TYPE` spinlock) and lock-free `dmq::util::SpscRing<uint32_t, 64>`, verifying monotonic order, true ISR context (`xPortInIsrContext()`), and Core 1 affinity under load.
- **Health & leak telemetry:** Reports heap free/min, `xallocator` peak bytes, minimum per-thread stack free, and watches the UART console for any panic/assert/WDT fault.

## Build & Run

1. **Build the host app:**
   ```powershell
   cmake -S test/stress-tests/esp32s3/host -B test/stress-tests/esp32s3/build-host
   cmake --build test/stress-tests/esp32s3/build-host --config Release
   ```

2. **Configure Wi-Fi (never committed — stored in gitignored `firmware/sdkconfig.esp32s3`):**
   - Either run `pio run -t menuconfig` inside `firmware/` (`ESP32-S3 Stress Test` menu), or
   - Pass `--ssid <SSID> --password <PASSWORD>` once to `run.py`, or
   - Let `run.py` reuse your existing local `example/pumptron/controller/platform/esp32s3/sdkconfig.esp32s3` automatically.

3. **Build firmware, flash, and run:**
   ```powershell
   python test/stress-tests/esp32s3/run.py --duration 30
   ```
