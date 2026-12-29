// JsonTopics.cpp
// @see https://github.com/DelegateMQ/DelegateMQ
// Shared exposure layer for JSON bridges.

#include "JsonTopics.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <exception>
#include <iostream>

namespace {
    constexpr size_t QUEUE_SIZE = 500;
    /// Minimum time between "queue full" reports, so sustained backpressure
    /// doesn't flood OnEvent().
    constexpr int64_t DROP_REPORT_INTERVAL_MS = 5000;

    int64_t SteadyMs() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }
}

dmq::Signal<void(const std::string&)>& JsonTopics::OnEvent() {
    return GetInstance().onEvent;
}

void JsonTopics::RaiseEvent(const std::string& text) {
    auto& inst = GetInstance();
    if (inst.onEvent.Empty())
        std::cerr << "[JsonTopics] " << text << std::endl;
    else
        inst.onEvent(text);
}

dmq::os::Thread* JsonTopics::EnsureThread() {
    auto& inst = GetInstance();
    std::lock_guard<std::mutex> lock(inst.mutex);
    if (inst.thread) return inst.thread.get();
    // DROP: bridges must never stall DataBus publishers.
    auto thread = std::make_unique<dmq::os::Thread>("JsonTopics", QUEUE_SIZE, dmq::os::FullPolicy::DROP);
    thread->SetDroppedHandler(dmq::MakeDelegate(&JsonTopics::OnQueueFull));
    if (!thread->CreateThread()) {
        // Without the thread nothing is converted: say so, and let the
        // subscription deliver on the publisher's thread rather than nowhere
        std::cerr << "[JsonTopics] cannot create the JsonTopics thread: converting on the publishers' threads" << std::endl;
        return nullptr;
    }
    inst.thread = std::move(thread);
    return inst.thread.get();
}

void JsonTopics::Deliver(const std::string& topic, const std::string& json, const Options& options) {
    auto& inst = GetInstance();
    std::vector<ISink*> sinks;
    {
        std::lock_guard<std::mutex> lock(inst.mutex);
        if (options.latched)
            inst.latched[topic] = json;
        sinks = inst.sinks;
        inst.inFlight++;
    }
    CallSinks(sinks, [&](ISink* sink) { sink->OnMessage(topic, json, options); });
}

void JsonTopics::AddSink(ISink* sink) {
    auto& inst = GetInstance();
    std::lock_guard<std::mutex> lock(inst.mutex);
    if (std::find(inst.sinks.begin(), inst.sinks.end(), sink) == inst.sinks.end())
        inst.sinks.push_back(sink);
}

void JsonTopics::RemoveSink(ISink* sink) {
    auto& inst = GetInstance();
    std::unique_lock<std::mutex> lock(inst.mutex);
    inst.sinks.erase(std::remove(inst.sinks.begin(), inst.sinks.end(), sink), inst.sinks.end());
    // A callback already running (a delivery on the JsonTopics thread, an
    // Expose()/Accept() on an application thread) may hold a copy of the old
    // sink list: wait until only this thread's own callbacks, if any, remain.
    // Every new callback copies the list without the sink.
    const int own = CallDepth();
    inst.idle.wait(lock, [&] { return inst.inFlight <= own; });
}

std::vector<std::pair<std::string, JsonTopics::Options>> JsonTopics::ExposedTopics() {
    auto& inst = GetInstance();
    std::lock_guard<std::mutex> lock(inst.mutex);
    return { inst.exposed.begin(), inst.exposed.end() };
}

std::vector<std::string> JsonTopics::AcceptedTopics() {
    auto& inst = GetInstance();
    std::lock_guard<std::mutex> lock(inst.mutex);
    std::vector<std::string> topics;
    for (const auto& [topic, handler] : inst.accepted)
        topics.push_back(topic);
    return topics;
}

std::vector<std::pair<std::string, std::string>> JsonTopics::LatchedValues() {
    auto& inst = GetInstance();
    std::lock_guard<std::mutex> lock(inst.mutex);
    return { inst.latched.begin(), inst.latched.end() };
}

std::string JsonTopics::Printable(const std::string& text, size_t maxChars) {
    std::string out;
    for (size_t i = 0; i < text.size() && i < maxChars; ++i) {
        unsigned char c = static_cast<unsigned char>(text[i]);
        if (c < 0x20 || c == 0x7F) {
            char buf[8];
            snprintf(buf, sizeof(buf), "\\x%02x", c);
            out += buf;
        } else {
            out += static_cast<char>(c);
        }
    }
    if (text.size() > maxChars)
        out += "... (" + std::to_string(text.size()) + " bytes)";
    return out;
}

bool JsonTopics::Inbound(const std::string& topic, const std::string& payload, const char* source) {
    auto& inst = GetInstance();
    const std::string from = std::string(source) + ": ";
    InboundHandler handler;
    {
        std::lock_guard<std::mutex> lock(inst.mutex);
        auto it = inst.accepted.find(topic);
        if (it != inst.accepted.end())
            handler = it->second;
    }
    if (!handler) {
        RaiseEvent(from + "command on " + Printable(topic) + ", which isn't accepted: ignored");
        return false;
    }
    if (payload.size() > MAX_COMMAND_BYTES) {
        RaiseEvent(from + "rejected command on " + topic + ": " + std::to_string(payload.size())
                   + " bytes, over the " + std::to_string(MAX_COMMAND_BYTES) + "-byte limit");
        return false;
    }
    // The caller may be a C library's callback thread: nothing may escape
    try {
        if (handler(payload))
            return true;
        RaiseEvent(from + "rejected command on " + topic + ": " + Printable(payload));
    } catch (const std::exception& e) {
        RaiseEvent(from + "rejected command on " + topic + ": its converter threw (" + Printable(e.what())
                   + "): " + Printable(payload));
    } catch (...) {
        RaiseEvent(from + "rejected command on " + topic + ": its converter threw: " + Printable(payload));
    }
    return false;
}

void JsonTopics::OnQueueFull(size_t depth) {
    // Runs synchronously on the publishing thread: count, and report at most
    // once per interval. Shutdown() reports what's left.
    auto& inst = GetInstance();
    ++inst.queueDrops;
    int64_t now = SteadyMs();
    int64_t last = inst.lastDropReportMs;
    if (now - last < DROP_REPORT_INTERVAL_MS || !inst.lastDropReportMs.compare_exchange_strong(last, now))
        return;
    ReportDrops(depth);
}

void JsonTopics::ReportDrops(size_t depth) {
    const uint32_t count = GetInstance().queueDrops.exchange(0);
    if (count == 0)
        return;
    RaiseEvent("queue full" + (depth > 0 ? " (" + std::to_string(depth) + " queued)" : std::string())
               + ": dropped " + std::to_string(count) + " message(s) before JSON conversion");
}

void JsonTopics::Shutdown() {
    auto& inst = GetInstance();
    std::unique_ptr<dmq::os::Thread> thread;
    std::map<std::string, dmq::ScopedConnection> connections;
    {
        std::lock_guard<std::mutex> lock(inst.mutex);
        connections = std::move(inst.connections);
        inst.connections.clear();
        thread = std::move(inst.thread);
    }
    connections.clear();        // outside the lock: no DataBus call under it
    if (thread)
        thread->ExitThread();
    ReportDrops(0);
    std::lock_guard<std::mutex> lock(inst.mutex);
    inst.exposed.clear();
    inst.accepted.clear();
    inst.latched.clear();
    inst.sinks.clear();
}
