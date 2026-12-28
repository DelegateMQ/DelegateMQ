/// @file
/// @brief Bringing a small system up and taking it down in the right order.
///
/// **Startup:** every component's thread is created behind one
/// dmq::os::StartGate, then the components are wired (subscriptions, initial
/// configuration). Messages sent meanwhile are queued, not run. gate.Open()
/// releases all threads at once, so no handler runs against a half-wired system.
///
/// **Shutdown:** sources first, sinks last (docs/APP-GUIDE.md "Shutdown order"):
///   1. stop what emits (the sensor's timer, then its thread),
///   2. disconnect each subscriber, then exit its thread,
///   3. only then destroy the objects.
/// Each thread's ExitPolicy says what happens to messages still queued:
/// DRAIN (the default) runs them while the object is whole; DISCARD drops
/// them, for work that is pointless once shutting down (a log backlog).

#include "SystemLifecycle.h"
#include "delegate-mq/DelegateMQ.h"
#include <atomic>
#include <chrono>
#include <iostream>
#include <string>
#include <thread>

#if defined(DMQ_HAS_START_GATE)

using namespace dmq;
using namespace dmq::os;
using namespace dmq::util;
using namespace std;
using namespace std::chrono_literals;

namespace Example
{
    // -------------------------------------------------------------------------
    // Source: a sensor that publishes a reading every 10 ms from its thread
    // -------------------------------------------------------------------------
    class LifecycleSensor
    {
    public:
        Signal<void(int)> OnReading;

        explicit LifecycleSensor(StartGate& gate) : m_thread("Sensor") { m_thread.SetStartGate(&gate); }
        ~LifecycleSensor() { Stop(); }

        void Create()
        {
            m_thread.CreateThread();
            m_timerConn = m_timer.OnExpired.Connect(MakeTimerDelegate(this, &LifecycleSensor::OnTick, m_thread));
        }

        // Until the gate opens, at most one tick waits in the queue: the
        // TimerDelegate keeps one tick in flight and drops the rest
        void Run() { m_timer.Start(10ms); }

        void Stop()
        {
            m_timer.Stop();
            m_timerConn.Disconnect();
            m_thread.ExitThread();
        }

    private:
        void OnTick() { OnReading(++m_value); }

        Thread m_thread;
        Timer m_timer;
        ScopedConnection m_timerConn;
        int m_value = 0;
    };

    // -------------------------------------------------------------------------
    // Sink: handles readings on its own thread; configured before it runs
    // -------------------------------------------------------------------------
    class LifecycleSink
    {
    public:
        LifecycleSink(const char* name, StartGate& gate, ExitPolicy exitPolicy)
            : m_name(name), m_thread(name), m_exitPolicy(exitPolicy)
        {
            m_thread.SetStartGate(&gate);
        }
        ~LifecycleSink() { Stop(); }

        void Create() { m_thread.CreateThread(); }

        void Wire(LifecycleSensor& sensor)
        {
            m_conn = sensor.OnReading.Connect(MakeDelegate(this, &LifecycleSink::OnReading, m_thread));
            // Queued now, runs first once the gate opens: before any reading
            MakeDelegate(this, &LifecycleSink::Configure, m_thread)(std::string("threshold=5"));
        }

        void Stop()
        {
            m_conn.Disconnect();                // nothing new arrives
            m_thread.ExitThread(m_exitPolicy);  // then the queue: run it, or drop it
        }

        int Handled() const { return m_handled; }       // after Stop()
        bool ConfiguredFirst() const { return m_configuredFirst; }

    private:
        void Configure(std::string config)
        {
            m_configuredFirst = (m_handled == 0);
            m_configured = true;
            cout << "[" << m_name << "] configured (" << config << ") before any reading\n";
        }

        void OnReading(int value)
        {
            if (!m_configured)
                cout << "[" << m_name << "] ERROR: reading " << value << " before configuration\n";
            m_handled++;
        }

        const char* m_name;
        Thread m_thread;
        ExitPolicy m_exitPolicy;
        ScopedConnection m_conn;
        bool m_configured = false;
        bool m_configuredFirst = false;
        int m_handled = 0;
    };

    bool SystemLifecycleExample()
    {
        // --- Startup ---------------------------------------------------------
        StartGate gate;
        LifecycleSensor sensor(gate);
        LifecycleSink controller("Controller", gate, ExitPolicy::DRAIN);    // finish its work
        LifecycleSink logger("Logger", gate, ExitPolicy::DISCARD);          // drop a backlog

        // Create every thread: each one waits at the gate
        sensor.Create();
        controller.Create();
        logger.Create();

        // Wire everything. Nothing runs yet, so the order of these calls
        // doesn't matter, and no reading can reach an unconfigured sink.
        controller.Wire(sensor);
        logger.Wire(sensor);
        sensor.Run();

        cout << "[System] wired; opening the gate\n";
        gate.Open();                            // every thread starts together

        std::this_thread::sleep_for(100ms);

        // --- Shutdown: sources first, sinks last -----------------------------
        sensor.Stop();                          // 1. no more readings
        controller.Stop();                      // 2. disconnect, run what is queued
        logger.Stop();                          //    disconnect, drop what is queued

        const bool ok = controller.ConfiguredFirst() && logger.ConfiguredFirst();
        cout << "[System] stopped: Controller handled " << controller.Handled()
             << " readings, Logger " << logger.Handled() << "; both configured first: "
             << (ok ? "yes" : "NO") << endl;
        // 3. the objects are destroyed on return, with nothing left to call them
        return ok;
    }
}

#else

namespace Example
{
    bool SystemLifecycleExample() { return true; }
}

#endif
