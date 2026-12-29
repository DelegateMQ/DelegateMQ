// SpyBridge.cpp
// @see https://github.com/DelegateMQ/DelegateMQ
// Desktop front end of dmq::databus::SpyReporter.

#include "SpyBridge.h"
#include "delegate-mq/extras/util/ThreadMonitor.h"
#include <iostream>

namespace {
    /// Desktop bursts (a startup replay, a busy GUI) need more room than the
    /// library default, which is sized for a board.
    constexpr size_t DESKTOP_QUEUE_SIZE = 200;
}

bool SpyBridge::Start(const std::string& address, uint16_t port, const std::string& nodeId) {
    if (!Init(address, port, TransportType::UNICAST, nodeId))
        return false;
    std::cout << "[SpyBridge] Started Unicast bridge to " << address << ":" << port << " (Node: " << nodeId << ")" << std::endl;
    return true;
}

bool SpyBridge::StartMulticast(const std::string& groupAddr, uint16_t port, const std::string& nodeId, const std::string& localInterface) {
    if (!Init(groupAddr, port, TransportType::MULTICAST, nodeId, localInterface))
        return false;
    std::cout << "[SpyBridge] Started Multicast bridge to " << groupAddr << ":" << port << " using interface " << localInterface << " (Node: " << nodeId << ")" << std::endl;
    return true;
}

bool SpyBridge::Init(const std::string& address, uint16_t port, TransportType type, const std::string& nodeId, const std::string& localInterface) {
    auto& instance = GetInstance();
    if (instance.bridge) return true;

    // Without a socket every message would fail to send: don't start
    if (!instance.transport.Open(address, port, type == TransportType::MULTICAST, localInterface)) {
        std::cerr << "[SpyBridge] ERROR - could not open UDP to " << address << ":" << port << std::endl;
        instance.transport.Close();
        return false;
    }

    // The library bridge: DataBus::Monitor() on its own DROP-policy thread,
    // one framed SpyPacket per message through the socket above
    auto bridge = std::make_unique<dmq::databus::SpyReporter>(DESKTOP_QUEUE_SIZE);
    if (!bridge->Start(instance.transport, nodeId.c_str())) {
        std::cerr << "[SpyBridge] ERROR - failed to start the bridge thread" << std::endl;
        bridge->Stop();
        instance.transport.Close();
        return false;
    }
    dmq::util::ThreadMonitor::Register(&bridge->GetThread());
    instance.bridge = std::move(bridge);
    return true;
}

void SpyBridge::Stop() {
    auto& instance = GetInstance();
    if (!instance.bridge) return;

    instance.bridge->Stop();
    // Init() registered the thread with ThreadMonitor: remove it before it's
    // destroyed, or the monitor's next poll reads a freed thread.
    dmq::util::ThreadMonitor::Deregister(&instance.bridge->GetThread());
    instance.bridge.reset();
    instance.transport.Close();
}

dmq::databus::SpyReporter* SpyBridge::GetReporter() {
    return GetInstance().bridge.get();
}

uint32_t SpyBridge::GetDropped() {
    auto& instance = GetInstance();
    return instance.bridge ? instance.bridge->GetDropped() : 0;
}
