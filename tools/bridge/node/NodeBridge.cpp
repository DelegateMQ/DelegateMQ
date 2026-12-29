// NodeBridge.cpp
// @see https://github.com/DelegateMQ/DelegateMQ
// Desktop front end of dmq::databus::NodeReporter.

#include "NodeBridge.h"
#include "delegate-mq/extras/util/NetworkConnect.h"
#include <iostream>

dmq::databus::NodeReporter& NodeBridge::Reporter() {
    auto& instance = GetInstance();
    std::lock_guard<std::mutex> lock(instance.mutex);
    if (!instance.reporter)
        instance.reporter = std::make_unique<dmq::databus::NodeReporter>();
    return *instance.reporter;
}

bool NodeBridge::Start(const std::string& nodeId, const std::string& address, uint16_t port) {
    return Init(nodeId, address, port, false, "");
}

bool NodeBridge::StartMulticast(const std::string& nodeId, const std::string& groupAddr, uint16_t port, const std::string& localInterface) {
    return Init(nodeId, groupAddr, port, true, localInterface);
}

bool NodeBridge::Init(const std::string& nodeId, const std::string& address, uint16_t port,
                      bool isMulticast, const std::string& localInterface) {
    auto& instance = GetInstance();
    if (instance.started) return true;

    if (!instance.transport.Open(address, port, isMulticast, localInterface)) {
        std::cerr << "[NodeBridge] ERROR - could not open UDP to " << address << ":" << port << std::endl;
        instance.transport.Close();
        return false;
    }

    // gethostname() needn't terminate a name that fills the buffer
    char hostname[256] = {};
    if (gethostname(hostname, sizeof(hostname) - 1) != 0)
        hostname[0] = '\0';
    hostname[sizeof(hostname) - 1] = '\0';

    // Self-reported address: the multicast interface if one was given, else the
    // first non-loopback IPv4 address. dmq-monitor keys its rows on nodeId + this,
    // so same-named nodes on different machines get separate rows.
    const std::string ipAddress = (isMulticast && !localInterface.empty() && localInterface != "0.0.0.0")
        ? localInterface
        : std::string(dmq::util::NetworkContext::GetLocalAddress().c_str());

    if (!Reporter().Start(instance.transport, nodeId.c_str(), ipAddress.c_str(), hostname)) {
        std::cerr << "[NodeBridge] ERROR - failed to start the reporter thread" << std::endl;
        instance.transport.Close();
        return false;
    }
    instance.started = true;
    return true;
}

void NodeBridge::Stop() {
    auto& instance = GetInstance();
    std::unique_ptr<dmq::databus::NodeReporter> reporter;
    {
        std::lock_guard<std::mutex> lock(instance.mutex);
        reporter = std::move(instance.reporter);
    }
    if (reporter)
        reporter->Stop();               // also drops all Watch() connections
    if (instance.started) {
        instance.transport.Close();
        instance.started = false;
    }
}

uint32_t NodeBridge::GetDropped() {
    auto& instance = GetInstance();
    std::lock_guard<std::mutex> lock(instance.mutex);
    return instance.reporter ? instance.reporter->GetDropped() : 0;
}
