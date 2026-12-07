![License MIT](https://img.shields.io/github/license/DelegateMQ/DelegateMQ?color=blue)
[![Ubuntu](https://github.com/DelegateMQ/DelegateMQ/actions/workflows/cmake_ubuntu.yml/badge.svg)](https://github.com/DelegateMQ/DelegateMQ/actions/workflows/cmake_ubuntu.yml)
[![Windows](https://github.com/DelegateMQ/DelegateMQ/actions/workflows/cmake_windows.yml/badge.svg)](https://github.com/DelegateMQ/DelegateMQ/actions/workflows/cmake_windows.yml)
[![PlatformIO](https://github.com/DelegateMQ/DelegateMQ/actions/workflows/platformio.yml/badge.svg)](https://github.com/DelegateMQ/DelegateMQ/actions/workflows/platformio.yml)
![C++17](https://img.shields.io/badge/C%2B%2B-17-blue)
[![Docs](https://img.shields.io/badge/docs-delegatemq.github.io-blue)](https://delegatemq.github.io/DelegateMQ/)
[![PlatformIO Registry](https://badges.registry.platformio.org/packages/endurodave/library/DelegateMQ.svg)](https://registry.platformio.org/libraries/endurodave/DelegateMQ)

# DelegateMQ

**Lightweight C++ messaging middleware: delegates, signals, remote calls and publish/subscribe, from bare metal to the desktop.**

Write a function call once, then choose where it runs: on the calling thread, on a worker thread, or on another processor over a link such as serial, Ethernet, Wi-Fi, CAN, SPI or shared memory. DelegateMQ does the queuing, argument copying and message packing in between, so callbacks, inter-thread messages and inter-processor communication share one type-safe API.

- **Location is configuration.** Moving a handler to another thread or another CPU changes where the delegate is created, not the calling code. Multi-hop systems (PC ⇄ Ethernet ⇄ MCU ⇄ shared memory ⇄ second core) use the same API, with nodes relaying topics between links.
- **Embedded code on the PC.** The same application code runs on Windows or Linux and on the target, so most of a design is built and tested without hardware.
- **Portable.** Bare metal, FreeRTOS, ThreadX, Zephyr and more, Windows and Linux; any transport (UDP, TCP, serial, CAN, SPI, USB, shared memory, MQTT, ...) and any serializer.
- **Built for MCUs.** No external dependencies, works with `-fno-exceptions` and `-fno-rtti`, heap-free with static fixed-block pools and static thread stacks and queues. Bare-metal Cortex-M0 builds fit under 20 KB flash and 1 KB static RAM (`-Os`, including `Signal`, `Timer`, `IsrDelegate` and `SpscRing`).

A C++17 library with a header-only core plus optional components: **delegates and signals** (sync, async, blocking or fire-and-forget), **remote calls (RPC)** between processes and processors, and **DataBus**, DDS-style publish/subscribe with quality-of-service options. Unit-tested, full source, MIT license.

## A Quick Tour

A delegate is a type-safe wrapper around any callable (free function, member function or lambda) that can be stored and invoked later. DelegateMQ lets you invoke it right here or on another thread without changing the calling code:

```cpp
#include "DelegateMQ.h"

void MsgOut(const std::string& msg) { std::cout << msg << std::endl; }

int main()
{
    dmq::os::Thread worker("Worker");
    worker.CreateThread();

    auto sync  = dmq::MakeDelegate(&MsgOut);          // runs on the calling thread
    auto async = dmq::MakeDelegate(&MsgOut, worker);  // runs on the worker thread

    sync("Hello");
    async("Hello");   // same call; DelegateMQ copies the argument across threads

    // A multicast delegate holds any number of delegates with the same signature
    // and invokes them all with one call, each on its own thread
    dmq::MulticastDelegate<void(const std::string&)> multicast;
    multicast += sync;
    multicast += async;
    multicast("Hello all");   // runs MsgOut now on this thread, and queues it to the worker

    // A signal is a thread-safe multicast delegate that hands back a connection.
    // Each ScopedConnection keeps its subscriber attached until it is destroyed.
    dmq::Signal<void(const std::string&)> signal;
    auto connSync  = signal.Connect(sync);
    auto connAsync = signal.Connect(async);
    signal("Hello subscribers");   // calls every connected delegate

    // A timer signals its subscribers when it expires, here on the worker thread.
    // Timers fire when Timer::ProcessTimers() is called periodically.
    dmq::util::Timer timer;
    auto connTimer = timer.OnExpired.Connect(dmq::util::MakeTimerDelegate(
        [] { std::cout << "Timer expired" << std::endl; }, worker));
    timer.Start(std::chrono::milliseconds(100));

    // A remote channel (RPC) sends a call to another process or processor over any
    // transport (UDP, serial, shared memory, ...) using a shared message ID.
    dmq::transport::UdpTransport transport;   // Create(PUB, host, port) omitted
    dmq::serialization::Serializer<void(std::string)> serializer;
    dmq::RemoteChannel<void(std::string)> remote(transport, serializer, /*id=*/1);
    remote("Hello remote");   // serializes and sends; the receiver runs its bound handler

    // The DataBus distributes data by topic name. Publishers and subscribers
    // don't know about each other; each subscriber picks the thread it runs on.
    auto connTemp = dmq::databus::DataBus::Subscribe<float>("sensor/temp",
        [](float temp) { std::cout << "Temperature: " << temp << std::endl; }, &worker);
    dmq::databus::DataBus::Publish<float>("sensor/temp", 21.5f);
}
```

The same call can run in four places. Only where the delegate is created changes:

| The call runs... | Create it with |
| :--- | :--- |
| here, now | `MakeDelegate(&f)` |
| on another thread | `MakeDelegate(&f, thread)` |
| on another thread, waiting for the result | `MakeDelegate(&f, thread, timeout)` |
| in another process or on another processor | `MakeDelegate(&f, id, channel)` |

For a one-page map of every class, port, tool, and configuration macro in the library, see the [**Library Reference**](docs/REFERENCE.md). To pick an OS port, transport, and serializer for your system, see [**Choosing a Configuration**](docs/CHOOSING.md).

# Getting Started

Build and run it in a few commands, on the desktop or on a microcontroller board.

## Quick Start

### Desktop (Windows, Linux)

Clone and build the main delegate application. No third-party libraries needed.

```shell
git clone https://github.com/DelegateMQ/DelegateMQ.git
cd DelegateMQ
cmake -B build
cmake --build build
```

Run the built executable:

```shell
# Windows
build\delegate_app\Debug\delegate_app.exe

# Linux
./build/delegate_app/delegate_app
```

To build and run all the example projects as well, run `build_all.py` from the repository root. It fetches the third-party libraries into `external/`, builds them, then builds and runs every sample and reports pass/fail. Requires Python 3 and Git.

```shell
python3 build_all.py            # --from N resumes at step N
```

### Microcontroller (PlatformIO)

From the clone above, build the example sketch for a board, flash it and watch the serial output. Boards in the example: `esp32dev`, `esp32-c3`, `nucleo_f401re`, `disco_f407vg`, `pico`; `native` runs it on the desktop.

```shell
cd example/platformio/async-delegates
pio run -e esp32dev -t upload -t monitor
```

## Adding DelegateMQ to Your Project

- **CMake:** `FetchContent` or `add_subdirectory()`, then `target_link_libraries(app PRIVATE DelegateMQ::DelegateMQ)`. Options such as `DMQ_THREAD` are set in CMake. See [With CMake](docs/BUILD.md#with-cmake).
- **Without CMake (Keil, IAR, STM32CubeIDE, Makefiles):** add `src/delegate-mq` to the include path, put your options in a `DelegateMQConfig.h`, and compile either `src/DelegateMQ.cpp` or every `.cpp` in `src/delegate-mq`. See [Without CMake](docs/BUILD.md#without-cmake).
- **PlatformIO:** add `lib_deps = endurodave/DelegateMQ@^3.2.0`, enable C++17, and put `DelegateMQConfig.h` in `include/`. See [PlatformIO](example/platformio/PLATFORMIO.md).
- **Claude Code:** `claude plugin install delegatemq --marketplace DelegateMQ/DelegateMQ` installs a skill that points Claude at the [Application Guide](docs/APP-GUIDE.md) and applies its rules when it writes code that uses DelegateMQ.

# Overview

DelegateMQ builds everything on one primitive, the delegate: the same delegate that fires a local callback can also dispatch onto a worker thread or a remote processor.

The OS, transport, and serializer sit behind small pure-virtual interfaces, so underlying technologies swap without changing application logic. DelegateMQ's implementations of those interfaces for each supported OS, transport and serializer form the **DelegateMQ Abstraction Layer** (`src/delegate-mq/port`); only the platform beneath it (OS kernels, network stacks, third-party libraries) is external:

<img src="docs/LayerDiagram.svg" alt="DelegateMQ Layer Diagram"><br>
*DelegateMQ Layer Diagram*

## Delegates

A synchronous delegate (`MakeDelegate(&f)`) calls its target right away, on the calling thread, and needs no OS. An asynchronous delegate runs the call on a thread you choose, with no locking or queue code of your own: fire-and-forget (`MakeDelegate(&f, thread)`, shown in the [Quick Tour](#a-quick-tour)), or blocking until the result comes back, with an optional timeout:

```cpp
// size_t MsgOut(const std::string&) runs on 'thread'; the caller waits up to 1 s for its result
auto asyncWait = dmq::MakeDelegate(&MsgOut, thread, std::chrono::seconds(1));
auto retVal = asyncWait.AsyncInvoke("Hello");
if (retVal.has_value())   // completed within 1 second?
    size_t size = retVal.value();   // MsgOut's return value
```

### Passing Arguments

The two kinds of asynchronous call treat arguments in opposite ways:

* **Async (fire-and-forget)** copies every argument into the message for the target thread, including the data behind pointers and references. The caller returns at once and can change or free its own data; nothing dangles.
* **Async-wait (blocking)** passes arguments as they are, because the caller waits. The target works on the caller's own variables, so out-parameters and return values work.

| Argument | Async | Async-wait |
| :--- | :--- | :--- |
| `T` | copied | passed as is |
| `T&`, `const T&` | the object is copied; the target gets a reference to the copy | the caller's object |
| `T*`, `T**` | the data pointed to is copied; the target gets a pointer to the copy | the caller's data |
| `std::shared_ptr<T>` | shared, not copied: the way to pass large data without a copy | shared |
| `void*` | rejected at compile time (the data behind it can't be copied) | allowed |
| Out-parameters, return value | not written back; no return value | written back; returned |

Each argument gets its own rule, for any number and mix of arguments. By comparison, `std::thread` and `std::async` copy a pointer argument as just the pointer, so the new thread reads the caller's data, which may already be gone, and they can't run a call on a thread you choose. 

Multiple asynchronous delegates can also be stored in a `dmq::MulticastDelegateSafe` container and invoked as a group — a common pattern for completion callbacks, where each registered callback executes on its own target thread:

```cpp
// Asynchronous Callback Pattern (broadcast to all registered callbacks)
dmq::MulticastDelegateSafe<void(int)> onComplete;
onComplete += dmq::MakeDelegate([](int result) {
    // Callback executed on 'thread'
}, thread);
onComplete(123);
```

`dmq::util::AsyncInvoke` reduces a blocking cross-thread call to one line. A common use is making a class thread-safe: each public method marshals its call onto the class's own thread. If the caller is already on that thread, the function runs directly, so there's no self-deadlock:

```cpp
class Database
{
public:
    Database() : m_thread("DbThread") { m_thread.CreateThread(); }

    // Callable from any thread; InternalWrite() always runs on m_thread
    bool Write(const std::string& key, int value) {
        return dmq::util::AsyncInvoke(this, &Database::InternalWrite, m_thread,
                                      dmq::WAIT_INFINITE, key, value);
    }

private:
    bool InternalWrite(const std::string& key, int value);  // no locks needed

    dmq::os::Thread m_thread;
};
```

## Threads

Asynchronous delegates dispatch onto any object that implements the small `dmq::IThread` interface. There are two ways to provide one:

- <b>Use the built-in <code>dmq::os::Thread</code></b> — a ready-made worker thread with its own message queue, available on every supported OS (described below).
- <b>Implement <code>dmq::IThread</code> on your project's existing thread</b> — if your application already has its own thread or event loop (an RTOS task, a GUI loop, a game loop), implement two methods and DelegateMQ dispatches straight onto it. No need to adopt `dmq::os::Thread`. See [dmq::IThread](docs/PORTING.md#dmqithread) for details.

`dmq::os::Thread` is the built-in worker thread. The same class is available on every supported OS, so application code doesn't change between ports. Each thread owns a message queue; high-priority messages (`dmq::Priority::URGENT`) are dispatched ahead of normal ones.

A thread can bound its queue and choose what happens when it fills (`dmq::FullPolicy`), enable a watchdog, run code on the worker at start, exit and idle, and choose how shutdown treats queued messages (`dmq::ExitPolicy`):

```cpp
// Queue limited to 50 messages; when full, drop new messages instead of faulting
dmq::os::Thread worker("Worker", /*maxQueueSize=*/50, dmq::FullPolicy::DROP);

worker.SetStartHandler(dmq::MakeDelegate([] { /* per-thread setup */ }));
worker.SetDroppedHandler(dmq::MakeDelegate([](size_t depth) { /* report the drop */ }));

worker.CreateThread(std::chrono::seconds(2));   // optional watchdog: fault if the thread stalls > 2 s

// ...

worker.ExitThread();                            // runs queued messages first (ExitPolicy::DRAIN)
// worker.ExitThread(dmq::ExitPolicy::DISCARD); // or discard them for a fast shutdown
```

| Policy | Options |
| --- | --- |
| `dmq::FullPolicy` (queue full) | `FAULT` (default) — fault immediately; `DROP` — discard the message; `TIMEOUT` — wait for space, then drop |
| `dmq::ExitPolicy` (`ExitThread()`) | `DRAIN` (default) — run every queued message, then exit; `DISCARD` — finish the running message, cancel the rest |

To start a group of threads together, give each the same optional `dmq::os::StartGate` with `SetStartGate()`: each is created and ready but processes nothing until `gate.Open()`, so no thread runs while others are still being created or wired up. See [Start Gate](docs/PORTING.md#start-gate-synchronized-start).

On hardware, feed the MCU's watchdog right after `Thread::WatchdogCheckAll()` returns, so a hung thread also resets the board, and set a watchdog hook to record which thread hung and where: see [Hardware Watchdog](docs/PORTING.md#hardware-watchdog).

## Signal / Slot

`dmq::Signal<Sig>` is a thread-safe multicast signal. Emit it like a function call; each connected slot receives the call independently. DelegateMQ signals support both synchronous and asynchronous dispatch, meaning slots can be executed in the caller's context or automatically queued onto a target worker thread chosen at connect time. `Connect()` returns a `dmq::ScopedConnection` that auto-disconnects when it goes out of scope — no manual unsubscribe needed.

The signal is a plain class member (no `shared_ptr` or heap needed); the subscriber stores its connection:

```cpp
class Button {
public:
    dmq::Signal<void(int buttonId)> OnPressed;
    void Press(int id) { OnPressed(id); }       // emit to all connected slots
};

class UI {
public:
    UI(Button& btn) {   // HandlePress() runs on m_thread on every Press()
        m_conn = btn.OnPressed.Connect(dmq::MakeDelegate(this, &UI::HandlePress, m_thread));
    }   // no explicit disconnect: m_conn disconnects when UI is destroyed
private:
    void HandlePress(int buttonId);
    dmq::os::Thread m_thread{"UIThread"};       // CreateThread() omitted
    dmq::ScopedConnection m_conn;
};
```

## Timers

`dmq::util::Timer` provides periodic and one-shot callbacks. `OnExpired` is a `dmq::Signal`, so a slot connects the same way as above and can be dispatched onto any worker thread. 

```cpp
dmq::util::Timer heartbeat;
auto conn = heartbeat.OnExpired.Connect(dmq::MakeDelegate([] { /* ... */ }, thread));  // runs on 'thread'

heartbeat.Start(std::chrono::milliseconds(1000));          // periodic
// heartbeat.Start(std::chrono::milliseconds(500), true);  // one-shot

dmq::util::Timer::ProcessTimers();   // call periodically: main loop or RTOS task (an ISR only on bare metal)
```

For a timeout, retry or debounce, `dmq::util::OneShotTimer` does it in one member: `Start(timeout, callback)` runs the callback once on its thread, `Start()` again restarts the countdown, and `Stop()` cancels, even an expiry already queued.

For low power or precise timing, a task can instead sleep until the next timer is due (`Timer::GetNextExpiry()`, woken early by `Timer::SetScheduleChangedHandler()` when a sooner one starts), so the CPU wakes only when a timer fires. 

## Interrupts

An ISR can't call an async delegate: that allocates a message and takes the thread's mutex. `dmq::util::IsrDelegate` splits the call. `Post()` in the ISR only copies the arguments into a fixed ring slot, and `IsrDelegates::ProcessAll()` calls the target later, from a task or the main loop. With an async target, the call then runs on its thread.

```cpp
// Once, in task context: OnButton() runs on controllerThread
dmq::util::IsrDelegate<void(uint32_t)> onButton(
    dmq::MakeDelegate(&controller, &Controller::OnButton, controllerThread));

void EXTI0_IRQHandler() { onButton.Post(GPIOA->IDR); }   // ISR: copy only, no heap or mutex

dmq::util::IsrDelegates::ProcessAll();                     // task or main loop
```

The transports work the same way: a UART, CAN or DMA interrupt fills a ring and wakes the link's task, which sleeps until then (`LinkNode`'s `RecvMode::INTERNAL_BLOCKING`). See [From interrupt to task](docs/PORTING.md#from-interrupt-to-task).

## Fixed-Block Allocator (Optional)

Build with `DMQ_ALLOCATOR` to route all library allocations through a fixed-block pool instead of the heap. This gives deterministic allocation times and no heap fragmentation. Application code can use the same allocator through `dmq::` aliases. Without `DMQ_ALLOCATOR` they fall back to their `std::` equivalents, so the same source builds either way:

```cpp
class SensorMsg
{
    XALLOCATOR   // new/delete use the fixed-block pool
public:
    float value;
};

dmq::xlist<int> readings;                          // std::list with pool allocator
dmq::xmap<int, dmq::xstring> names;                // std::map, std::string equivalents
auto msg = dmq::xmake_shared<SensorMsg>();         // object and control block from the pool
```

`dmq::xset`, `dmq::xqueue`, and others are also available. 

# DataBus (DDS Lite)

`dmq::databus::DataBus` is a type-safe, topic-based publish/subscribe system (similar to a lightweight DDS or MQTT) built on DelegateMQ delegates. It works across local threads and remote network nodes alike. Each subscriber specifies the thread that receives its data, so delivery always lands in the correct thread context with no manual queuing or synchronization.

DataBus creates no internal threads and is small enough for embedded targets, unlike full DDS systems. Quality of Service (QoS) options such as Last Value Cache (LVC) deliver the most recent value to new subscribers immediately.

Remote topics travel over any supported transport — multi-peer UDP (`NetworkNode`) or a point-to-point link such as TCP, UART, CAN, SPI, shared memory or RPMsg (`LinkNode`, which also reports link state, sends heartbeats and reconnects) — using any supported serializer. See [Supported Integrations](#supported-integrations).

Publishing and subscribing are shown in the [Quick Tour](#a-quick-tour). QoS is set per subscription:

```cpp
dmq::databus::QoS qos;
qos.lastValueCache = true;   // a new subscriber gets the last published value immediately
auto conn = dmq::databus::DataBus::Subscribe<int>("status", [](int s) { /* ... */ }, &workerThread, qos);
```

# Remote Delegates

Remote delegates send a function call to another process or processor. The call's arguments are serialized and sent over a transport, and the receiver's handler runs as an ordinary function call. Both sides share a message ID.

```cpp
constexpr dmq::DelegateRemoteId TEMPERATURE_ID = 1;

void OnTemperature(float t) { std::cout << "Temp: " << t << "\n"; }

// --- Receiver: bind a handler to the ID ---
dmq::RemoteChannel<void(float)> rx(transport, serializer);
rx.Bind(OnTemperature, TEMPERATURE_ID);
dispatcher.RegisterEndpoint(TEMPERATURE_ID, rx);

// --- Sender: invoke the channel ---
dmq::RemoteChannel<void(float)> tx(transport, serializer, TEMPERATURE_ID);
tx(25.5f);  // serialized, sent, and runs OnTemperature() on the receiver
```

# Error Handling

DelegateMQ separates **hard faults** (programming or capacity errors that must stop the system) from **recoverable errors** (runtime conditions the application can handle and continue).

**Hard faults** — out of memory, a full thread queue under `FullPolicy::FAULT`, a watchdog timeout, or an invalid argument. The build selects how they surface:

| Build | Behavior |
| --- | --- |
| Default (desktop) | C++ exceptions: `std::bad_alloc`, `std::invalid_argument`, `std::runtime_error` |
| `DMQ_ASSERTS` (embedded default; automatic when exceptions are disabled) | `dmq::util::FaultHandler()` is called; the default prints and halts. To capture the failure first (a log, a core dump), set `dmq::util::SetFaultHook()`; for a watchdog timeout, `dmq::os::SetWatchdogHook()` gets the hung thread. To replace the handlers, define `DMQ_CUSTOM_FAULT_HANDLER`. See [Capturing the Failure](docs/PORTING.md#capturing-the-failure-watchdog-and-fault-hooks). |

**Recoverable errors** — serialization, dispatch, transport, reliability, queue-drop, timer, and reporter errors. Observe library runtime errors in one place with `dmq::SetErrorHandler()`, or subscribe per subsystem (`DataBus::SubscribeError`, `NetworkNode::OnDeliveryFailed`, `LinkNode::OnDeliveryFailed`, `DelegateRemote::SetErrorHandler`):

```cpp
// Library-wide hook (zero heap, fires alongside subsystem signals)
dmq::SetErrorHandler([](const dmq::ErrorEvent& e) {
    DMQ_LOG_ERR("App", "%s code=%d aux=%d", dmq::ErrorSourceName(e.source), e.code, e.aux);
});

// DataBus-wide (type mismatches, serializer errors, capacity limits)
auto busConn = dmq::databus::DataBus::SubscribeError(
    [](const dmq::xstring& topic, dmq::DelegateError err) { /* ... */ });
```

On builds with exceptions enabled, a `DelegateRemote` / `RemoteChannel` error with no per-delegate `SetErrorHandler()` still throws `std::runtime_error` (or is stored in `GetError()` under `DMQ_ASSERTS` / no-exceptions) — `dmq::SetErrorHandler()` supplements it rather than replacing it. See [Failure Capture](docs/APP-GUIDE.md#failure-capture) and [Error & Status Reporting](docs/DATABUS.md#error--status-reporting) for details.

# Supported Integrations

Numerous platform, serialization, transport, and tool integrations are available out of the box. The OS, serializer, and transport integrations form the **DelegateMQ Abstraction Layer** (`src/delegate-mq/port`), which sits between the library and the platform; the tools are separate applications built on the library. Adding support for a new OS, serializer, or transport requires only implementing a small pure-virtual interface. Which to pick for your system: [Choosing a Configuration](docs/CHOOSING.md).

| Category | Supported |
| :--- | :--- |
| **Operating Systems** | Windows, Linux, POSIX, FreeRTOS, ThreadX, Zephyr, CMSIS-RTOS2, NuttX, Qt, Bare-metal (see [Platform Support](#platform-support)) |
| **Build** | [CMake](https://cmake.org/), [PlatformIO](https://platformio.org/), or any build system (Keil, IAR, STM32CubeIDE, Makefiles, ...) |
| **Serialization** | [MessagePack](https://msgpack.org/index.html), [RapidJSON](https://github.com/Tencent/rapidjson), [Cereal](https://github.com/USCiLab/cereal), [Bitsery](https://github.com/fraillt/bitsery), [MessageSerialize](https://github.com/endurodave/MessageSerialize), and a built-in [raw binary copy](src/delegate-mq/port/serialize/README.md#raw-serializer) with no dependencies (for peers that share an ABI, such as two cores over shared memory) |
| **Transport** | [ZeroMQ](https://zeromq.org/), [NNG](https://github.com/nanomsg/nng), [MQTT](https://github.com/eclipse-paho/paho.mqtt.c), [Serial Port](https://github.com/sigrokproject/libserialport), TCP and UDP (Windows, Linux, lwIP incl. ESP-IDF, ThreadX NetX/Duo, Zephyr), UART (STM32 HAL, ESP-IDF, Zephyr), USB-CDC (TinyUSB, STM32, ESP32), RS-485, SPI between MCUs, CAN / CAN-FD with ISO-TP (Linux SocketCAN, STM32 FDCAN/bxCAN, ESP32 TWAI), data pipe, Unix domain socket, shared memory (between cores of a dual-core MCU, or processes), OpenAMP / Linux RPMsg, memory buffer |
| **Bridges & Tools** | [MQTT gateway](tools/TOOLS.md#json-bridges--jsontopics-and-mqttbridge) (standard MQTT with JSON payloads, for MQTT tools such as [Node-RED](https://nodered.org/), [Home Assistant](https://www.home-assistant.io/) and [Grafana](https://grafana.com/)); [PlotJuggler](https://github.com/facontidavide/PlotJuggler) live plots; [Wireshark](https://www.wireshark.org/) dissector |
| **Logging** | Built-in `DMQ_LOG_*` to printf, ESP-IDF, Zephyr, NuttX or `dmq-spy`; [spdlog](https://github.com/gabime/spdlog) optional (`DMQ_LOG`) |

# Why DelegateMQ

Beyond one API from threads to processors, what DelegateMQ gives you over a callback, signal/slot, or messaging library:

| Advantage | Description |
| --- | --- |
| Targeted thread dispatch | Handlers specify the thread they run on; the library queues and dispatches the call, so code always executes in the correct thread context. |
| Safe with object lifetimes | A delegate bound to an object held by `std::shared_ptr` keeps only a `std::weak_ptr`: an async call that arrives after the object is destroyed is skipped, never run through a dangling pointer. |
| Interrupt to thread | An ISR posts a call that runs later on any thread, with no heap, mutex or blocking in the ISR, on every RTOS and bare metal. |
| Application owns every thread | The core library creates no internal threads — scheduling, stack sizes, and watchdogs stay explicit and auditable (opt-in link and reporter helpers expose their threads for configuration). |
| Portable worker threads | One `dmq::os::Thread` API on every supported OS, with delegate dispatch, portable thread priority bands, a priority message queue, queue-full and shutdown policies, start/exit/idle hooks, a start gate for synchronized startup, a watchdog with failure-capture hooks, and error reporting built in. |
| Reliable delivery built in | Acknowledgments and retries, duplicate and stale-message filtering, delivery-failure and error signals, queue-full policies and thread watchdogs: the parts of a link that are hardest to get right by hand. See [Hand-Coded Infrastructure](docs/COMPARISON.md#hand-coded-infrastructure). |
| Tested infrastructure | Every mechanism runs in the test suite on every change: unit and stress tests with sanitizers, every RTOS port, QEMU targets and boards (see [Platform Support](#platform-support)). A bug found is fixed once, for every port, with a test to keep it fixed. |

Typical uses:

- Async callback between a subsystem and the UI
- Blocking call into a worker thread with a timeout, returning its result
- Handing interrupt data (button, DMA, CAN frame) to a worker thread
- Thread-safe wrapper around a non-thread-safe library (database, HTTP client, file system)
- Data distribution between threads and CPUs over Ethernet, serial, or both
- C# or Python tools commanding and monitoring an embedded device
- Bridging device data to MQTT as JSON, for dashboards and IoT platforms

# Example Projects

The [example](example/README.md) directory ranges from single-file snippets to complete multi-node applications. Highlights:

| Example | Description | Docs |
| :--- | :--- | :--- |
| **Sample code** | Single-file patterns: active object, observer, producer/consumer, reactor, signal/slot, remote calls and more. Run by the unit-test app. | [README.md](example/sample-code/README.md) |
| **Sample projects** | Standalone CMake projects by topic: OS ports, bare metal, boards, transports and serializers, DataBus, system architecture. | [README.md](example/sample-projects/README.md) |
| **Cellutron** | Simulated cell processing instrument: GUI, controller and safety nodes as three processes, linked by a distributed DataBus. | [CELLUTRON.md](example/cellutron/CELLUTRON.md) |
| **Pumptron** | Pump controller on real hardware (STM32F4, ESP32-S3 or dual-core STM32H755), run from a PC operator console over the DataBus. | [PUMPTRON.md](example/pumptron/PUMPTRON.md) |

# DelegateMQ Tools

DelegateMQ includes three diagnostic TUI (Terminal User Interface) consoles for real-time monitoring of DataBus traffic, network topology, and thread performance. Monitoring runs through an asynchronous bridge and never blocks the application. Built with FTXUI, the consoles run cross-platform in any terminal and support topic filtering for traffic analysis:

| Tool | Purpose |
|------|---------|
| <b><code>dmq-spy</code></b> | Real-time live feed of all DataBus messages — acts as a "Software Logic Analyzer" |
| <b><code>dmq-monitor</code></b> | Live network topology view — shows all active nodes, status, uptime, and published topics |
| <b><code>dmq-thread</code></b> | Performance dashboard — monitors thread health, queue depths, dispatch latency (Avg/Max), and stack usage (peak used / size) |

The tools also integrate with two popular third-party analyzers:

| Integration | Purpose |
|-------------|---------|
| **Wireshark** | A Lua dissector plugin (`tools/wireshark/dmq.lua`) decodes DelegateMQ UDP/TCP traffic in [Wireshark](https://www.wireshark.org/): header fields, ACKs, and per-project topic labels, with Wireshark's filters and statistics |
| **PlotJuggler** | `dmq-spy --plotjuggler` streams numeric DataBus values to [PlotJuggler](https://github.com/facontidavide/PlotJuggler) for live time-series plots |

See [Tools](tools/TOOLS.md) for setup and usage.

<img src="docs/dmq-spy-screenshot.png" alt="DelegateMQ Spy Screenshot" style="max-width: 800px; width: 100%;">


# Platform Support

Each platform below states how it has been verified. The OS port is selected with a `DMQ_THREAD_*` define; see [BUILD.md](docs/BUILD.md). C++17 is required; RTTI, exceptions and the heap are not (`-fno-rtti`, `-fno-exceptions`, and an optional fixed-block allocator).

| Platform | Port (`DMQ_THREAD_*`) | Verified by | Example |
| :--- | :--- | :--- | :--- |
| Windows (MSVC) | `STDLIB`, `WIN32` | CI: build and unit tests. Test suite: every desktop sample, the `WIN32` port | [test/](test/main.cpp), [os/win32](example/sample-projects/os/win32/README.md) |
| Linux (GCC, Clang) | `STDLIB`, `POSIX` | CI: build, unit tests, sanitizers, stress tests. Test suite: every desktop sample, the `POSIX` port, unit tests on big-endian s390x, 32-bit Arm and 64-bit Arm (AArch64) under QEMU | [test/](test/main.cpp), [os/posix](example/sample-projects/os/posix/README.md) |
| FreeRTOS | `FREERTOS` | CI: Cortex-M4 compile. Test suite: POSIX and Win32 simulators; Cortex-M3 under QEMU with a hardware interrupt; ESP32 (dual-core Xtensa, ESP-IDF) under QEMU with a hardware interrupt. Boards: STM32F4 Discovery, NUCLEO-H755ZI-Q (both cores), ESP32-S3-DevKitC-1 (ESP-IDF, both cores) | [os/freertos](example/sample-projects/os/freertos/README.md), [os/freertos-bare-metal](example/sample-projects/os/freertos-bare-metal/README.md), [os/freertos-esp32](example/sample-projects/os/freertos-esp32/README.md), [boards/stm32-freertos](example/sample-projects/boards/stm32-freertos/README.md), [boards/stm32h755-nucleo](example/sample-projects/boards/stm32h755-nucleo/README.md), [boards/esp32s3-devkitc](example/sample-projects/boards/esp32s3-devkitc/README.md), [pumptron](example/pumptron/PUMPTRON.md), [cellutron](example/cellutron/CELLUTRON.md) |
| ESP32, ESP32-C3, ESP32-S3, STM32F4 Discovery (Arduino) | `FREERTOS` | CI: PlatformIO build. Board: STM32F4 Discovery | [platformio](example/platformio/PLATFORMIO.md) |
| ThreadX | `THREADX` | CI: Cortex-M4 compile. Test suite: Linux simulator, with NetX Duo networking | [os/threadx](example/sample-projects/os/threadx/README.md), [transport/netx-udp](example/sample-projects/transport/netx-udp/README.md) |
| CMSIS-RTOS2 | `CMSIS_RTOS2` | CI: Cortex-M4 compile. Test suite: Zephyr `native_sim`; Cortex-M3 under QEMU with a hardware interrupt | [os/cmsis-rtos2](example/sample-projects/os/cmsis-rtos2/README.md) |
| Zephyr | `ZEPHYR` | Test suite: `native_sim`; Cortex-M3 under QEMU | [os/zephyr](example/sample-projects/os/zephyr/README.md), [databus/zephyr](example/sample-projects/databus/zephyr/README.md) |
| NuttX | `NUTTX` | Test suite: NuttX `sim` | [os/nuttx](example/sample-projects/os/nuttx/README.md) |
| Qt | `QT` | CI: Linux build and tests. Test suite: Linux | [os/qt](example/sample-projects/os/qt/README.md) |
| Bare metal: Cortex-M, RISC-V | `NONE` | CI: Cortex-M0 compile (no atomics or `__cxa_guard_*`). Test suite: Cortex-M0, M3, M4, M33 and RISC-V (RV32) under QEMU, with hardware timer interrupts | [bare-metal/qemu](example/sample-projects/bare-metal/qemu/README.md) |
| STM32 Nucleo, RP2040 (Arduino) | `NONE` (synchronous only) | CI: PlatformIO build | [platformio](example/platformio/PLATFORMIO.md) |
| Desktop via PlatformIO | `STDLIB` | CI: PlatformIO build and run | [platformio](example/platformio/PLATFORMIO.md) |

## Build Status

| Build | Status |
| :--- | :--- |
| Ubuntu (GCC, coverage) | [![CMake Ubuntu](https://github.com/DelegateMQ/DelegateMQ/actions/workflows/cmake_ubuntu.yml/badge.svg)](https://github.com/DelegateMQ/DelegateMQ/actions/workflows/cmake_ubuntu.yml) |
| Clang | [![CMake Clang](https://github.com/DelegateMQ/DelegateMQ/actions/workflows/cmake_clang.yml/badge.svg)](https://github.com/DelegateMQ/DelegateMQ/actions/workflows/cmake_clang.yml) |
| Windows (MSVC) | [![CMake Windows](https://github.com/DelegateMQ/DelegateMQ/actions/workflows/cmake_windows.yml/badge.svg)](https://github.com/DelegateMQ/DelegateMQ/actions/workflows/cmake_windows.yml) |
| Embedded config (allocator, asserts) | [![Embedded Config](https://github.com/DelegateMQ/DelegateMQ/actions/workflows/cmake_embedded.yml/badge.svg)](https://github.com/DelegateMQ/DelegateMQ/actions/workflows/cmake_embedded.yml) |
| Sanitizers | [![Sanitizers](https://github.com/DelegateMQ/DelegateMQ/actions/workflows/cmake_sanitizers.yml/badge.svg)](https://github.com/DelegateMQ/DelegateMQ/actions/workflows/cmake_sanitizers.yml) |
| Stress tests | [![Stress Tests](https://github.com/DelegateMQ/DelegateMQ/actions/workflows/cmake_stress.yml/badge.svg)](https://github.com/DelegateMQ/DelegateMQ/actions/workflows/cmake_stress.yml) |
| Embedded ports compile (FreeRTOS, ThreadX, CMSIS-RTOS2, Cortex-M0 bare metal) | [![Embedded RTOS Ports](https://github.com/DelegateMQ/DelegateMQ/actions/workflows/embedded_ports_compile.yml/badge.svg)](https://github.com/DelegateMQ/DelegateMQ/actions/workflows/embedded_ports_compile.yml) |
| Qt port (Linux) | [![Qt](https://github.com/DelegateMQ/DelegateMQ/actions/workflows/qt.yml/badge.svg)](https://github.com/DelegateMQ/DelegateMQ/actions/workflows/qt.yml) |
| PlatformIO boards | [![PlatformIO](https://github.com/DelegateMQ/DelegateMQ/actions/workflows/platformio.yml/badge.svg)](https://github.com/DelegateMQ/DelegateMQ/actions/workflows/platformio.yml) |

# FAQ

<b>Do I have to use <code>dmq::os::Thread</code>?</b>  
No. Implement the two-method `dmq::IThread` interface on your existing thread or event loop and dispatch onto it directly. See [dmq::IThread](docs/PORTING.md#dmqithread).

**How does it compare to DDS, ZeroMQ, gRPC or Qt signals?**  
DelegateMQ covers callbacks, thread dispatch, remote calls and publish/subscribe with one API, small enough for a microcontroller. The DataBus is DDS-style publish/subscribe without DDS's weight: no internal threads, any transport, each subscriber choosing its own thread. See [Comparison](docs/COMPARISON.md) for the trade-offs with each.

**What network topologies are supported?**  
Any: point-to-point, star, mesh, broadcast/multicast, or broker-based. A topology is just which nodes connect to which. Relay nodes bridge between transports, for example UART to Ethernet, or Ethernet to shared memory between the cores of a dual-core MCU. See [Topologies](docs/DATABUS.md#topologies).

**Can C# or Python talk to it?**  
Yes, through a shared native core with C# and Python wrappers. See [Cross-Language Interop](docs/INTEROP.md).

**Is DelegateMQ tested?**  
Yes: unit and stress tests with sanitizers in CI on every push, RTOS simulators and QEMU targets with real hardware interrupts, and real boards. See [Platform Support](#platform-support) for how each platform is verified.

**Can I use it with an AI coding agent?**  
Yes. The [Application Guide](docs/APP-GUIDE.md) is written for developers and coding agents alike. Claude Code users can install the `delegatemq` plugin (see [Adding DelegateMQ to Your Project](#adding-delegatemq-to-your-project)). To change the library itself, agents follow [CLAUDE.md](CLAUDE.md) (other agents start from [AGENTS.md](AGENTS.md)) and its skills in `.claude/skills/`, which Claude Code loads automatically in a clone.

**Can I use it in a commercial product?**  
Yes. DelegateMQ is MIT licensed: use, modify and ship it, closed source included, keeping the license notice.

# Documentation

| Guide | Description | Key Focus |
| :--- | :--- | :--- |
| [**Library Reference**](docs/REFERENCE.md) | One-page map of every API, port, tool, and config macro | Whole-Library Index |
| [**Tutorial**](docs/TUTORIAL.md) | Step-by-step system evolution | Adoption & Use Cases |
| [**Application Guide**](docs/APP-GUIDE.md) | Rules for writing an app with DelegateMQ (also for coding agents; Claude Code plugin: `claude plugin install delegatemq --marketplace DelegateMQ/DelegateMQ`) | Setup, Threads, Shutdown Order |
| [**Choosing a Configuration**](docs/CHOOSING.md) | Which OS port, transport, serializer and topology for your system | Selection Tables |
| [**Build**](docs/BUILD.md) | Build & configuration guide | CMake & Setup |
| [**PlatformIO**](example/platformio/PLATFORMIO.md) | Arduino and PlatformIO boards | ESP32, STM32, Pico, Setup |
| [**Signals**](docs/SIGNALS.md) | Decoupled event handling | Signal/Slot RAII |
| [**DataBus**](docs/DATABUS.md) | Topic-based pub/sub middleware | DDS Lite & Networking |
| [**Design Details**](docs/DETAILS.md) | Deep technical architecture | API Reference |
| [**Porting Guide**](docs/PORTING.md) | OS & Hardware abstraction | Platform Support |
| [**Interop**](docs/INTEROP.md) | Multi-language integration | C# & Python |
| [**Tools**](tools/TOOLS.md) | Diagnostic TUI dashboards and integrations | Spy, Monitor, Wireshark, PlotJuggler |
| [**Comparison**](docs/COMPARISON.md) | Middleware benchmarks | Tradeoff Analysis |
| [**Safety Notes**](docs/SAFETY.md) | Informational MISRA-style self-assessment | Not a certified/compliant standard |

# Other Projects Using DelegateMQ

Repositories built on DelegateMQ.

| Project | Description |
| :--- | :--- |
| [Integration Test Framework](https://github.com/DelegateMQ/IntegrationTestFramework) | Multi-threaded C++ integration test framework using Google Test. |
| [Active-Object State Machine in C++](https://github.com/DelegateMQ/active-fsm) | Active-object finite state machine with RAII-safe asynchronous dispatch and pub/sub signals. |
| [Device Params in C++](https://github.com/DelegateMQ/device-params) | Typed device parameters for embedded C++: range checks, change notification, power-loss-safe persistence (flash, file, SQLite) and remote get/set. |
| [Async-SQLite](https://github.com/DelegateMQ/Async-SQLite) | Thread-safe asynchronous wrapper for SQLite. |
| [Async-DuckDB](https://github.com/DelegateMQ/Async-DuckDB) | Thread-safe asynchronous wrapper for DuckDB. |
| [Async-HTTP](https://github.com/DelegateMQ/Async-HTTP) | Thread-safe asynchronous HTTP client wrapper. |

# History

DelegateMQ is the result of more than two decades of delegate implementations, starting with C++03. C++17 features such as variadic templates and template metaprogramming finally made it possible to express asynchronous delegates concisely and generically on any platform.

