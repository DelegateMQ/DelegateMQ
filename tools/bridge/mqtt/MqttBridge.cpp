// MqttBridge.cpp
// @see https://github.com/DelegateMQ/DelegateMQ
// MQTT output for the JsonTopics layer (Paho MQTT C, synchronous client with
// callbacks).

#include "MqttBridge.h"
#include "MQTTClient.h"
#include <chrono>

namespace {
    constexpr const char* ONLINE_TOPIC = "online";
    constexpr const char* COMMAND_SUFFIX = "/set";
    constexpr char ONLINE_TRUE[] = "true";
    constexpr char ONLINE_FALSE[] = "false";
    constexpr int ONLINE_TRUE_LEN = sizeof(ONLINE_TRUE) - 1;
    constexpr int ONLINE_FALSE_LEN = sizeof(ONLINE_FALSE) - 1;
    constexpr int CONNECT_TIMEOUT_SEC = 3;
    constexpr size_t BRIDGE_QUEUE_SIZE = 500;
    /// Minimum time between "queue full" and "publish failed" reports.
    constexpr int64_t DROP_REPORT_INTERVAL_MS = 5000;

    /// True once per interval: claims the report for this caller
    bool ReportDue(std::atomic<int64_t>& lastMs, int64_t now) {
        int64_t last = lastMs;
        return now - last >= DROP_REPORT_INTERVAL_MS && lastMs.compare_exchange_strong(last, now);
    }

    int64_t SteadyMs() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    int QosFor(const JsonTopics::Options& options) { return options.reliable ? 1 : 0; }
}

/// Paho callbacks. Run on Paho's internal thread.
struct MqttBridgePaho {
    static void ConnectionLost(void*, char* cause) {
        auto& inst = MqttBridge::GetInstance();
        if (inst.connected.exchange(false))
            MqttBridge::RaiseEvent(std::string("connection lost") + (cause ? std::string(": ") + cause : ""));
    }

    static int MessageArrived(void*, char* topicName, int topicLen, MQTTClient_message* message) {
        auto& inst = MqttBridge::GetInstance();
        std::string mqttTopic;
        if (topicName)
            mqttTopic = topicLen > 0 ? std::string(topicName, static_cast<size_t>(topicLen)) : std::string(topicName);
        std::string payload;
        if (message->payload && message->payloadlen > 0)
            payload.assign(static_cast<const char*>(message->payload), static_cast<size_t>(message->payloadlen));
        const bool retained = message->retained != 0;
        MQTTClient_freeMessage(&message);
        MQTTClient_free(topicName);

        // "<prefix>/<topic>/set" -> "<topic>". Handled here, not queued to the
        // bridge thread: that queue carries outbound messages with
        // FullPolicy::DROP, and a command must never be dropped behind a
        // backlog. Parsing is quick and DataBus::Publish doesn't block.
        std::string prefix = MqttBridge::MqttTopic("");
        std::string suffix = COMMAND_SUFFIX;
        if (inst.running && mqttTopic.size() > prefix.size() + suffix.size()
            && mqttTopic.compare(0, prefix.size(), prefix) == 0
            && mqttTopic.compare(mqttTopic.size() - suffix.size(), suffix.size(), suffix) == 0) {
            std::string topic = mqttTopic.substr(prefix.size(), mqttTopic.size() - prefix.size() - suffix.size());
            // A retained command would run again on every (re)connect: the
            // broker hands it to each new subscription. Commands are one-shot.
            if (retained) {
                MqttBridge::RaiseEvent("ignored a retained command on " + JsonTopics::Printable(mqttTopic)
                                       + " (publish commands without the retain flag)");
                return 1;
            }
            JsonTopics::Inbound(topic, payload, "MQTT");
        }
        return 1;   // message consumed
    }
};

// ---------------------------------------------------------------------------
// JsonTopics sink: runs on the JsonTopics thread; only queues work.
// ---------------------------------------------------------------------------

void MqttBridge::Sink::OnMessage(const std::string& topic, const std::string& json, const JsonTopics::Options& options) {
    auto& inst = GetInstance();
    // While disconnected, don't queue: the message would be sent after
    // Connect()'s replay of current state, briefly re-publishing an older
    // value. Latched state is covered by that replay; the rest is dropped.
    if (!inst.running || !inst.thread || !inst.connected) return;
    (void)dmq::MakeDelegate(&MqttBridge::Send, *inst.thread).AsyncInvoke(
        MqttTopic(topic), json, options.latched, QosFor(options));
}

void MqttBridge::Sink::OnTopicAccepted(const std::string& topic) {
    auto& inst = GetInstance();
    if (!inst.running || !inst.thread) return;
    // A full queue drops it: OnQueueFull() then has the supervisor subscribe
    // every command topic again, so the command path doesn't stay closed
    // until a reconnect
    dmq::MakeDelegate(&MqttBridge::SubscribeCommand, *inst.thread).AsyncInvoke(topic);
}

// ---------------------------------------------------------------------------

std::string MqttBridge::MqttTopic(const std::string& topic) {
    const auto& prefix = GetInstance().options.topicPrefix;
    return prefix.empty() ? topic : prefix + "/" + topic;
}

bool MqttBridge::IsConnected() {
    return GetInstance().connected;
}

void MqttBridge::RaiseEvent(const std::string& text) {
    JsonTopics::RaiseEvent("MQTT: " + text);
}

bool MqttBridge::Start(const Options& options) {
    auto& inst = GetInstance();
    if (inst.thread) {
        if (options.brokerUri != inst.options.brokerUri || options.topicPrefix != inst.options.topicPrefix)
            RaiseEvent("Start() while running: the new options are ignored (Stop() first)");
        return true;
    }

    inst.options = options;
    if (inst.options.clientId.empty())
        inst.options.clientId = (inst.options.topicPrefix.empty() ? std::string("dmq") : inst.options.topicPrefix) + "-bridge";
    if (inst.options.reconnectSec < 1)
        inst.options.reconnectSec = 1;      // 0 would queue a connect attempt every loop
    inst.reportedUnreachable = false;

    MQTTClient client = nullptr;
    int rc = MQTTClient_create(&client, inst.options.brokerUri.c_str(), inst.options.clientId.c_str(),
                               MQTTCLIENT_PERSISTENCE_NONE, nullptr);
    if (rc != MQTTCLIENT_SUCCESS) {
        RaiseEvent("cannot create MQTT client for " + inst.options.brokerUri + " (rc=" + std::to_string(rc) + ")");
        return false;
    }
    rc = MQTTClient_setCallbacks(client, nullptr, &MqttBridgePaho::ConnectionLost, &MqttBridgePaho::MessageArrived, nullptr);
    if (rc != MQTTCLIENT_SUCCESS) {
        MQTTClient_destroy(&client);
        RaiseEvent("cannot set MQTT callbacks (rc=" + std::to_string(rc) + ")");
        return false;
    }
    inst.client = client;

    // DROP: a slow or unreachable broker must never stall the JsonTopics layer.
    auto thread = std::make_unique<dmq::os::Thread>("MqttBridge", BRIDGE_QUEUE_SIZE, dmq::os::FullPolicy::DROP);
    thread->SetDroppedHandler(dmq::MakeDelegate(&MqttBridge::OnQueueFull));
    if (!thread->CreateThread()) {
        MQTTClient_destroy(&client);
        inst.client = nullptr;
        RaiseEvent("cannot create the bridge thread");
        return false;
    }
    inst.thread = std::move(thread);

    inst.running = true;
    JsonTopics::AddSink(&inst.sink);
    inst.supervisor = std::thread(&MqttBridge::SupervisorLoop);
    return true;
}

void MqttBridge::Stop() {
    auto& inst = GetInstance();
    if (!inst.thread) return;

    // No new messages, then no reconnects, then drain the bridge thread.
    JsonTopics::RemoveSink(&inst.sink);
    inst.running = false;
    if (inst.supervisor.joinable()) inst.supervisor.join();
    inst.thread->ExitThread();

    // Only this thread uses the client now (Paho's own thread aside).
    MQTTClient client = static_cast<MQTTClient>(inst.client);
    if (inst.connected.exchange(false)) {
        std::string topic = MqttTopic(ONLINE_TOPIC);
        MQTTClient_deliveryToken token = 0;
        if (MQTTClient_publish(client, topic.c_str(), ONLINE_FALSE_LEN, ONLINE_FALSE, 1, 1, &token) == MQTTCLIENT_SUCCESS)
            MQTTClient_waitForCompletion(client, token, 1000);
        MQTTClient_disconnect(client, 1000);
    }
    MQTTClient_destroy(&client);
    inst.client = nullptr;
    inst.thread.reset();
    inst.connectQueued = false;
    inst.resubscribe = false;
    // Whatever the rate limit held back
    ReportDrops(0);
    ReportPublishFailures(0, "");
}

void MqttBridge::SupervisorLoop() {
    auto& inst = GetInstance();
    while (inst.running) {
        // Connect on the bridge thread, the only thread that sends. Not a
        // blocking call: the thread's DROP policy could discard it. One at a
        // time: an attempt can take longer than reconnectSec, and queuing one
        // per period would fill the queue during a long outage.
        // (A dropped one is cleared by OnQueueFull(), so the next period retries.)
        if (!inst.connected && !inst.connectQueued.exchange(true))
            dmq::MakeDelegate(&MqttBridge::Connect, *inst.thread).AsyncInvoke();
        if (inst.connected && inst.resubscribe.exchange(false))
            dmq::MakeDelegate(&MqttBridge::SubscribeAll, *inst.thread).AsyncInvoke();
        // Sleep in short steps so Stop() isn't held up.
        for (int i = 0; i < inst.options.reconnectSec * 10 && inst.running; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

void MqttBridge::Connect() {
    auto& inst = GetInstance();
    struct Done {     // the supervisor may queue the next attempt after this one
        ~Done() { GetInstance().connectQueued = false; }
    } done;
    if (inst.connected || !inst.running) return;
    MQTTClient client = static_cast<MQTTClient>(inst.client);

    std::string onlineTopic = MqttTopic(ONLINE_TOPIC);
    MQTTClient_willOptions will = MQTTClient_willOptions_initializer;
    will.topicName = onlineTopic.c_str();
    will.message = ONLINE_FALSE;
    will.retained = 1;
    will.qos = 1;

    MQTTClient_connectOptions opts = MQTTClient_connectOptions_initializer;
    opts.keepAliveInterval = inst.options.keepAliveSec;
    opts.cleansession = 1;
    opts.connectTimeout = CONNECT_TIMEOUT_SEC;
    opts.will = &will;

    int rc = MQTTClient_connect(client, &opts);
    if (rc != MQTTCLIENT_SUCCESS) {
        // Report the first failure of a run of failures, not every retry.
        if (!inst.reportedUnreachable) {
            RaiseEvent("cannot connect to " + inst.options.brokerUri + " (rc=" + std::to_string(rc)
                       + "); retrying every " + std::to_string(inst.options.reconnectSec) + " s");
            inst.reportedUnreachable = true;
        }
        return;
    }
    inst.reportedUnreachable = false;

    // Command topics (clean session: subscribe on every connect).
    inst.resubscribe = false;
    auto accepted = JsonTopics::AcceptedTopics();
    for (const auto& topic : accepted) {
        std::string commandTopic = MqttTopic(topic) + COMMAND_SUFFIX;
        if (MQTTClient_subscribe(client, commandTopic.c_str(), 1) != MQTTCLIENT_SUCCESS)
            RaiseEvent("cannot subscribe to " + commandTopic);
    }

    Publish(onlineTopic, ONLINE_TRUE, ONLINE_TRUE_LEN, 1, true);

    // Connected BEFORE the snapshot below: a message published from here on is
    // queued behind this function, so it's sent after the replay and the
    // newest value always goes out last.
    inst.connected = true;

    // Current state, including anything published before this connection.
    auto exposed = JsonTopics::ExposedTopics();
    for (const auto& [topic, json] : JsonTopics::LatchedValues()) {
        int qos = 1;
        for (const auto& [t, options] : exposed)
            if (t == topic) qos = QosFor(options);
        Publish(MqttTopic(topic), json.data(), static_cast<int>(json.size()), qos, true);
    }
    RaiseEvent("connected to " + inst.options.brokerUri + " as " + inst.options.clientId
               + (accepted.empty() ? "" : " (" + std::to_string(accepted.size()) + " command topic(s))"));
}

void MqttBridge::Send(std::string mqttTopic, std::string payload, bool retained, int qos) {
    auto& inst = GetInstance();
    if (!inst.connected)
        return;     // latched values are re-published by Connect()
    Publish(mqttTopic, payload.data(), static_cast<int>(payload.size()), qos, retained);
}

// Bridge thread. A failed publish is reported (rate-limited); a lost
// connection also ends "connected", so the supervisor reconnects.
bool MqttBridge::Publish(const std::string& mqttTopic, const char* data, int len, int qos, bool retained) {
    auto& inst = GetInstance();
    MQTTClient_deliveryToken token = 0;
    int rc = MQTTClient_publish(static_cast<MQTTClient>(inst.client), mqttTopic.c_str(),
                                len, data, qos, retained ? 1 : 0, &token);
    if (rc == MQTTCLIENT_SUCCESS)
        return true;
    if (rc == MQTTCLIENT_DISCONNECTED) {
        if (inst.connected.exchange(false))
            RaiseEvent("connection lost while publishing " + mqttTopic);
        return false;
    }
    // E.g. too many QoS 1 messages in flight: the message is lost
    ++inst.publishFailures;
    if (ReportDue(inst.lastPublishReportMs, SteadyMs()))
        ReportPublishFailures(rc, mqttTopic);
    return false;
}

void MqttBridge::ReportPublishFailures(int rc, const std::string& mqttTopic) {
    const uint32_t count = GetInstance().publishFailures.exchange(0);
    if (count == 0)
        return;
    RaiseEvent("publish failed: " + std::to_string(count) + " message(s) lost"
               + (mqttTopic.empty() ? std::string() : ", last on " + mqttTopic + " (rc=" + std::to_string(rc) + ")"));
}

// Bridge thread: a SubscribeCommand() was dropped by the full queue
void MqttBridge::SubscribeAll() {
    for (const auto& topic : JsonTopics::AcceptedTopics())
        SubscribeCommand(topic);
}

void MqttBridge::SubscribeCommand(std::string topic) {
    // Accepted after connecting; Connect() covers topics accepted earlier.
    auto& inst = GetInstance();
    if (!inst.connected) return;
    std::string commandTopic = MqttTopic(topic) + COMMAND_SUFFIX;
    if (MQTTClient_subscribe(static_cast<MQTTClient>(inst.client), commandTopic.c_str(), 1) != MQTTCLIENT_SUCCESS)
        RaiseEvent("cannot subscribe to " + commandTopic);
}

void MqttBridge::OnQueueFull(size_t depth) {
    // Runs synchronously on the JsonTopics thread: count, and report at most
    // once per interval. Stop() reports what's left.
    auto& inst = GetInstance();
    ++inst.queueDrops;
    // The dropped call may have been a Connect() or a SubscribeCommand(): the
    // call site can't tell. (A dropped Send() also lands here: then this costs
    // one redundant SubscribeAll() or Connect() per reconnect period.) Let the supervisor queue a connect attempt again
    // (Connect() returns at once if connected) and subscribe every command
    // topic again (idempotent).
    inst.connectQueued = false;
    inst.resubscribe = true;
    if (ReportDue(inst.lastDropReportMs, SteadyMs()))
        ReportDrops(depth);
}

void MqttBridge::ReportDrops(size_t depth) {
    const uint32_t count = GetInstance().queueDrops.exchange(0);
    if (count == 0)
        return;
    RaiseEvent("queue full" + (depth > 0 ? " (" + std::to_string(depth) + " queued)" : std::string())
               + ": dropped " + std::to_string(count) + " outbound message(s); broker slow or unreachable");
}
