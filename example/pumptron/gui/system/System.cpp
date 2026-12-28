#include "System.h"
#include "NodeBridge.h"
#include "delegate-mq/extras/util/ThreadMonitor.h"
#include "util/Topology.h"
#include "messages/HeartbeatMsg.h"
#include "CoreDumpFile.h"

using namespace dmq;
using namespace dmq::databus;

namespace pumptron {

System::System()
    : m_thread("GUI_System", dmq::DEFAULT_QUEUE_SIZE, dmq::os::FullPolicy::FAULT)
    , m_timerThread("GUI_Timers")
{
}

bool System::Initialize(const Options& options, std::string& error)
{
    dmq::SetErrorHandler(&System::OnDmqError);
    m_busErrorConn = DataBus::SubscribeError(MakeDelegate(this, &System::OnBusError));
    m_unhandledConn = DataBus::SubscribeUnhandled(MakeDelegate(this, &System::OnUnhandled));
    // Before the link starts: the controller clears its stored dump as soon as
    // this node ACKs it, so it must never arrive with no subscriber.
    m_coreDumpConn = DataBus::Subscribe<CoreDumpMsg>(topics::CORE_DUMP,
        MakeDelegate(this, &System::OnCoreDump), &m_thread);

    if (!m_thread.CreateThread(WATCHDOG_TIMEOUT)) {
        error = "failed to create system thread";
        return false;
    }

    // Timer::ProcessTimers() drives every dmq::util::Timer in the process
    // (heartbeat, deadline watches, link receive/retry polling).
    m_timerRunning = true;
    if (!m_timerThread.CreateThread()) {
        error = "failed to create timer thread";
        return false;
    }
    MakeDelegate(this, &System::TimerLoop, m_timerThread).AsyncInvoke();

    if (options.link == LinkType::SERIAL) {
#if defined(PUMPTRON_HAVE_SERIAL)
        m_serial.emplace();
        if (m_serial->GetTransport().Create(options.serialPort.c_str(), options.baud) != 0) {
            error = "could not open serial port " + options.serialPort;
            m_serial.reset();
            return false;
        }
        ConfigureGuiLink(*m_serial);
        ConnectLinkSignals(*m_serial);
        m_serial->SetHeartbeat(HEARTBEAT_PERIOD, HEARTBEAT_TIMEOUT);
        m_linkStateConn = m_serial->OnLinkStateChanged.Connect(MakeDelegate(this, &System::OnLinkState));
        m_sendDroppedConn = m_serial->OnSendDropped.Connect(MakeDelegate(this, &System::OnSendDropped));
        if (!m_serial->Start("Controller", SerialLinkT::RecvMode::INTERNAL_THREAD, WATCHDOG_TIMEOUT)) {
            error = "failed to start serial link";
            return false;
        }
        m_linkDescription = "Serial " + options.serialPort + " @ " + std::to_string(options.baud);
#else
        error = "this build has no serial support (libserialport not found at configure time)";
        return false;
#endif
    } else {
        m_udp.emplace();
        ConfigureGuiLink(*m_udp);
        ConnectLinkSignals(*m_udp);
        m_udp->SetHeartbeat(HEARTBEAT_PERIOD, HEARTBEAT_TIMEOUT);
        m_linkStateConn = m_udp->OnPeerStateChanged.Connect(MakeDelegate(this, &System::OnLinkState));
        // Add the peer before Start() so an immediate QUERY sent in response to
        // the first incoming heartbeat already has an outbound route.
        if (!m_udp->AddPeer("Controller", options.udpHost.c_str(), CONTROLLER_UDP_PORT)) {
            error = "invalid controller address " + options.udpHost;
            m_udp.reset();
            return false;
        }
        if (!m_udp->Start("GUI", GUI_UDP_PORT)) {
            error = "could not open UDP port " + std::to_string(GUI_UDP_PORT);
            m_udp.reset();
            return false;
        }
        if (options.udpHost == "127.0.0.1")
            m_linkDescription = "UDP localhost:" + std::to_string(CONTROLLER_UDP_PORT) + " (simulator)";
        else
            m_linkDescription = "UDP " + options.udpHost + ":" + std::to_string(CONTROLLER_UDP_PORT);
    }

    m_heartbeatConn = m_heartbeatTimer.OnExpired.Connect(
        util::MakeTimerDelegate(this, &System::OnHeartbeatTick, m_thread));
    m_heartbeatTimer.Start(HEARTBEAT_PERIOD);
    return true;
}

void System::StartNodeMonitor()
{
    dmq::util::ThreadMonitor::Register(&m_thread);
#if defined(PUMPTRON_HAVE_SERIAL)
    if (m_serial) {
        dmq::util::ThreadMonitor::Register(&m_serial->GetSendThread());
        dmq::util::ThreadMonitor::Register(&m_serial->GetRecvThread());
        NodeBridge::Watch(*m_serial);
    }
#endif
    if (m_udp) {
        dmq::util::ThreadMonitor::Register(m_udp->GetThread());
        NodeBridge::Watch(*m_udp);
    }
    dmq::util::ThreadMonitor::Enable();
}

void System::Shutdown()
{
    m_heartbeatTimer.Stop();
    m_heartbeatConn.Disconnect();
    m_linkStateConn.Disconnect();   // Stop() reports the link down: not during shutdown

#if defined(PUMPTRON_HAVE_SERIAL)
    if (m_serial) m_serial->Stop();
#endif
    if (m_udp) m_udp->Stop();

    // Then every other source, before the threads they post to exit
    m_sendStatusConn.Disconnect();
    m_deliveryFailedConn.Disconnect();
    m_sendDroppedConn.Disconnect();
    m_capExceededConn.Disconnect();
    m_pendingExceededConn.Disconnect();
    m_dupDroppedConn.Disconnect();
    m_busErrorConn.Disconnect();
    m_unhandledConn.Disconnect();
    m_coreDumpConn.Disconnect();

    m_thread.ExitThread();
    m_timerRunning = false;
    m_timerThread.ExitThread();
    dmq::SetErrorHandler(nullptr);
}

template <typename Link>
void System::ConnectLinkSignals(Link& link)
{
    m_sendStatusConn = link.OnPeerSendStatus.Connect(MakeDelegate(this, &System::OnSendStatus));
    m_deliveryFailedConn = link.OnDeliveryFailed.Connect(MakeDelegate(this, &System::OnDeliveryFailed));
    m_capExceededConn = link.OnPeerCapExceeded.Connect(MakeDelegate(this, &System::OnCapExceeded));
    m_pendingExceededConn = link.OnPeerPendingExceeded.Connect(MakeDelegate(this, &System::OnPendingExceeded));
    m_dupDroppedConn = link.OnDuplicateDropped.Connect(MakeDelegate(this, &System::OnDuplicateDropped));
}

void System::OnDmqError(const dmq::ErrorEvent& e)
{
    // Rate-limit TIMER FELL_BEHIND (desktop OS timer granularity can trigger it often)
    if (e.source == dmq::ErrorSource::TIMER &&
        e.code == static_cast<int>(dmq::TimerError::FELL_BEHIND) &&
        e.aux != 1 && (e.aux % 100) != 0)
        return;

    // A reporter (dmq-spy, dmq-monitor) that can't send: aux is its drop
    // count. The first and every 100th: with --spy the line goes to dmq-spy
    // through the same reporter (SpyLogSink).
    if (e.source == dmq::ErrorSource::REPORTER && e.aux != 1 && (e.aux % 100) != 0)
        return;

    // In the UI, the log handler (UI::LogSink) puts this line in the Events
    // pane; in the self-test it goes to stdout
    DMQ_LOG_ERR("DmqErr", "%s code=%d aux=%d id=%u seq=%u name=%s",
                dmq::ErrorSourceName(e.source), e.code, e.aux,
                static_cast<unsigned>(e.id), static_cast<unsigned>(e.seq),
                e.name ? e.name : "");
}

void System::OnDuplicateDropped(dmq::DelegateRemoteId id, uint16_t seq, uint8_t nodeId)
{
    DMQ_LOG_WRN("GUI", "duplicate dropped (id=%u seq=%u node=%u)",
                static_cast<unsigned>(id), static_cast<unsigned>(seq), static_cast<unsigned>(nodeId));
}

void System::Emit(const std::string& text)
{
    OnEvent(text);
}

void System::OnBusError(const dmq::xstring& topic, dmq::DelegateError error)
{
    m_stats.busErrors++;
    Emit("ERROR  DataBus error on " + std::string(topic.c_str()) +
         " (code " + std::to_string(static_cast<int>(error)) + ")");
}

void System::OnUnhandled(const dmq::xstring& topic)
{
    m_stats.busErrors++;
    Emit("ERROR  published with no subscriber: " + std::string(topic.c_str()));
}

void System::OnCoreDump(const CoreDumpMsg& msg)
{
    // A resend after a lost ACK carries the same dump; save it only once.
    // (Every real crash differs: the dump includes its crash number and uptime.)
    std::string body = FormatCoreDump(msg);
    if (body == m_lastCoreDump) {
        Emit("INFO   duplicate controller core dump ignored (already saved)");
        return;
    }
    m_lastCoreDump = body;

    std::string path;
    if (WriteCoreDumpFile(body, path))
        Emit("FAULT  controller crashed last run (" + std::string(ToString(msg.source)) +
             "), core dump saved to " + path);
    else
        Emit("ERROR  controller core dump received but " + path + " could not be written");
}

void System::OnCapExceeded(const dmq::xstring&, size_t count)
{
    Emit("WARN   link backlog: " + std::to_string(count) + " unacknowledged messages");
}

void System::OnPendingExceeded(const dmq::xstring&, size_t remaining)
{
    Emit("WARN   link retries not draining (" + std::to_string(remaining) + " pending)");
}

void System::TimerLoop()
{
    while (m_timerRunning) {
        util::Timer::ProcessTimers();
        os::Thread::Sleep(TIMER_TICK_PERIOD);
    }
}

void System::OnHeartbeatTick()
{
    if (!m_heartbeatEnabled)
        return;
    DataBus::Publish<HeartbeatMsg>(topics::HB_GUI, HeartbeatMsg(++m_heartbeatCount));
}

void System::OnSendStatus(const dmq::xstring&, dmq::DelegateRemoteId, uint16_t,
                          util::TransportMonitor::Status status)
{
    if (status == util::TransportMonitor::Status::SUCCESS)
        m_stats.acked++;
    else if (status == util::TransportMonitor::Status::TIMEOUT)
        m_stats.retries++;
}

void System::OnDeliveryFailed(const dmq::xstring&, dmq::DelegateRemoteId id, uint16_t)
{
    m_stats.deliveryFailed++;
    // Commands are the only RELIABLE GUI -> controller topic.
    Emit(id == RID_CMD ? "ERROR  command NOT delivered to controller (retries exhausted)"
                       : "ERROR  delivery failed, id " + std::to_string(id));
}

void System::OnLinkState(const dmq::xstring& peer, bool up)
{
    m_stats.linkUp = up;
    if (up) {
        Emit("INFO   link to " + std::string(peer.c_str()) + " up");
    } else {
        m_stats.linkDowns++;
        Emit("ERROR  link to " + std::string(peer.c_str()) + " DOWN (no heartbeat ACK)");
    }
}

void System::OnSendDropped(size_t)
{
    // Rate-limit the event; the header counter shows every drop.
    if (m_stats.sendDropped++ % 50 == 0)
        Emit("WARN   send queue full, frames dropped (" + std::to_string(m_stats.sendDropped.load()) + " total)");
}

} // namespace pumptron
