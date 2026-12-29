/// @file
/// @brief Latest-value delivery (KEEP_LAST(1)): a fast producer and a slow
/// consumer where only the newest value matters (a display, a control loop).
///
/// - **dmq::util::LatestDelegate (MakeLatestDelegate()):** an async delegate
///   that keeps one value slot and at most one message in the target thread's
///   queue. A call made while that message is still waiting only replaces the
///   value (counted: GetOverwrittenCount()). The consumer runs as often as it
///   can keep up, always with the newest value, and always gets the last one.
/// - **DataBus::SubscribeLatest():** the same delivery for a DataBus topic.
///   It doesn't expose the overwrite count; connect a LatestDelegate to
///   DataBus::Subscribe() (thread nullptr) when you need it.
///
/// A plain async delegate (MakeDelegate(this, &X::f, thread)) queues every
/// call instead: 1000 values become 1000 messages, the consumer falls further
/// behind, and the queue grows until its FullPolicy acts (see Backpressure.cpp).
/// Right when every value counts (commands, events); wrong for a stream of
/// states where only the newest is useful.

#include "LatestValue.h"
#include "delegate-mq/DelegateMQ.h"
#include <atomic>
#include <chrono>
#include <iostream>
#include <thread>

using namespace dmq;
using namespace dmq::os;
using namespace dmq::util;
#if defined(DMQ_DATABUS)
using namespace dmq::databus;
#endif
using namespace std;
using namespace std::chrono_literals;

namespace Example
{
    namespace
    {
        constexpr int COUNT = 1000;                 // values per producer

#if defined(DMQ_DATABUS)
        // In an application, topic names and types live in one shared header
        constexpr const char* SETPOINT_TOPIC = "example/latest/setpoint";   // int
#endif

        void SlowWork()                             // 2 ms per value
        {
            // Busy for 2 ms (a sleep_for(2ms) can take 15 ms on Windows)
            const auto end = std::chrono::steady_clock::now() + 2ms;
            while (std::chrono::steady_clock::now() < end) {}
        }

        // Wait (bounded) for a condition another thread sets
        template <typename Pred>
        bool WaitUntil(Pred pred)
        {
            const auto giveUp = std::chrono::steady_clock::now() + 1s;
            while (!pred()) {
                if (std::chrono::steady_clock::now() > giveUp)
                    return false;
                std::this_thread::sleep_for(1ms);
            }
            return true;
        }
    }

    // -------------------------------------------------------------------------
    // A display that redraws at its own pace: only the newest reading matters
    // -------------------------------------------------------------------------
    class Display
    {
    public:
        Display() : m_thread("LatestDisplay") {}
        ~Display() { Stop(); }

        void Start()
        {
            m_thread.CreateThread();
            m_latest = MakeLatestDelegate(this, &Display::OnReading, m_thread);
#if defined(DMQ_DATABUS)
            m_setpointConn = DataBus::SubscribeLatest<int>(SETPOINT_TOPIC,
                MakeDelegate(this, &Display::OnSetpoint), m_thread);
#endif
        }

        void Stop()
        {
#if defined(DMQ_DATABUS)
            m_setpointConn.Disconnect();    // also cancels a wake-up not yet started
#endif
            m_thread.ExitThread();          // runs what is still queued, while members are alive
        }

        /// From the producer's thread: never blocks, never grows the queue
        void PostReading(int value) { m_latest(value); }

        uint32_t Overwritten() const { return m_latest.GetOverwrittenCount(); }

        std::atomic<int> readingsHandled{ 0 };
        std::atomic<int> lastReading{ -1 };
#if defined(DMQ_DATABUS)
        std::atomic<int> setpointsHandled{ 0 };
        std::atomic<int> lastSetpoint{ -1 };
#endif

    private:
        void OnReading(int value)                       // on m_thread
        {
            SlowWork();
            readingsHandled++;
            lastReading = value;
        }

#if defined(DMQ_DATABUS)
        void OnSetpoint(const int& value)               // on m_thread
        {
            SlowWork();
            setpointsHandled++;
            lastSetpoint = value;
        }
#endif

        Thread m_thread;
        LatestDelegate<void(int)> m_latest;             // after m_thread: destroyed first
#if defined(DMQ_DATABUS)
        ScopedConnection m_setpointConn;
#endif
    };

    bool LatestValueExample()
    {
        bool ok = true;
        Display display;
        display.Start();

        // 1. LatestDelegate: 1000 readings as fast as possible (0..999)
        for (int i = 0; i < COUNT; i++)
            display.PostReading(i);

#if defined(DMQ_DATABUS)
        // 2. DataBus::SubscribeLatest: 1000 setpoints on a topic (0..999)
        for (int i = 0; i < COUNT; i++)
            DataBus::Publish<int>(SETPOINT_TOPIC, i);
#endif

        // The last value of each stream always arrives. Wait for it before
        // Stop(): disconnecting the subscription cancels a queued wake-up
        ok = ok && (WaitUntil([&] { return display.lastReading.load() == COUNT - 1; }));
#if defined(DMQ_DATABUS)
        ok = ok && (WaitUntil([&] { return display.lastSetpoint.load() == COUNT - 1; }));
#endif
        display.Stop();

        // Every value was either handled or overwritten by a newer one
        const int handled = display.readingsHandled.load();
        const int overwritten = static_cast<int>(display.Overwritten());
        ok = ok && (display.lastReading.load() == COUNT - 1);
        ok = ok && (handled + overwritten == COUNT);
        ok = ok && (handled < COUNT);
        cout << "[LatestValue] LatestDelegate: " << COUNT << " produced, " << handled
             << " handled, " << overwritten << " overwritten; last " << display.lastReading << "\n";

#if defined(DMQ_DATABUS)
        const int setpoints = display.setpointsHandled.load();
        ok = ok && (display.lastSetpoint.load() == COUNT - 1);
        ok = ok && (setpoints < COUNT);
        cout << "[LatestValue] SubscribeLatest: " << COUNT << " published, " << setpoints
             << " handled; last " << display.lastSetpoint << "\n";
#endif

        cout << "[LatestValue] " << (ok ? "OK" : "FAILED") << endl;
        return ok;
    }
}
