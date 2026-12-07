/// @file
/// @brief Examples of receiving asynchronous callbacks on a specific thread.
/// Demonstrates RAII ScopedConnection lifetime management with Signal.

#include "delegate-mq/DelegateMQ.h"
#include <iostream>
#include <memory>
#include <string>
#include <vector>
#include <functional>

using namespace dmq;
using namespace dmq::os;
using namespace dmq::util;
using namespace std;

namespace Example
{
    // -------------------------------------------------------------------------
    // Publisher: Simulates a sensor that produces data asynchronously
    // -------------------------------------------------------------------------
    class Sensor
    {
    public:
        dmq::Signal<void(int value, const std::string& source)> OnData;

        // Simulate incoming data
        void ProduceData(int value)
        {
            OnData(value, "Sensor1");
        }
    };

    // -------------------------------------------------------------------------
    // Subscriber: created and destroyed at runtime, so it is bound with
    // shared_from_this() (the delegate holds a weak_ptr and skips the call once
    // the object is gone) and dispatched to a thread that outlives it.
    // -------------------------------------------------------------------------
    class DataMonitor : public std::enable_shared_from_this<DataMonitor>
    {
    public:
        DataMonitor(const char* name, int threshold) : m_name(name), m_threshold(threshold) {}

        ~DataMonitor()
        {
            // m_connection's destructor disconnects, if Stop() didn't already
            cout << "[" << m_name << "] destroyed" << endl;
        }

        // Call right after creating the shared_ptr (shared_from_this() needs it)
        void Start(Sensor& sensor, Thread& workerThread)
        {
            m_connection = sensor.OnData.Connect(MakeDelegate(
                shared_from_this(), &DataMonitor::OnData, workerThread));
        }

        // Stop receiving now, while the object stays alive
        void Stop() { m_connection.Disconnect(); }

    private:
        void OnData(int value, const std::string& source)     // on workerThread
        {
            if (value > m_threshold)
                cout << "[" << m_name << "] " << value << " from " << source
                     << " over " << m_threshold << " on thread " << Thread::GetCurrentThreadId() << endl;
        }

        const char* m_name;
        int m_threshold;
        ScopedConnection m_connection;  // the subscription lives as long as this
    };

    // -------------------------------------------------------------------------
    // Main Example Execution
    // -------------------------------------------------------------------------
    void AsyncCallbackExample()
    {
        Thread callback_thread("CallbackThread");
        callback_thread.CreateThread();

        Sensor sensor;

        auto logger = xmake_shared<DataMonitor>("Logger", 0);       // logs everything
        logger->Start(sensor, callback_thread);
        auto monitor = xmake_shared<DataMonitor>("Monitor", 15);    // alerts over 15
        monitor->Start(sensor, callback_thread);

        // A lambda subscriber: the connection is a local, so it ends with this scope
        auto lambdaConnection = sensor.OnData.Connect(MakeDelegate([](int val, const std::string&) {
            cout << "[Lambda] Got " << val << " on thread " << Thread::GetCurrentThreadId() << endl;
        }, callback_thread));

        cout << "\n--- Batch 1: all three subscribed ---" << endl;
        sensor.ProduceData(10);     // Monitor ignores (<= 15)
        sensor.ProduceData(20);     // Monitor alerts (> 15)

        // Wait for the queued callbacks: a blocking no-op on callback_thread
        // returns once everything ahead of it has run (no sleep needed)
        auto flush = MakeDelegate([]() {}, callback_thread, WAIT_INFINITE);
        flush();

        // Two ways to end a subscription; both disconnect
        cout << "\n--- Batch 2: Logger stopped, still alive ---" << endl;
        logger->Stop();             // 1. explicitly, keeping the object
        sensor.ProduceData(25);     // Monitor and Lambda only
        flush();

        cout << "\n--- Batch 3: both objects destroyed ---" << endl;
        logger.reset();
        monitor.reset();            // 2. by destroying the object (its ScopedConnection).
                                    //    A callback still queued for it is skipped: weak_ptr
        sensor.ProduceData(30);     // only the lambda

        // Run what is queued, then end the thread. The lambda connection is
        // disconnected first, so nothing new arrives meanwhile.
        lambdaConnection.Disconnect();
        callback_thread.ExitThread();
    }
}
