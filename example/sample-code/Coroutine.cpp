/// @file
/// @brief C++20 coroutine integration with DelegateMQ async delegates using co_await.
///
/// KEY CONCEPT - co_await vs. blocking AsyncInvoke (WAIT_INFINITE):
///
///   Both return a typed result and both look sequential in the source. The
///   difference is what the CALLING THREAD does while the target thread works:
///
///   WAIT_INFINITE (blocking):
///     The calling thread is FROZEN: it can't process other messages until the
///     target thread finishes. On an active object this stalls its whole queue.
///
///   co_await (suspending):
///     The calling thread is RELEASED at each co_await and goes back to its
///     queue. When the target thread finishes, the coroutine is resumed BACK ON
///     THE CALLING THREAD (posted to it, found with dmq::ThisThread::GetCurrent(),
///     as ReplyToCaller.cpp does). So the coroutine's own code always runs on
///     one thread and needs no locks, while the work runs elsewhere.
///
///   CoroutineExample() runs the coroutine on app_thread and posts "tick"
///   messages to app_thread too. The ticks run while the coroutine is
///   suspended: app_thread is free between reads. With WAIT_INFINITE they would
///   run only after all three reads.
///
/// IMPLEMENTATION NOTE:
///   DelegateAwaitable is a thin adapter over existing DelegateMQ primitives:
///   await_suspend() posts the work to the target thread with an async
///   delegate, and the target posts the resume back with another. No library
///   changes are needed. A caller that isn't a DelegateMQ thread (e.g. main)
///   is resumed on the target thread instead.

#if defined(_MSVC_LANG) && _MSVC_LANG >= 202002L || __cplusplus >= 202002L

#include "Coroutine.h"
#include "delegate-mq/DelegateMQ.h"
#include <coroutine>
#include <functional>
#include <future>
#include <iostream>
#include <chrono>
#include <string>

using namespace dmq;
using namespace dmq::os;
using namespace std;

namespace Example
{
    // -------------------------------------------------------------------------
    // Minimal fire-and-forget coroutine task type.
    // initial_suspend returns suspend_never so the coroutine starts running
    // immediately on the caller's thread up to the first co_await. Completion
    // is reported by the coroutine itself (a promise, below).
    // -------------------------------------------------------------------------
    struct Task {
        struct promise_type {
            Task get_return_object() noexcept { return {}; }
            std::suspend_never initial_suspend() noexcept { return {}; }
            std::suspend_never final_suspend() noexcept { return {}; }
            void return_void() noexcept {}
            void unhandled_exception() { std::terminate(); }
        };
    };

    // -------------------------------------------------------------------------
    // DelegateAwaitable: co_await adapter over DelegateMQ dispatch.
    //
    //   await_ready()   - false: always suspend.
    //
    //   await_suspend() - records the calling thread, then posts the task to
    //                     the target thread. When the task is done, the target
    //                     posts the resume back to the calling thread.
    //
    //   await_resume()  - returns the result, on the calling thread.
    //
    // The awaitable lives in the coroutine frame while it is suspended, so the
    // posted lambdas may use `this`. m_result is written on the target thread
    // and read on the calling thread after the resume message, which the
    // thread queue orders.
    // -------------------------------------------------------------------------
    template<typename Ret>
    struct DelegateAwaitable {
        std::function<Ret()> m_task;
        Thread& m_thread;
        Ret m_result{};

        bool await_ready() noexcept { return false; }

        void await_suspend(std::coroutine_handle<> h) {
            IThread* caller = ThisThread::GetCurrent();     // nullptr if not a DelegateMQ thread
            auto work = [this, h, caller]() {
                m_result = m_task();                        // on m_thread
                if (caller)
                    MakeDelegate([h]() { h.resume(); }, *caller)();
                else
                    h.resume();                             // no caller thread: continue here
            };
            MakeDelegate(work, m_thread)();
        }

        Ret await_resume() noexcept { return m_result; }
    };

    // Helper: build an awaitable from a shared_ptr, member function, and target thread.
    template<typename Obj, typename Ret, typename... Args>
    auto CoAwait(std::shared_ptr<Obj> obj, Ret(Obj::*func)(Args...), Thread& thread, Args... args)
    {
        return DelegateAwaitable<Ret>{
            [obj, func, args...]() mutable { return (obj.get()->*func)(args...); },
            thread
        };
    }

    // -------------------------------------------------------------------------
    // ChannelSensor: thread-affine - Read() must only be called on sensor_thread.
    // Sleeps 30ms to simulate hardware I/O latency.
    // -------------------------------------------------------------------------
    class ChannelSensor
    {
    public:
        int Read(int channel)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(30));  // simulate I/O
            int value = channel * 100 + 42;
            cout << "[sensor_thread] ch" << channel << " = " << value << "\n";
            return value;
        }
    };

    // -------------------------------------------------------------------------
    // Process: three sequential channel reads as a coroutine, started on
    // app_thread. At each co_await, Read() runs on sensor_thread and app_thread
    // goes back to its queue; the coroutine continues on app_thread with the
    // result. No callbacks and no state machine to carry ch0/ch1 across calls.
    // -------------------------------------------------------------------------
    static Task Process(std::shared_ptr<ChannelSensor> sensor, Thread& sensor_thread,
                        Thread& app_thread, std::promise<int>& done)
    {
        auto where = [&]() { return app_thread.IsCurrentThread() ? "app_thread" : "another thread"; };
        cout << "[coroutine]     started on " << where() << "\n";

        int ch0 = co_await CoAwait(sensor, &ChannelSensor::Read, sensor_thread, 0);
        cout << "[coroutine]     ch0 = " << ch0 << ", on " << where() << "\n";

        int ch1 = co_await CoAwait(sensor, &ChannelSensor::Read, sensor_thread, 1);
        cout << "[coroutine]     ch1 = " << ch1 << ", on " << where() << "\n";

        int ch2 = co_await CoAwait(sensor, &ChannelSensor::Read, sensor_thread, 2);
        cout << "[coroutine]     ch2 = " << ch2 << ", on " << where() << "\n";

        done.set_value(ch0 + ch1 + ch2);
    }

    // -------------------------------------------------------------------------
    // CoroutineExample
    //
    // Expected output: the ticks run on app_thread while the first read is in
    // progress, and every coroutine step runs on app_thread:
    //
    //   [coroutine]     started on app_thread
    //   [app_thread]    tick 1 - free while sensor_thread works
    //   [app_thread]    tick 2 - ...
    //   [app_thread]    tick 3 - ...
    //   [sensor_thread] ch0 = 42
    //   [coroutine]     ch0 = 42, on app_thread
    //   ...
    //   sum = 426
    // -------------------------------------------------------------------------
    void CoroutineExample()
    {
        Thread sensor_thread("SensorThread");
        Thread app_thread("AppThread");
        sensor_thread.CreateThread();
        app_thread.CreateThread();

        auto sensor = xmake_shared<ChannelSensor>();
        std::promise<int> done;
        auto sum = done.get_future();

        // Start the coroutine on app_thread. It runs until its first co_await,
        // then app_thread is free for the ticks queued right behind it.
        MakeDelegate([&]() {
            Process(sensor, sensor_thread, app_thread, done);
        }, app_thread)();
        for (int i = 1; i <= 3; i++)
            MakeDelegate([i]() {
                cout << "[app_thread]    tick " << i << " - free while sensor_thread works\n";
            }, app_thread)();

        // Wait for the coroutine to finish, not for a guessed time
        if (sum.wait_for(std::chrono::seconds(5)) == std::future_status::ready)
            cout << "[main]          sum = " << sum.get() << "\n";
        else
            cout << "[main]          ERROR: coroutine did not finish\n";

        // Exit the producer of resumes (sensor_thread) before the thread it
        // posts them to (app_thread), so a late resume still runs
        sensor_thread.ExitThread();
        app_thread.ExitThread();
    }
}

#endif  // C++20
