# DataBus in a Bare-Metal Super Loop

DataBus with no RTOS, no threads (`DMQ_THREAD_NONE`) and no transport: the modules of one firmware talk only through local topics, so none of them knows about the others.

```
Sensor  --"sensor/temp"-->  Controller  --"fan/cmd"-->  Fan
                 \
                  +-------> Display (subscribes late, rate-limited)
```

The super loop calls the sensor every 100 ms (the 1 ms timer interrupt drives `dmq::Clock`). Each `Publish()` runs its subscribers right there, in the loop, before it returns. The controller turns the fan on above 30 °C and off below 25 °C.

What it checks, then prints `ALL TESTS PASSED` and exits with status 0:

- Every temperature reaches the controller, in order, none skipped or repeated.
- The fan turns on once and off once (hysteresis).
- The display, which subscribes a second after the start, gets the newest temperature at once (QoS `lastValueCache`), then at most one update per 500 ms (QoS `minSeparation`).
- After the display unsubscribes (`ScopedConnection`), only the controller gets new samples.

**Local only.** A remote topic needs a transport and `Participant::ProcessIncoming()` in the loop; `NetworkNode`, `SpyReporter`, `NodeReporter` and request/reply (`ServiceLink`) need a thread port. DataBus is off by default on bare metal: this sample sets `DMQ_DATABUS` `ON`.

Building it first found that DataBus didn't compile without threads: `DeadlineSubscription.h`, which `DelegateMQ.h` includes with DataBus, used `MakeTimerDelegate()`, which needs a thread port. It now takes the no-thread path there.

## Build and Run

It uses the [bare-metal/qemu](../qemu/README.md) sample's targets (startup code, linker script, the 1 ms timer interrupt): `-DBM_TARGET=<name>`, a folder in `../qemu/targets/`.

```shell
cmake -B build-arm-m4 -G Ninja -DBM_TARGET=arm-m4 .
cmake --build build-arm-m4
qemu-system-arm -M mps2-an386 -cpu cortex-m4 -kernel build-arm-m4/delegate_app \
    -nographic -semihosting-config enable=on,target=native
```

`build_all.py` builds and runs the `arm-m4` target (`full_suite.QEMU_TARGET_SAMPLES`).
