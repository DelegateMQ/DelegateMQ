#include "System.h"
#include "Logger.h"
#include "RemoteConfig.h"
#include "Constants.h"
#include "messages/CentrifugeSpeedMsg.h"
#include "messages/FaultMsg.h"
#include "delegate-mq/extras/util/ThreadMonitor.h"
#include "SpyBridge.h"
#include "delegate-mq/extras/databus/SpyLogSink.h"
#include "delegate-mq/extras/util/LogSinks.h"
#include "NodeBridge.h"
#include <cstdio>

using namespace dmq;
using namespace dmq::os;
using namespace dmq::util;

namespace cellutron {

System::System()
    : m_thread("Safety_SystemThread", dmq::DEFAULT_QUEUE_SIZE, FullPolicy::FAULT, dmq::DEFAULT_DISPATCH_TIMEOUT, "Safety")
    , m_heartbeat("Safety", topics::SAFETY_HEARTBEAT, m_thread)
{
}

void System::Initialize() {
    DMQ_LOG_INF("Safety", "System initializing...");

    cellutron::RegisterSerializers();
    cellutron::RegisterStringifiers();
    
    // Register thread for monitoring
    ThreadMonitor::Register(&m_thread);
    ThreadMonitor::Enable();

#ifndef DMQ_THREAD_STDLIB
    m_thread.SetPriority(PRIORITY_PROCESS);
#endif
    m_thread.CreateThread(WATCHDOG_TIMEOUT);

    SetupLocalSubscriptions();
    SetupNetwork();
    SetupWatchdog();

    m_heartbeat.Start();

    DMQ_LOG_INF("Safety", "System ready.");
}

void System::Shutdown() {
    // Stop the sources first: the network, then this thread's emitters; the
    // RPM watch goes only after the thread that runs its callbacks has exited
    m_network.Stop();
    m_heartbeat.Stop();
    m_speedConn.Disconnect();
    m_faultConn.Disconnect();
    m_thread.ExitThread();
    m_rpmWatch.reset();
}

void System::SetupLocalSubscriptions() {
    // Intentional safety latch: once faulted, the fault is NOT cleared automatically.
    // Recovery requires a deliberate operator action (system restart). This prevents
    // the safety node from silently resuming enforcement after a fault event.
    m_speedConn = dmq::databus::DataBus::Subscribe<CentrifugeSpeedMsg>(topics::CMD_CENTRIFUGE_SPEED, dmq::MakeDelegate(this, &System::OnSpeed), &m_thread);
    m_faultConn = dmq::databus::DataBus::Subscribe<FaultMsg>(topics::FAULT, dmq::MakeDelegate(this, &System::OnFault), &m_thread);

    // The measured speed, independent of what the controller commands. Use
    // explicit 'new' so the XALLOCATOR operator new is called.
    m_rpmWatch.reset(new dmq::databus::DeadlineSubscription<CentrifugeSpeedMsg>(
        topics::RPM,
        RPM_TIMEOUT,
        dmq::MakeDelegate(this, &System::OnRpm),
        dmq::MakeDelegate(this, &System::OnRpmLost),
        &m_thread));
}

void System::OnSpeed(const CentrifugeSpeedMsg& msg) {
    if (!m_speedGuard.IsNewer(msg)) {
        return;
    }
    CheckSpeed("setpoint", msg.rpm);
}

void System::OnRpm(const CentrifugeSpeedMsg& msg) {
    // No sequence guard: each reading is a fresh measurement, and an old one
    // arriving late is still a real speed the centrifuge had
    CheckSpeed("measured speed", msg.rpm);
}

void System::CheckSpeed(const char* what, uint16_t rpm) {
    if (rpm > MAX_CENTRIFUGE_RPM) {
        if (!m_faulted) {
            m_faulted = true;
            DMQ_LOG_ERR("Safety", "Centrifuge %s exceeded limit! (%u RPM). TRIGGERING FAULT.", what, rpm);
            dmq::databus::DataBus::Publish<FaultMsg>(topics::FAULT, { FAULT_OVERSPEED });
        } else {
            DMQ_LOG_INF("Safety", "Overspeed still active (%s %u RPM). System already faulted.", what, rpm);
        }
    }
}

void System::OnRpmLost() {
    // Compare durations, not .count(): dmq::Duration is the clock's own unit
    if (m_faulted || dmq::Clock::now() - m_startTime < HEARTBEAT_WARMUP) {
        return;
    }
    m_faulted = true;
    DMQ_LOG_ERR("Safety", "No measured centrifuge RPM for %lld ms. TRIGGERING FAULT.",
        (long long)std::chrono::duration_cast<std::chrono::milliseconds>(RPM_TIMEOUT).count());
    dmq::databus::DataBus::Publish<FaultMsg>(topics::FAULT, { FAULT_RPM_LOST });
}

void System::OnFault(const FaultMsg&) {
    // NOTE: IsNewer() guard intentionally omitted for faults. Prioritize safety
    // over ordering; a "nuisance trip" from an old fault is safer than missing 
    // a trip due to a sequencing race.
    m_faulted = true;
}

void System::OnDataBusError(const dmq::xstring& topic, dmq::DelegateError error) {
    DMQ_LOG_ERR("Safety", "DataBus ERROR - topic=%s error=%d", topic.c_str(), static_cast<int>(error));
}

void System::OnPeerStateChanged(const dmq::xstring& peerName, bool up) {
    if (up)
        DMQ_LOG_INF("Safety", "link to %s up", peerName.c_str());
    else
        DMQ_LOG_WRN("Safety", "link to %s DOWN (no heartbeat ACK)", peerName.c_str());
}

void System::OnDeliveryFailed(const dmq::xstring& peerName, dmq::DelegateRemoteId id, uint16_t seqNum) {
    DMQ_LOG_ERR("Safety", "delivery to %s failed (id=%u seq=%u, retries exhausted)",
           peerName.c_str(), id, seqNum);
}

void System::OnPeerCapExceeded(const dmq::xstring& peerName, size_t count) {
    DMQ_LOG_WRN("Safety", "unacked-message cap exceeded for %s (%zu messages)", peerName.c_str(), count);
}

void System::OnPeerPendingExceeded(const dmq::xstring& peerName, size_t remaining) {
    DMQ_LOG_WRN("Safety", "retry backlog not draining fast enough for %s (%zu remaining)", peerName.c_str(), remaining);
}

void System::OnPeerSendStatus(const dmq::xstring& peerName, dmq::DelegateRemoteId id, uint16_t seqNum,
                               dmq::util::TransportMonitor::Status status) {
    // TIMEOUT means a retry is in flight -- distinct from OnDeliveryFailed, which
    // fires once, only after the retry budget is exhausted. SUCCESS (every acked
    // RELIABLE message) is intentionally not logged here to avoid flooding output.
    if (status == dmq::util::TransportMonitor::Status::TIMEOUT) {
        DMQ_LOG_INF("Safety", "still retrying delivery to %s (id=%u seq=%u)",
               peerName.c_str(), id, seqNum);
    }
}

void System::OnDuplicateDropped(dmq::DelegateRemoteId id, uint16_t seqNum, uint8_t nodeId) {
    DMQ_LOG_WRN("Safety", "duplicate dropped (id=%u seq=%u node=%u)",
                static_cast<unsigned>(id), static_cast<unsigned>(seqNum), static_cast<unsigned>(nodeId));
}

void System::SetupNetwork() {
    SpyBridge::Start("127.0.0.1", 9999, "Safety");
    // DMQ_LOG_* lines (this app's and the library's) to the console, and to
    // dmq-spy as "log/<level>/<tag>", next to this node's DataBus traffic
    if (auto* reporter = SpyBridge::GetReporter())
        dmq::databus::SpyLogSink::Attach(*reporter, &dmq::log::StdioSink);
    NodeBridge::StartMulticast("Safety", "239.1.1.1", 9998);
    NodeBridge::Watch(m_network);   // link health in dmq-monitor's Health column

    m_dataBusErrorConn = dmq::databus::DataBus::SubscribeError(dmq::MakeDelegate(this, &System::OnDataBusError));

    if (!m_network.Start("Safety", /*listenPort=*/5013))
        DMQ_LOG_ERR("Safety", "failed to start network on UDP 5013");

    m_deliveryFailedConn = m_network.OnDeliveryFailed.Connect(dmq::MakeDelegate(this, &System::OnDeliveryFailed));
    // Peer up/down from heartbeat ACKs: a peer that crashed, or a lost network
    m_peerStateConn = m_network.OnPeerStateChanged.Connect(dmq::MakeDelegate(this, &System::OnPeerStateChanged));
    m_network.SetHeartbeat(HEARTBEAT_PERIOD, HEARTBEAT_TIMEOUT);
    m_capExceededConn = m_network.OnPeerCapExceeded.Connect(dmq::MakeDelegate(this, &System::OnPeerCapExceeded));
    m_pendingExceededConn = m_network.OnPeerPendingExceeded.Connect(dmq::MakeDelegate(this, &System::OnPeerPendingExceeded));
    m_sendStatusConn = m_network.OnPeerSendStatus.Connect(dmq::MakeDelegate(this, &System::OnPeerSendStatus));
    m_dupDroppedConn = m_network.OnDuplicateDropped.Connect(dmq::MakeDelegate(this, &System::OnDuplicateDropped));

    // Incoming Topics
    m_network.Receive<CentrifugeSpeedMsg>(topics::CMD_CENTRIFUGE_SPEED, RID_CENTRIFUGE_SPEED, serSpeed);
    m_network.Receive<CentrifugeSpeedMsg>(topics::RPM,                  RID_CENTRIFUGE_STATUS, serSpeed);
    m_network.Receive<HeartbeatMsg>      (topics::CONTROLLER_HEARTBEAT,  RID_CONTROLLER_HB,   serHeartbeat);
    m_network.Receive<HeartbeatMsg>      (topics::GUI_HEARTBEAT,          RID_GUI_HB,          serHeartbeat);
    m_network.Receive<FaultMsg>          (topics::FAULT,                  RID_FAULT_EVENT,     serFault);

    // Remote peers
    if (!m_network.AddPeer("Controller", "127.0.0.1", /*udpPort=*/5011))
        DMQ_LOG_ERR("Safety", "failed to add Controller peer");
    if (!m_network.AddPeer("GUI",        "127.0.0.1", /*udpPort=*/5010))
        DMQ_LOG_ERR("Safety", "failed to add GUI peer");

    // Outgoing Topics
    using Rel = dmq::databus::Reliability;
    m_network.Send<FaultMsg>    (topics::FAULT,            RID_FAULT_EVENT, serFault,    Rel::RELIABLE);
    m_network.Send<HeartbeatMsg>(topics::SAFETY_HEARTBEAT, RID_SAFETY_HB,  serHeartbeat);
}

void System::SetupWatchdog() {
    m_heartbeat.MonitorNode(topics::CONTROLLER_HEARTBEAT, FAULT_CONTROLLER_LOST, "Controller");
    m_heartbeat.MonitorNode(topics::GUI_HEARTBEAT, FAULT_GUI_LOST, "GUI");
}

} // namespace cellutron
