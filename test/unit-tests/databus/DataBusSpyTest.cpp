#include "delegate-mq/DelegateMQ.h"
#if defined(DMQ_DATABUS)
#include "delegate-mq/extras/databus/SpyReporter.h"
#include "delegate-mq/extras/databus/SpyLogSink.h"
#endif
#include <condition_variable>
#include <functional>
#include <mutex>
#include <vector>
#include <iostream>
#include <string>
#include <atomic>
#include <thread>
#include <chrono>

#if defined(DMQ_DATABUS)

using namespace dmq;
using namespace dmq::os;
using namespace dmq::databus;

namespace {

/// Records what SpyReporter sends. Hold(true) blocks Send() (to fill the bridge's
/// queue); Fail(true) makes it return an error.
class SpyCaptureTransport : public dmq::transport::ITransport {
public:
    int Send(const dmq::ByteWriter& os, const dmq::transport::DmqHeader& header) override {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_entered = true;
        m_cv.notify_all();
        m_cv.wait(lock, [this] { return !m_hold; });
        m_headers.push_back(header);
        m_payloads.emplace_back(os.data(), os.size());
        m_cv.notify_all();
        return m_fail ? -1 : 0;
    }

    int Receive(dmq::ByteReader& is, dmq::transport::DmqHeader&) override {
        is.assign(nullptr, 0);
        return -1;
    }

    void Hold(bool hold) { std::lock_guard<std::mutex> lock(m_mutex); m_hold = hold; m_cv.notify_all(); }
    void Fail(bool fail) { std::lock_guard<std::mutex> lock(m_mutex); m_fail = fail; }

    size_t Count() { std::lock_guard<std::mutex> lock(m_mutex); return m_payloads.size(); }

    bool WaitForSends(size_t n) {
        std::unique_lock<std::mutex> lock(m_mutex);
        return m_cv.wait_for(lock, std::chrono::seconds(2), [&] { return m_payloads.size() >= n; });
    }

    bool WaitForEntered() {
        std::unique_lock<std::mutex> lock(m_mutex);
        return m_cv.wait_for(lock, std::chrono::seconds(2), [&] { return m_entered; });
    }

    /// The i-th message: its header and the SpyPacket decoded from its payload
    bool Get(size_t i, dmq::transport::DmqHeader& header, SpyPacket& packet) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (i >= m_payloads.size()) return false;
        header = m_headers[i];
        serialize ms;
        dmq::ByteReader is(m_payloads[i].data(), m_payloads[i].size());
        ms.read(is, packet);
        return is.good();
    }

private:
    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::vector<dmq::transport::DmqHeader> m_headers;
    std::vector<std::string> m_payloads;
    bool m_hold = false;
    bool m_fail = false;
    bool m_entered = false;
};

// Strings cut to DIAG_STRING_CAP, reported as ReporterError::TRUNCATED
std::atomic<int> g_truncatedReports{0};
void OnTruncatedError(const dmq::ErrorEvent& e) {
    if (e.source == dmq::ErrorSource::REPORTER && e.code == static_cast<int>(dmq::ReporterError::TRUNCATED))
        g_truncatedReports.fetch_add(1);
}

} // namespace

int DataBusSpyTestMain() {
    std::cout << "Starting DataBusSpyTest..." << std::endl;

    DataBus::ResetForTesting();

    // Register stringifiers for topics we want to spy on
    DataBus::RegisterStringifier<int>("sensor/temp", dmq::MakeDelegate([](int val) -> dmq::xstring {
        char text[32];
        snprintf(text, sizeof(text), "%d C", val);
        return text;
    }));
    DataBus::RegisterStringifier<dmq::xstring>("system/status", dmq::MakeDelegate([](const dmq::xstring& val) -> dmq::xstring {
        return val;
    }));

    dmq::xstring lastTopic;
    dmq::xstring lastValue;
    uint64_t lastTimestamp = 0;

    // Connect the spy monitor
    auto spyConn = DataBus::Monitor(dmq::MakeDelegate([&](const SpyPacket& packet) {
        std::cout << "[SPY] " << packet.timestamp_us << " " << packet.topic.c_str() << " = " << packet.value.c_str() << std::endl;
        lastTopic = packet.topic;
        lastValue = packet.value;
        lastTimestamp = packet.timestamp_us;
    }));

    // Publish data
    DataBus::Publish<int>("sensor/temp", 22);
    DMQ_ASSERT_TRUE(lastTopic == "sensor/temp");
    DMQ_ASSERT_TRUE(lastValue == "22 C");
    DMQ_ASSERT_TRUE(lastTimestamp > 0);

    DataBus::Publish<dmq::xstring>("system/status", "OK");
    DMQ_ASSERT_TRUE(lastTopic == "system/status");
    DMQ_ASSERT_TRUE(lastValue == "OK");

    // Publish something without a stringifier
    DataBus::Publish<float>("unknown/topic", 1.23f);
    DMQ_ASSERT_TRUE(lastTopic == "unknown/topic");
    DMQ_ASSERT_TRUE(lastValue == "?");

    // 2. Async monitor — callback dispatches to the specified worker thread
    {
        DataBus::ResetForTesting();
        Thread monThread("MonitorWorker");
        monThread.CreateThread();

        std::atomic<bool> monitorFired{false};
        std::atomic<bool> calledOnWorker{false};

        auto monConn = DataBus::Monitor(dmq::MakeDelegate([&](const SpyPacket&) {
            calledOnWorker = monThread.IsCurrentThread();
            monitorFired = true;
        }), &monThread);

        DataBus::Publish<int>("async/monitor", 7);

        int retries = 0;
        while (!monitorFired && retries++ < 50)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));

        DMQ_ASSERT_TRUE(monitorFired == true);
        DMQ_ASSERT_TRUE(calledOnWorker == true);

        monThread.ExitThread();
    }

    // 3. SpyReporter: each DataBus message goes out through the transport as one
    //    message with remote ID SPY_REMOTE_ID, carrying a SpyPacket with this
    //    node's name.
    {
        DataBus::ResetForTesting();
        DataBus::RegisterStringifier<int>("spy/bridge", dmq::MakeDelegate([](int val) -> dmq::xstring {
            char text[16];
            snprintf(text, sizeof(text), "%d", val);
            return text;
        }));

        SpyCaptureTransport transport;
        SpyReporter bridge;
        DMQ_ASSERT_TRUE(bridge.Start(transport, "NodeA"));

        DataBus::Publish<int>("spy/bridge", 42);
        DMQ_ASSERT_TRUE(transport.WaitForSends(1));

        dmq::transport::DmqHeader header;
        SpyPacket packet;
        DMQ_ASSERT_TRUE(transport.Get(0, header, packet));
        DMQ_ASSERT_TRUE(header.GetId() == SPY_REMOTE_ID);
        DMQ_ASSERT_TRUE(packet.topic == "spy/bridge");
        DMQ_ASSERT_TRUE(packet.value == "42");
        DMQ_ASSERT_TRUE(packet.nodeId == "NodeA");
        DMQ_ASSERT_TRUE(packet.timestamp_us > 0);
        // The bridge counts a send after Send() returns, on its own thread, so the
        // transport can see the message before the count changes: wait for it
        const auto sentDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (bridge.GetSent() < 1 && std::chrono::steady_clock::now() < sentDeadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        DMQ_ASSERT_TRUE(bridge.GetSent() == 1);
        DMQ_ASSERT_TRUE(bridge.GetDropped() == 0);

        // Stopped: nothing more goes out
        bridge.Stop();
        DataBus::Publish<int>("spy/bridge", 43);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        DMQ_ASSERT_TRUE(transport.Count() == 1);
    }

    // 4. SpyReporter never stalls the publisher: while the transport is stuck,
    //    messages beyond the queue are dropped, counted and reported.
    {
        DataBus::ResetForTesting();

        SpyCaptureTransport transport;
        transport.Hold(true);
        SpyReporter bridge(2);
        std::atomic<uint32_t> lastReported{0};
        auto dropConn = bridge.OnDropped.Connect(dmq::MakeDelegate([&](uint32_t total) {
            lastReported = total;
        }));
        DMQ_ASSERT_TRUE(bridge.Start(transport, "NodeB"));

        // The first message blocks the bridge's thread inside Send()
        DataBus::Publish<int>("spy/drop", 0);
        DMQ_ASSERT_TRUE(transport.WaitForEntered());

        constexpr int MORE = 10;
        for (int i = 1; i <= MORE; ++i)
            DataBus::Publish<int>("spy/drop", i);   // returns at once: never waits for the bridge

        // A queue of 2 can't hold 10
        DMQ_ASSERT_TRUE(bridge.GetDropped() > 0);
        DMQ_ASSERT_TRUE(lastReported.load() == bridge.GetDropped());

        transport.Hold(false);
        const uint32_t total = 1 + MORE;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (bridge.GetSent() + bridge.GetDropped() < total && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        DMQ_ASSERT_TRUE(bridge.GetSent() + bridge.GetDropped() == total);
        bridge.Stop();
    }

    // 5. A failed send is a drop too
    {
        DataBus::ResetForTesting();

        SpyCaptureTransport transport;
        transport.Fail(true);
        SpyReporter bridge;
        DMQ_ASSERT_TRUE(bridge.Start(transport, "NodeC", std::chrono::seconds(5)));   // with a watchdog
        DataBus::Publish<int>("spy/fail", 1);
        DMQ_ASSERT_TRUE(transport.WaitForSends(1));
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (bridge.GetDropped() < 1 && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        DMQ_ASSERT_TRUE(bridge.GetDropped() == 1);
        DMQ_ASSERT_TRUE(bridge.GetSent() == 0);
        bridge.Stop();
    }

    // 6. SpyLogSink: a log line reaches dmq-spy as "log/<level>/<tag>", from
    //    this node, stamped by dmq::Clock, and the next handler gets it too
    {
        DataBus::ResetForTesting();
        const dmq::LogHandler saved = dmq::GetLogHandler();
        // Keep SpyLogSink::GetSkipped() counts hermetic if the caller installed
        // a global error handler that logs via DMQ_LOG_*.
        const dmq::ErrorHandler savedErr = dmq::GetErrorHandler();
        dmq::SetErrorHandler(nullptr);

        static std::atomic<int> nextCalls{0};
        nextCalls = 0;
        SpyCaptureTransport transport;
        SpyReporter bridge;
        DMQ_ASSERT_TRUE(bridge.Start(transport, "Logger"));
        SpyLogSink::Attach(bridge, [](dmq::LogLevel, const char*, const char*) { nextCalls++; });

        const uint64_t before = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
            dmq::Clock::now().time_since_epoch()).count());
        DMQ_LOG_ERR("Pump", "sensor %d failed", 3);
        dmq::Log(dmq::LogLevel::WRN, "Valve", "slow to open");
        DMQ_ASSERT_TRUE(transport.WaitForSends(2));
        DMQ_ASSERT_TRUE(nextCalls.load() == 2);

        dmq::transport::DmqHeader header;
        SpyPacket packet;
        DMQ_ASSERT_TRUE(transport.Get(0, header, packet));
        DMQ_ASSERT_TRUE(header.GetId() == SPY_REMOTE_ID);
        DMQ_ASSERT_TRUE(packet.topic == "log/ERR/Pump");
        DMQ_ASSERT_TRUE(packet.value == "sensor 3 failed");
        DMQ_ASSERT_TRUE(packet.nodeId == "Logger");
        DMQ_ASSERT_TRUE(packet.timestamp_us >= before);
        DMQ_ASSERT_TRUE(transport.Get(1, header, packet));
        DMQ_ASSERT_TRUE(packet.topic == "log/WRN/Valve");
        DMQ_ASSERT_TRUE(packet.value == "slow to open");

        // Detach(): the next handler takes over, nothing more goes to dmq-spy
        SpyLogSink::Detach();
        DMQ_ASSERT_TRUE(dmq::GetLogHandler() != &SpyLogSink::Handler);
        DMQ_LOG_ERR("Pump", "after detach");
        DMQ_ASSERT_TRUE(nextCalls.load() == 3);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        DMQ_ASSERT_TRUE(transport.Count() == 2);
        bridge.Stop();

        // Before Start() (or after Stop()), a line is dropped and counted. A
        // line logged from the drop report itself (inside the sink) is skipped
        // and counted, not sent again: logging can't loop
        SpyReporter idle;
        auto droppedConn = idle.OnDropped.Connect(dmq::MakeDelegate(
            +[](uint32_t total) { DMQ_LOG_WRN("Spy", "%u dropped", static_cast<unsigned>(total)); }));
        SpyLogSink::Attach(idle);
        const uint32_t skippedBefore = SpyLogSink::GetSkipped();
        // With no error handler set, the drop's dmq::ReportError() logs the
        // process's first unhandled error (Error.h), inside the sink too: one
        // more skipped line when this is the first (this suite run alone)
        const uint32_t firstUnhandledLog = (dmq::GetErrorUnhandledCount() == 0) ? 1u : 0u;
        DMQ_LOG_ERR("Pump", "nobody listening");
        DMQ_ASSERT_TRUE(idle.GetDropped() == 1);
        DMQ_ASSERT_TRUE(SpyLogSink::GetSkipped() == skippedBefore + 1 + firstUnhandledLog);

        // Attach() with the sink's own handler as next keeps the current next
        // (chaining to itself would recurse forever)
        SpyLogSink::Attach(idle, dmq::GetLogHandler());
        DMQ_LOG_ERR("Pump", "still no loop");
        SpyLogSink::Detach();
        droppedConn.Disconnect();

        dmq::SetErrorHandler(savedErr);
        dmq::SetLogHandler(saved);
    }

    // 7. Stop() while the bridge's thread is busy: Start() returns false until
    //    the thread has exited, a second Stop() waits for the first, and Stop()
    //    waits with its lock released, so a drop handler on the bridge's thread
    //    that calls Report(), Start() or Stop() returns instead of deadlocking
    {
        DataBus::ResetForTesting();

        SpyCaptureTransport transport;
        transport.Hold(true);
        transport.Fail(true);
        SpyReporter bridge;
        std::atomic<bool> handlerRan{false};
        std::atomic<bool> handlerStart{true};
        std::atomic<bool> handlerStopped{false};
        auto dropConn = bridge.OnDropped.Connect(dmq::MakeDelegate(std::function<void(uint32_t)>(
            [&](uint32_t) {
                if (handlerRan.exchange(true))
                    return;   // the Report() below is a drop too
                bridge.Report("spy/handler", "x", 0);                    // dropped: bridge's own thread
                handlerStart = bridge.Start(transport, "FromHandler");
                bridge.Stop();   // a second Stop() on the thread the first waits for: returns at once
                handlerStopped = true;
            })));
        DMQ_ASSERT_TRUE(bridge.Start(transport, "NodeStop"));

        // The bridge's thread is now inside Send(), held
        DataBus::Publish<int>("spy/stop", 1);
        DMQ_ASSERT_TRUE(transport.WaitForEntered());

        std::atomic<bool> stop1Done{false}, stop2Done{false};
        std::thread stopper1([&] { bridge.Stop(); stop1Done = true; });

        // Running: Start() is a no-op returning true. Stopping: false.
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        bool refused = false;
        while (!refused && std::chrono::steady_clock::now() < deadline) {
            refused = !bridge.Start(transport, "WhileStopping");
            if (!refused)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        DMQ_ASSERT_TRUE(refused);

        std::thread stopper2([&] { bridge.Stop(); stop2Done = true; });
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        DMQ_ASSERT_TRUE(!stop1Done && !stop2Done);   // both wait for the held send

        // The send fails: the drop handler runs on the bridge's thread
        transport.Hold(false);
        deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!(stop1Done && stop2Done) && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        DMQ_ASSERT_TRUE(stop1Done && stop2Done);
        stopper1.join();
        stopper2.join();
        DMQ_ASSERT_TRUE(handlerRan);
        DMQ_ASSERT_TRUE(!handlerStart);              // refused, not deadlocked
        DMQ_ASSERT_TRUE(handlerStopped);
        DMQ_ASSERT_TRUE(bridge.GetDropped() == 2);   // the failed send and the handler's Report()

        // Usable again
        dropConn.Disconnect();
        transport.Fail(false);
        DMQ_ASSERT_TRUE(bridge.Start(transport, "Restarted"));
        DataBus::Publish<int>("spy/stop", 2);
        DMQ_ASSERT_TRUE(transport.WaitForSends(2));
        bridge.Stop();
    }

    // 8. Issue #57: a Report() that drops runs OnDropped with no SpyReporter
    //    lock held. A handler taking an application lock, against another
    //    thread holding that lock and calling Report(), deadlocked.
    {
        DataBus::ResetForTesting();
        SpyCaptureTransport transport;
        transport.Hold(true);
        SpyReporter bridge(1);
        std::recursive_mutex appLock;
        std::atomic<int> handlerEntered{0};
        auto dropConn = bridge.OnDropped.Connect(dmq::MakeDelegate(std::function<void(uint32_t)>(
            [&](uint32_t) {
                handlerEntered++;
                std::lock_guard<std::recursive_mutex> lock(appLock);
            })));
        DMQ_ASSERT_TRUE(bridge.Start(transport, "NodeLock"));
        bridge.Report("spy/full", "0", 0);          // held inside Send()
        DMQ_ASSERT_TRUE(transport.WaitForEntered());
        bridge.Report("spy/full", "1", 0);          // fills the queue of 1

        std::atomic<bool> done{false};
        std::thread holder([&] {
            std::unique_lock<std::recursive_mutex> lock(appLock);
            std::thread dropper([&] { bridge.Report("spy/full", "a", 0); });   // drops, waits in the handler
            auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (handlerEntered.load() < 1 && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            bridge.Report("spy/full", "b", 0);       // with the old lock held by dropper: stuck here
            lock.unlock();
            dropper.join();
            done = true;
        });
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!done && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        DMQ_ASSERT_TRUE(done);                       // a regression faults here, not hangs
        holder.join();
        DMQ_ASSERT_TRUE(handlerEntered.load() == 2);
        transport.Hold(false);
        bridge.Stop();
    }

    // 9. Issue #57: SpyLogSink::Detach() restores only its own handler: with
    //    no Attach() it turned logging off, and it overwrote a handler set
    //    after Attach()
    {
        const dmq::LogHandler saved = dmq::GetLogHandler();
        const dmq::LogHandler other = [](dmq::LogLevel, const char*, const char*) {};
        dmq::SetLogHandler(other);
        SpyLogSink::Detach();                        // never attached
        DMQ_ASSERT_TRUE(dmq::GetLogHandler() == other);

        SpyReporter idle;
        SpyLogSink::Attach(idle);
        const dmq::LogHandler later = [](dmq::LogLevel, const char*, const char*) {};
        dmq::SetLogHandler(later);                   // the application replaced it
        SpyLogSink::Detach();
        DMQ_ASSERT_TRUE(dmq::GetLogHandler() == later);
        dmq::SetLogHandler(saved);
    }

    // 10. Issue #105: a string longer than DIAG_STRING_CAP (1024 bytes, or the
    //     build's limit if smaller) is cut to it and ends "...", counted and
    //     reported. The consoles reject a longer one whole; in a default build
    //     it failed to serialize and the packet was dropped.
    {
        // CapDiagString: short strings untouched; a cut never splits a UTF-8
        // character (a 2-byte "\xC3\xA9" straddling the cut point goes whole)
        dmq::xstring shortText = "abc";
        DMQ_ASSERT_TRUE(!CapDiagString(shortText) && shortText == "abc");
        dmq::xstring exact(DIAG_STRING_CAP, 'x');
        DMQ_ASSERT_TRUE(!CapDiagString(exact) && exact.size() == DIAG_STRING_CAP);
        dmq::xstring utf8(DIAG_STRING_CAP - 4, 'x');
        utf8 += "\xC3\xA9";                       // its 2nd byte is the first one dropped
        utf8 += dmq::xstring(16, 'y');
        DMQ_ASSERT_TRUE(CapDiagString(utf8));
        DMQ_ASSERT_TRUE(utf8.size() == DIAG_STRING_CAP - 1);
        DMQ_ASSERT_TRUE(utf8 == dmq::xstring(DIAG_STRING_CAP - 4, 'x') + "...");
        // A 4-byte character with only its last byte past the cut goes whole too
        dmq::xstring utf8x4(DIAG_STRING_CAP - 6, 'x');
        utf8x4 += "\xF0\x9F\x98\x80";
        utf8x4 += dmq::xstring(16, 'y');
        DMQ_ASSERT_TRUE(CapDiagString(utf8x4));
        DMQ_ASSERT_TRUE(utf8x4 == dmq::xstring(DIAG_STRING_CAP - 6, 'x') + "...");
        // Not UTF-8 (a run of continuation bytes): cut at the limit, not emptied
        dmq::xstring binary(DIAG_STRING_CAP + 10, '\x80');
        DMQ_ASSERT_TRUE(CapDiagString(binary));
        DMQ_ASSERT_TRUE(binary.size() == DIAG_STRING_CAP);

        const dmq::ErrorHandler saved = dmq::GetErrorHandler();
        g_truncatedReports.store(0);
        dmq::SetErrorHandler(&OnTruncatedError);

        DataBus::ResetForTesting();
        DataBus::RegisterStringifier<int>("spy/long", dmq::MakeDelegate([](int) -> dmq::xstring {
            return dmq::xstring(DIAG_STRING_CAP + 500, 'v');
        }));
        SpyCaptureTransport transport;
        SpyReporter bridge;
        const dmq::xstring longName(DIAG_STRING_CAP + 1, 'n');
        DMQ_ASSERT_TRUE(bridge.Start(transport, longName.c_str()));
        DMQ_ASSERT_TRUE(bridge.GetTruncated() == 1);          // the node name, at Start()

        DataBus::Publish<int>("spy/long", 1);
        DMQ_ASSERT_TRUE(transport.WaitForSends(1));
        dmq::transport::DmqHeader header;
        SpyPacket packet;
        DMQ_ASSERT_TRUE(transport.Get(0, header, packet));
        DMQ_ASSERT_TRUE(packet.topic == "spy/long");
        DMQ_ASSERT_TRUE(packet.value.size() == DIAG_STRING_CAP);
        DMQ_ASSERT_TRUE(packet.value.compare(DIAG_STRING_CAP - 3, 3, "...") == 0);
        DMQ_ASSERT_TRUE(packet.nodeId.size() == DIAG_STRING_CAP);
        DMQ_ASSERT_TRUE(packet.nodeId.compare(0, 4, "nnnn") == 0);
        bridge.Stop();                                         // the bridge thread has counted by now
        DMQ_ASSERT_TRUE(bridge.GetTruncated() == 2);
        DMQ_ASSERT_TRUE(bridge.GetDropped() == 0);
        DMQ_ASSERT_TRUE(g_truncatedReports.load() == 2);
        dmq::SetErrorHandler(saved);
        DataBus::ResetForTesting();
    }

    std::cout << "DataBusSpyTest PASSED!" << std::endl;
    return 0;
}

#else

int DataBusSpyTestMain() {
    return 0;
}

#endif
