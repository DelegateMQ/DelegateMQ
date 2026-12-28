#include "System.h"
#include "Logger.h"
#include "ui/UI.h"
#include "logs/Logs.h"
#include "alarms/Alarms.h"
#include "RemoteConfig.h"
#include "Constants.h"
#include "delegate-mq/extras/util/ThreadMonitor.h"
#include "delegate-mq/extras/util/ThreadMonitorSer.h"
#include "SpyBridge.h"
#include "delegate-mq/extras/databus/SpyLogSink.h"
#include "delegate-mq/extras/util/LogSinks.h"
#include "NodeBridge.h"

using namespace dmq;
using namespace dmq::os;
using namespace dmq::util;

namespace cellutron {

System::System()
    : m_thread("GUI_SystemThread", dmq::DEFAULT_QUEUE_SIZE, FullPolicy::FAULT, dmq::DEFAULT_DISPATCH_TIMEOUT, "GUI")
    , m_backgroundTimer("GUI_TimerThread", 0, FullPolicy::FAULT, dmq::DEFAULT_DISPATCH_TIMEOUT, "GUI")
    , m_heartbeat("GUI", topics::GUI_HEARTBEAT, m_thread)
{
}

System::~System() {
    Shutdown();
}

void System::Initialize() {
    if (m_initialized) return;
    m_initialized = true;
    DMQ_LOG_INF("GUI", "System initializing...");

    cellutron::RegisterSerializers();
    cellutron::RegisterStringifiers();
    
    // Register threads for monitoring
    ThreadMonitor::Register(&m_thread);
    ThreadMonitor::Register(&m_backgroundTimer);

    if (!m_thread.CreateThread(WATCHDOG_TIMEOUT))
        DMQ_LOG_ERR("GUI", "failed to create GUI_SystemThread");

    SetupNetwork();
    SetupWatchdog();

    // After SetupNetwork(): NodeBridge subscribes to the ThreadStats it publishes
    ThreadMonitor::Enable();
    
    util::Logs::GetInstance().Initialize();
    util::Alarms::GetInstance().Initialize();

    StartTimerThread();

    m_heartbeat.Start();

    DMQ_LOG_INF("GUI", "System ready.");
}

void System::Shutdown() {
    if (!m_initialized) return;
    m_initialized = false;

    // Stop the sources first and the sinks last (APP-GUIDE, Shutdown order).
    // 1. The tools and the network: no more inbound publishes or reports
    ThreadMonitor::Disable();
    NodeBridge::Stop();
    dmq::databus::SpyLogSink::Detach();
    SpyBridge::Stop();
    m_network.Stop();

    // 2. The timer loop: no timer fires after this
    m_timerRunning = false;
    m_backgroundTimer.ExitThread();

    // 3. The subsystems: each disconnects, exits its thread, then destroys
    //    what its queued callbacks use
    gui::UI::GetInstance().Shutdown();
    util::Alarms::GetInstance().Shutdown();
    util::Logs::GetInstance().Shutdown();

    m_heartbeat.Stop();
    m_dataBusErrorConn.Disconnect();
    m_deliveryFailedConn.Disconnect();
    m_peerStateConn.Disconnect();
    m_capExceededConn.Disconnect();
    m_pendingExceededConn.Disconnect();
    m_sendStatusConn.Disconnect();
    m_dupDroppedConn.Disconnect();
    m_thread.ExitThread();

    // The UI is gone: log to the console again
    dmq::SetLogHandler(&dmq::log::StdioSink);
}

void System::OnDataBusError(const dmq::xstring& topic, dmq::DelegateError error) {
    DMQ_LOG_ERR("GUI", "DataBus ERROR - topic=%s error=%d", topic.c_str(), static_cast<int>(error));
}

void System::OnPeerStateChanged(const dmq::xstring& peerName, bool up) {
    if (up)
        DMQ_LOG_INF("GUI", "link to %s up", peerName.c_str());
    else
        DMQ_LOG_WRN("GUI", "link to %s DOWN (no heartbeat ACK)", peerName.c_str());
}

void System::OnDeliveryFailed(const dmq::xstring& peerName, dmq::DelegateRemoteId id, uint16_t seqNum) {
    DMQ_LOG_ERR("GUI", "delivery to %s failed (id=%u seq=%u, retries exhausted)",
                peerName.c_str(), id, seqNum);
}

void System::OnPeerCapExceeded(const dmq::xstring& peerName, size_t count) {
    DMQ_LOG_WRN("GUI", "unacked-message cap exceeded for %s (%zu messages)", peerName.c_str(), count);
}

void System::OnPeerPendingExceeded(const dmq::xstring& peerName, size_t remaining) {
    DMQ_LOG_WRN("GUI", "retry backlog not draining fast enough for %s (%zu remaining)", peerName.c_str(), remaining);
}

void System::OnPeerSendStatus(const dmq::xstring& peerName, dmq::DelegateRemoteId id, uint16_t seqNum,
                               dmq::util::TransportMonitor::Status status) {
    // TIMEOUT means a retry is in flight -- distinct from OnDeliveryFailed, which
    // fires once, only after the retry budget is exhausted. SUCCESS (every acked
    // RELIABLE message) is intentionally not logged here to avoid flooding output.
    if (status == dmq::util::TransportMonitor::Status::TIMEOUT) {
        DMQ_LOG_INF("GUI", "still retrying delivery to %s (id=%u seq=%u)",
                    peerName.c_str(), id, seqNum);
    }
}

void System::OnDuplicateDropped(dmq::DelegateRemoteId id, uint16_t seqNum, uint8_t nodeId) {
    DMQ_LOG_WRN("GUI", "duplicate dropped (id=%u seq=%u node=%u)",
                static_cast<unsigned>(id), static_cast<unsigned>(seqNum), static_cast<unsigned>(nodeId));
}

void System::SetupNetwork() {
    SpyBridge::Start("127.0.0.1", 9999, "GUI");
    // DMQ_LOG_* lines (this app's and the library's) to the UI's System Logs
    // pane (stdout would draw over the screen), and to dmq-spy as
    // "log/<level>/<tag>", next to this node's DataBus traffic
    if (auto* reporter = SpyBridge::GetReporter())
        dmq::databus::SpyLogSink::Attach(*reporter, &gui::UI::LogSink);
    else
        dmq::SetLogHandler(&gui::UI::LogSink);
    NodeBridge::StartMulticast("GUI", "239.1.1.1", 9998);
    NodeBridge::Watch(m_network);   // link health in dmq-monitor's Health column

    m_dataBusErrorConn = dmq::databus::DataBus::SubscribeError(dmq::MakeDelegate(this, &System::OnDataBusError));

    if (!m_network.Start("GUI", /*listenPort=*/5010))
        DMQ_LOG_ERR("GUI", "failed to start network on UDP 5010");

    m_deliveryFailedConn = m_network.OnDeliveryFailed.Connect(dmq::MakeDelegate(this, &System::OnDeliveryFailed));
    // Peer up/down from heartbeat ACKs: a peer that crashed, or a lost network
    m_peerStateConn = m_network.OnPeerStateChanged.Connect(dmq::MakeDelegate(this, &System::OnPeerStateChanged));
    m_network.SetHeartbeat(HEARTBEAT_PERIOD, HEARTBEAT_TIMEOUT);
    m_capExceededConn = m_network.OnPeerCapExceeded.Connect(dmq::MakeDelegate(this, &System::OnPeerCapExceeded));
    m_pendingExceededConn = m_network.OnPeerPendingExceeded.Connect(dmq::MakeDelegate(this, &System::OnPeerPendingExceeded));
    m_sendStatusConn = m_network.OnPeerSendStatus.Connect(dmq::MakeDelegate(this, &System::OnPeerSendStatus));
    m_dupDroppedConn = m_network.OnDuplicateDropped.Connect(dmq::MakeDelegate(this, &System::OnDuplicateDropped));

    // Incoming Topics
    m_network.Receive<RunStatusMsg>      (topics::STATUS_RUN,          RID_RUN_STATUS,       serRun);
    m_network.Receive<CentrifugeSpeedMsg>(topics::CMD_CENTRIFUGE_SPEED, RID_CENTRIFUGE_SPEED, serSpeed);
    m_network.Receive<CentrifugeSpeedMsg>(topics::RPM,                  RID_CENTRIFUGE_STATUS, serSpeed);
    m_network.Receive<FaultMsg>          (topics::FAULT,               RID_FAULT_EVENT,      serFault);
    m_network.Receive<ActuatorStatusMsg> (topics::STATUS_ACTUATOR,     RID_ACTUATOR_STATUS,  serActuator);
    m_network.Receive<SensorStatusMsg>   (topics::STATUS_SENSOR,       RID_SENSOR_STATUS,    serSensor);
    m_network.Receive<HeartbeatMsg>      (topics::SAFETY_HEARTBEAT,    RID_SAFETY_HB,        serHeartbeat);
    m_network.Receive<HeartbeatMsg>      (topics::CONTROLLER_HEARTBEAT, RID_CONTROLLER_HB,   serHeartbeat);

    // Remote peers
    if (!m_network.AddPeer("Controller", "127.0.0.1", /*udpPort=*/5011))
        DMQ_LOG_ERR("GUI", "failed to add Controller peer");
    if (!m_network.AddPeer("Safety",     "127.0.0.1", /*udpPort=*/5013))
        DMQ_LOG_ERR("GUI", "failed to add Safety peer");

    // Outgoing Topics — commands use RELIABLE (ACK + retry); heartbeat uses UNRELIABLE
    using Rel = dmq::databus::Reliability;
    m_network.Send<StartProcessMsg>(topics::CMD_RUN,      RID_START_PROCESS, serStart,    Rel::RELIABLE);
    m_network.Send<StopProcessMsg> (topics::CMD_ABORT,    RID_STOP_PROCESS,  serStop,     Rel::RELIABLE);
    m_network.Send<FaultMsg>       (topics::FAULT,        RID_FAULT_EVENT,   serFault,    Rel::RELIABLE);
    m_network.Send<HeartbeatMsg>   (topics::GUI_HEARTBEAT, RID_GUI_HB,       serHeartbeat);
}

void System::SetupWatchdog() {
    m_heartbeat.MonitorNode(topics::CONTROLLER_HEARTBEAT, FAULT_CONTROLLER_LOST, "Controller");
    m_heartbeat.MonitorNode(topics::SAFETY_HEARTBEAT, FAULT_SAFETY_LOST, "Safety");
}

void System::StartTimerThread() {
    m_timerRunning = true;
    m_backgroundTimer.CreateThread();
    (void)dmq::MakeDelegate(this, &System::TimerTick, m_backgroundTimer).AsyncInvoke();
}

void System::TimerTick() {
    Timer::ProcessTimers();
    if (m_timerRunning) {
        Thread::Sleep(TIMER_TICK_PERIOD);
        (void)dmq::MakeDelegate(this, &System::TimerTick, m_backgroundTimer).AsyncInvoke();
    }
}

} // namespace cellutron
