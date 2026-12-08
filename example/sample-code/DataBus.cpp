/// @file
/// @brief Publishing and subscribing to DataBus topics, in the shape
/// docs/APP-GUIDE.md recommends: a component that owns its thread, subscribes
/// in Start() with a two-argument MakeDelegate plus &m_thread, handles
/// `const T&`, stores its connections, and drains its thread in Stop().
///
/// Also shows a synchronous subscriber, the error signal, and the last-value
/// cache (a subscriber that joins late gets the newest value at once).

#include "DataBus.h"
#include "delegate-mq/DelegateMQ.h"
#include <atomic>
#include <cstdint>
#include <iostream>
#include <string>

#if defined(DMQ_DATABUS)

using namespace dmq;
using namespace dmq::os;
using namespace dmq::databus;
using namespace std;

namespace Example
{
    // Topic names and their types in one place. In an application this is a
    // header shared by every publisher and subscriber: one C++ type per topic.
    namespace Topics
    {
        constexpr const char* TEMP   = "example/sensor/temp";     // TempMsg
        constexpr const char* STATUS = "example/system/status";   // std::string
    }

    struct TempMsg
    {
        uint32_t seq = 0;
        float celsius = 0.0f;
    };

    // -------------------------------------------------------------------------
    // A subscriber component: its handlers run on its own thread
    // -------------------------------------------------------------------------
    class TempMonitor
    {
    public:
        explicit TempMonitor(const char* name) : m_name(name), m_thread(name) {}
        ~TempMonitor() { Stop(); }

        void Start()
        {
            m_thread.CreateThread();

            // The thread goes to Subscribe() as a pointer, not into MakeDelegate()
            m_tempConn = DataBus::Subscribe<TempMsg>(Topics::TEMP,
                MakeDelegate(this, &TempMonitor::OnTemp), &m_thread);

            // Last-value cache: if a status was published before this subscribe
            // (and the cache is on for the topic), it is delivered right away
            QoS qos;
            qos.lastValueCache = true;
            m_statusConn = DataBus::Subscribe<std::string>(Topics::STATUS,
                MakeDelegate(this, &TempMonitor::OnStatus), &m_thread, qos);
        }

        void Stop()
        {
            m_tempConn.Disconnect();
            m_statusConn.Disconnect();
            m_thread.ExitThread();      // runs what is still queued, while members are alive
        }

        int TempCount() const { return m_tempCount; }

    private:
        void OnTemp(const TempMsg& msg)          // on m_thread
        {
            m_tempCount++;
            cout << "[" << m_name << "] temp #" << msg.seq << ": " << msg.celsius << " C\n";
        }

        void OnStatus(const std::string& status) // on m_thread
        {
            cout << "[" << m_name << "] status: " << status << "\n";
        }

        const char* m_name;
        Thread m_thread;
        ScopedConnection m_tempConn;
        ScopedConnection m_statusConn;
        std::atomic<int> m_tempCount{ 0 };
    };

    void DataBusExample()
    {
        cout << "DataBusExample" << endl;

        // Report errors (a type mismatch, a failed remote send) from the start
        auto errorConn = DataBus::SubscribeError([](const dmq::xstring& topic, DelegateError err) {
            cout << "[DataBus] error " << static_cast<int>(err) << " on " << topic.c_str() << "\n";
        });

        TempMonitor monitor("TempMonitor");
        monitor.Start();

        // A synchronous subscriber (no thread) runs on the publisher's thread.
        // Fine for a short handler that is safe on every thread that publishes.
        auto syncConn = DataBus::Subscribe<TempMsg>(Topics::TEMP, [](const TempMsg& msg) {
            if (msg.celsius > 30.0f)
                cout << "[sync] over 30 C, on the publisher's thread\n";
        });

        // Publish: every subscriber gets a copy
        DataBus::Publish<std::string>(Topics::STATUS, "OK");
        for (uint32_t i = 1; i <= 3; i++)
            DataBus::Publish<TempMsg>(Topics::TEMP, TempMsg{ i, 20.0f + 5.0f * i });

        // A subscriber that joins late gets the cached status at once, then
        // only the temperatures published from now on
        TempMonitor lateJoiner("LateJoiner");
        lateJoiner.Start();
        DataBus::Publish<TempMsg>(Topics::TEMP, TempMsg{ 4, 22.5f });

        // Shut down: stop the subscribers (each drains its thread), then the rest
        monitor.Stop();
        lateJoiner.Stop();
        cout << "TempMonitor got " << monitor.TempCount() << " temps, LateJoiner got "
             << lateJoiner.TempCount() << " (expected 4 and 1)" << endl;
    }
}

#else

namespace Example
{
    void DataBusExample() { }
}

#endif
