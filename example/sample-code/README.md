# DelegateMQ Sample Code

Short, single-file examples of common patterns built with DelegateMQ. They aren't standalone projects: the unit-test build in [test/](../../test/main.cpp) compiles them into `delegate_app` and runs them (see [Getting Started](../../README.md#getting-started)).

| File | Shows |
| :--- | :--- |
| [ActiveObject.cpp](ActiveObject.cpp) | An active object: a class whose methods run on its own thread |
| [AllTargets.cpp](AllTargets.cpp) | Every kind of target (free, member, const member, static, lambda, `shared_ptr` member) as sync, async and async-wait delegates |
| [AsyncAPI.cpp](AsyncAPI.cpp) | An asynchronous API built with a template helper function; finite-wait timeouts, and `AsyncInvoke` returning `std::optional` (empty on timeout or a stopped thread) |
| [AsyncCallback.cpp](AsyncCallback.cpp) | Receiving asynchronous callbacks on a chosen thread |
| [AsyncFuture.cpp](AsyncFuture.cpp) | `std::async` and `std::future` with delegates, so the caller continues while the target thread works |
| [AsyncMethodInvocation.cpp](AsyncMethodInvocation.cpp) | The asynchronous method invocation (AMI) pattern |
| [AsyncWorker.cpp](AsyncWorker.cpp) | A dedicated worker thread using `AsyncInvoke` |
| [Backpressure.cpp](Backpressure.cpp) | A full queue: `FullPolicy::DROP` and `TIMEOUT` with a fast producer, a slow consumer and a dropped handler |
| [BindingProperty.cpp](BindingProperty.cpp) | The binding property pattern |
| [Command.cpp](Command.cpp) | The command pattern |
| [Coroutine.cpp](Coroutine.cpp) | C++20 coroutines with async delegates (`co_await`): the work runs on another thread, the coroutine resumes on the caller's |
| [CountdownLatch.cpp](CountdownLatch.cpp) | A countdown latch with C++20 `std::latch` and delegates |
| [DataBus.cpp](DataBus.cpp) | A DataBus subscriber component on its own thread, the error signal and the last-value cache |
| [Debounce.cpp](Debounce.cpp) | `OneShotTimer` for debounce and for a reply timeout, one member each |
| [ErrorHandling.cpp](ErrorHandling.cpp) | The app-wide `dmq::SetErrorHandler()` and `SetLogHandler()` hooks, with two real reports: a full `FullPolicy::DROP` queue and a post to a stopped thread |
| [IsrToThread.cpp](IsrToThread.cpp) | An "interrupt" (a stand-in thread) posting events with `IsrDelegate` and sample blocks into an `SpscRing`, drained by a task woken by a `dmq::Semaphore`, every drop counted |
| [LatestValue.cpp](LatestValue.cpp) | A fast producer and a slow consumer that only needs the newest value: `MakeLatestDelegate` and `DataBus::SubscribeLatest`, with `GetOverwrittenCount()` |
| [MessagePriority.cpp](MessagePriority.cpp) | `dmq::Priority::URGENT` messages overtaking queued normal work |
| [Observer.cpp](Observer.cpp) | The observer pattern |
| [PeriodicTask.cpp](PeriodicTask.cpp) | A periodic control loop: drift-free `ThisThread::sleep_until(next += period)` against a `sleep_for` loop that drifts, timed with `dmq::HighResClock` |
| [Proactor.cpp](Proactor.cpp) | The proactor pattern |
| [ProducerConsumer.cpp](ProducerConsumer.cpp) | Producer/consumer with asynchronous delegates |
| [Reactor.cpp](Reactor.cpp) | The reactor pattern, with a delegate storing and invoking the event handlers |
| [RemoteCommunication.cpp](RemoteCommunication.cpp) | A complete remote delegate over a mock transport |
| [ReplyToCaller.cpp](ReplyToCaller.cpp) | An async service that delivers each completion on the thread that made the request |
| [RequestReply.cpp](RequestReply.cpp) | Request/reply between two DataBus nodes with `ServiceLink`: a value, a status, a timeout |
| [SafeTimer.cpp](SafeTimer.cpp) | Timers with RAII `ScopedConnection`s |
| [ScatterGather.cpp](ScatterGather.cpp) | Scatter-gather: work dispatched to several threads at once, results collected |
| [SignalSlot.cpp](SignalSlot.cpp) | Signals and slots |
| [SignalSlotNoHeap.cpp](SignalSlotNoHeap.cpp) | Where a Signal allocates, and how to keep emits allocation-free on embedded targets |
| [SysData.cpp](SysData.cpp) | Thread-safe shared system data that notifies registered clients when it changes (with a lock) |
| [SysDataNoLock.cpp](SysDataNoLock.cpp) | The same without a lock: changes are made on one thread through an async delegate |
| [SystemLifecycle.cpp](SystemLifecycle.cpp) | Startup behind a `StartGate`, and shutdown in order: sources first, sinks last, `ExitPolicy` per thread |
