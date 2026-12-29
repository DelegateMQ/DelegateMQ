// JsonTopics.h
// @see https://github.com/DelegateMQ/DelegateMQ
// Shared exposure layer for JSON bridges: an application declares ONCE which
// DataBus topics to expose (and optionally accept commands on), with JSON
// converters. Any number of bridges (sinks) then serve that same set, e.g.
// MqttBridge today, a WebSocket/Foxglove bridge later:
//
//   JsonTopics::Expose<TelemetryMsg>("pump/telemetry", &TelemetryToJson);
//   JsonTopics::Expose<PumpStatusMsg>("pump/status", &StatusToJson, { true /*latched*/, true /*reliable*/ });
//   JsonTopics::Accept<PumpCommandMsg>("pump/cmd", &CommandFromJson);   // opt-in inbound
//   MqttBridge::Start(mqttOptions);                                      // serves all of the above
//   ...
//   MqttBridge::Stop();
//   JsonTopics::Shutdown();
//
// Each message is converted to JSON once, on the JsonTopics thread, no matter
// how many bridges are running, then handed to every sink. Sinks do their own
// (possibly slow) network I/O on their own threads, so one slow output can't
// hold up another.
//
// Per-topic hints are transport-neutral; each bridge maps them:
//   latched  - state, not events: keep the last value for late joiners
//              (MQTT: retained message; Foxglove: last value sent on subscribe).
//   reliable - prefer confirmed delivery (MQTT: QoS 1).
//
// Inbound: Accept<T>() registers a command topic; bridges deliver incoming
// payloads through Inbound(), which parses them with fromJson and publishes
// valid ones on the DataBus. Every Accept() is a remote control path into the
// application: validate everything in fromJson. Inbound() rejects a payload
// over MAX_COMMAND_BYTES before fromJson sees it, and reports a fromJson that
// throws as a rejection (it runs on a bridge's receive thread, which may be a
// C library's callback: an exception must not escape there).
//
// Threading: DataBus deliveries are converted on the JsonTopics thread
// (FullPolicy::DROP, so publishers never block). Inbound() runs on the calling
// bridge's receive thread. OnEvent() is emitted from whichever thread raises it.
//
// Desktop/tools code (see CLAUDE.md "Port Exception"): uses std:: containers.

#ifndef JSON_TOPICS_H
#define JSON_TOPICS_H

#include "delegate-mq/DelegateMQ.h"
#include <atomic>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

class JsonTopics {
public:
    /// Transport-neutral delivery hints for an exposed topic.
    struct Options {
        bool latched = false;   ///< State: keep the last value for late joiners
        bool reliable = false;  ///< Prefer confirmed delivery
    };

    /// @brief A bridge serving the exposed topics (MQTT, WebSocket, ...).
    /// Callbacks run on the JsonTopics thread; keep them quick (queue the
    /// actual network I/O to the bridge's own thread).
    class ISink {
    public:
        virtual ~ISink() = default;
        /// A new JSON message on an exposed topic.
        virtual void OnMessage(const std::string& topic, const std::string& json, const Options& options) = 0;
        /// A topic was exposed after this sink was added (e.g. advertise it).
        virtual void OnTopicExposed(const std::string& /*topic*/, const Options& /*options*/) {}
        /// A command topic was accepted after this sink was added (e.g. subscribe to it).
        virtual void OnTopicAccepted(const std::string& /*topic*/) {}
    };

    /// Largest inbound command payload Inbound() passes to fromJson.
    static constexpr size_t MAX_COMMAND_BYTES = 16 * 1024;

    /// @brief Expose a DataBus topic as JSON to every bridge. Exposing a topic
    /// again replaces its converter and options.
    /// @param toJson Converts each message to its JSON text. Must not be empty.
    template <typename T>
    static void Expose(const std::string& topic, std::function<std::string(const T&)> toJson, Options options)
    {
        if (!toJson) {
            RaiseEvent("Expose(\"" + topic + "\"): empty converter, topic not exposed");
            return;
        }
        auto& inst = GetInstance();
        dmq::os::Thread* thread = EnsureThread();
        auto conn = dmq::databus::DataBus::Subscribe<T>(topic.c_str(),
            [toJson, topic, options](const T& msg) { Deliver(topic, toJson(msg), options); },
            thread);
        std::vector<ISink*> sinks;
        dmq::ScopedConnection replaced;
        {
            std::lock_guard<std::mutex> lock(inst.mutex);
            // One subscription per topic: a second Expose() would deliver twice
            replaced = std::move(inst.connections[topic]);
            inst.connections[topic] = std::move(conn);
            inst.exposed[topic] = options;
            sinks = inst.sinks;
            inst.inFlight++;
        }
        replaced.Disconnect();
        CallSinks(sinks, [&](ISink* sink) { sink->OnTopicExposed(topic, options); });
    }

    /// @brief Expose with default Options. An overload rather than a default
    /// argument: Clang rejects `Options options = {}` here because Options'
    /// member initializers aren't usable until JsonTopics is complete.
    template <typename T>
    static void Expose(const std::string& topic, std::function<std::string(const T&)> toJson)
    {
        Expose<T>(topic, std::move(toJson), Options{});
    }

    /// @brief Accept commands for a DataBus topic from every bridge.
    /// @param fromJson Parses a payload into T; return false to reject it.
    template <typename T>
    static void Accept(const std::string& topic, std::function<bool(const std::string&, T&)> fromJson)
    {
        auto& inst = GetInstance();
        InboundHandler handler = [fromJson, topic](const std::string& payload) {
            T msg{};
            if (!fromJson(payload, msg))
                return false;
            dmq::databus::DataBus::Publish<T>(topic.c_str(), msg);
            return true;
        };
        std::vector<ISink*> sinks;
        {
            std::lock_guard<std::mutex> lock(inst.mutex);
            inst.accepted[topic] = std::move(handler);
            sinks = inst.sinks;
            inst.inFlight++;
        }
        CallSinks(sinks, [&](ISink* sink) { sink->OnTopicAccepted(topic); });
    }

    // ---- For bridges -------------------------------------------------------

    static void AddSink(ISink* sink);
    /// @brief Remove a sink and wait until no callback to it is still running
    /// on another thread, so the sink can be destroyed when this returns.
    /// Callable from inside one of the sink's own callbacks (that call isn't
    /// waited for). Waits for callbacks to every sink, not only this one. Two
    /// threads that each call it from inside a callback wait for each other:
    /// stop bridges from outside their callbacks.
    static void RemoveSink(ISink* sink);

    /// Exposed topics and their options, for a bridge that starts after them.
    static std::vector<std::pair<std::string, Options>> ExposedTopics();
    /// Accepted command topics.
    static std::vector<std::string> AcceptedTopics();
    /// Last JSON of every latched topic (for late joiners / reconnects).
    static std::vector<std::pair<std::string, std::string>> LatchedValues();

    /// @brief Deliver an incoming command payload for an accepted topic.
    /// @param source Bridge name for the rejection report, e.g. "MQTT".
    /// @return false if the topic isn't accepted, the payload is over
    /// MAX_COMMAND_BYTES, or fromJson rejected it or threw (each reported via
    /// OnEvent(), with the payload shortened and control characters escaped).
    static bool Inbound(const std::string& topic, const std::string& payload, const char* source);

    // ---- For applications and bridges --------------------------------------

    /// @brief Events from the layer and every bridge: connects, disconnects,
    /// rejected commands, dropped messages. Without a subscriber they go to stderr.
    static dmq::Signal<void(const std::string&)>& OnEvent();
    static void RaiseEvent(const std::string& text);

    /// @brief Unsubscribe from the DataBus, stop the thread, clear all
    /// registrations. Stop every bridge first. Reports drops not yet reported.
    static void Shutdown();

    /// @brief For a bridge's rate-limited drop reports: the text to put in an
    /// event, shortened and with control characters escaped.
    static std::string Printable(const std::string& text, size_t maxChars = 120);

private:
    JsonTopics() = default;

    using InboundHandler = std::function<bool(const std::string& payload)>;

    struct Instance {
        std::mutex mutex;                                   ///< Guards everything below
        std::condition_variable idle;                       ///< inFlight dropped
        int inFlight = 0;                                   ///< Sink callbacks running (all threads)
        std::map<std::string, dmq::ScopedConnection> connections;   ///< One per exposed topic
        std::map<std::string, Options> exposed;
        std::map<std::string, InboundHandler> accepted;
        std::map<std::string, std::string> latched;         ///< Last JSON per latched topic
        std::vector<ISink*> sinks;
        dmq::Signal<void(const std::string&)> onEvent;
        std::atomic<uint32_t> queueDrops{0};                ///< Dropped deliveries, not yet reported
        std::atomic<int64_t> lastDropReportMs{0};
        /// Last, so destroyed first if the process exits without Shutdown():
        /// its queued deliveries still find the state above
        std::unique_ptr<dmq::os::Thread> thread;
    };

    static Instance& GetInstance() {
        static Instance instance;
        return instance;
    }

    static dmq::os::Thread* EnsureThread();
    static void Deliver(const std::string& topic, const std::string& json, const Options& options);
    static void OnQueueFull(size_t depth);
    static void ReportDrops(size_t depth);

    /// Sink callbacks this thread is running (RemoveSink() from inside one)
    static int& CallDepth() {
        thread_local int depth = 0;
        return depth;
    }

    /// Run f on each sink; the caller already counted this call in inFlight.
    template <typename F>
    static void CallSinks(const std::vector<ISink*>& sinks, F&& f) {
        // Undone on every exit, a throwing sink included: a count left high
        // would make every later RemoveSink() wait forever
        struct Done {
            ~Done() {
                auto& inst = GetInstance();
                CallDepth()--;
                std::lock_guard<std::mutex> lock(inst.mutex);
                --inst.inFlight;
                inst.idle.notify_all();     // RemoveSink() waits for a count, not always 0
            }
        };
        CallDepth()++;
        Done done;
        for (auto* sink : sinks)
            f(sink);
    }
};

#endif // JSON_TOPICS_H
