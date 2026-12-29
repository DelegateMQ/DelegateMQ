#include "UI.h"
#include "alarms/Alarms.h"
#include "messages/CentrifugeSpeedMsg.h"
#include "messages/RunStatusMsg.h"
#include "messages/StartProcessMsg.h"
#include "messages/StopProcessMsg.h"
#include "messages/FaultMsg.h"
#include "messages/ActuatorStatusMsg.h"
#include "messages/HeartbeatMsg.h"
#include "Constants.h"
#include "delegate-mq/extras/util/LogSinks.h"

#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/screen.hpp>
#include <ftxui/component/component.hpp>
#include <ftxui/component/screen_interactive.hpp>

#include <atomic>
#include <string>
#include <vector>

using namespace dmq;
using namespace dmq::os;
using namespace dmq::util;
using namespace ftxui;

namespace cellutron {
namespace gui {

UI::~UI() {
    Shutdown();
}

void UI::AddLog(const std::string& msg) {
    LockGuard<dmq::Mutex> lock(m_uiMutex);
    m_logs.push_back(msg);
    if (m_logs.size() > 50) {
        m_logs.erase(m_logs.begin());
    }
}

void UI::Refresh() {
    auto* screen = ScreenInteractive::Active();
    if (screen) screen->PostEvent(Event::Custom);
}

void UI::LogSink(dmq::LogLevel level, const char* tag, const char* msg) {
    UI& ui = GetInstance();
    if (!ui.m_screenActive.load()) {
        dmq::log::StdioSink(level, tag, msg);
        return;
    }
    ui.AddLog(std::string("[") + dmq::LogLevelName(level) + "] " + (tag ? tag : "") + ": " + (msg ? msg : ""));
    Refresh();
}

void UI::Initialize() {
    if (m_initialized) return;
    m_initialized = true;

    // AddLog() is mutex-protected, so it's safe to call from OnMessageDropped()
    // even though that callback runs synchronously on the producer's (dropping)
    // thread, not m_thread.
    m_thread.SetDroppedHandler(dmq::MakeDelegate(this, &UI::OnMessageDropped));

    // 1. Start the DelegateMQ worker thread with Watchdog
    if (!m_thread.CreateThread(WATCHDOG_TIMEOUT))
        DMQ_LOG_ERR("UI", "failed to create UIThread");

    // 2. Setup DataBus Subscriptions
    dmq::databus::QoS rpmQos;
    rpmQos.minSeparation = std::chrono::milliseconds(40);
    m_rpmConn = dmq::databus::DataBus::Subscribe<CentrifugeSpeedMsg>(topics::RPM, dmq::MakeDelegate(this, &UI::OnRpm), &m_thread, rpmQos);
    m_runConn = dmq::databus::DataBus::Subscribe<RunStatusMsg>(topics::STATUS_RUN, dmq::MakeDelegate(this, &UI::OnRunStatus), &m_thread);
    m_pumpConn = dmq::databus::DataBus::Subscribe<ActuatorStatusMsg>(topics::STATUS_ACTUATOR, dmq::MakeDelegate(this, &UI::OnActuatorStatus), &m_thread);
    m_faultConn = dmq::databus::DataBus::Subscribe<FaultMsg>(topics::FAULT, dmq::MakeDelegate(this, &UI::OnFault), &m_thread);

    // 3. The active alarm, from the Alarms subsystem
    m_alarmConn = util::Alarms::GetInstance().OnAlarmChanged.Connect(dmq::MakeDelegate(this, &UI::OnAlarmChanged, m_thread));

    // 4. Controller Presence Watchdog: Monitor periodic heartbeat for offline detection
    // Use explicit 'new' to ensure the XALLOCATOR overloaded operator new is called.
    // std::make_unique and dmq::xmake_shared bypass class-specific operator new.
    m_controllerWatchdog.reset(new dmq::databus::DeadlineSubscription<HeartbeatMsg>(
        topics::CONTROLLER_HEARTBEAT,
        HEARTBEAT_TIMEOUT,
        dmq::MakeDelegate(this, &UI::OnHeartbeat),
        dmq::MakeDelegate(this, &UI::OnControllerTimeout),
        &m_thread
    ));
}

void UI::Run() {
    // Build FTXUI Components
    std::string btnLabel = " START ";

    auto btnControl = Button(&btnLabel, [this] {
        auto now = dmq::Clock::now();
        if (now - m_lastClickTime < std::chrono::milliseconds(500)) {
            return;
        }
        m_lastClickTime = now;

        RunStatus current = m_runStatus.load();
        if (current == RunStatus::IDLE) {
            AddLog("Command: START Process");
            dmq::databus::DataBus::Publish<StartProcessMsg>(topics::CMD_RUN, {});
        } else if (current == RunStatus::PROCESSING) {
            AddLog("Command: ABORT Process");
            dmq::databus::DataBus::Publish<StopProcessMsg>(topics::CMD_ABORT, {});
        }
    });

    auto component = Container::Vertical({ btnControl });

    auto renderer = Renderer(component, [&] {
        LockGuard<dmq::Mutex> lock(m_uiMutex);

        uint16_t rpm = m_currentRpm.load();
        float rpm_fraction = static_cast<float>(rpm) / static_cast<float>(MAX_CENTRIFUGE_RPM);

        int16_t pumpSpeed = m_currentPumpSpeed.load();
        float pump_fraction = static_cast<float>(std::abs(pumpSpeed)) / 100.0f;
        std::string pump_dir = (pumpSpeed < 0) ? " (REV)" : (pumpSpeed > 0 ? " (FWD)" : "");

        std::string status_text;
        Color status_color = Color::White;

        bool isOffline = m_isOffline.load();
        RunStatus currentStatus = m_runStatus.load();

        if (isOffline) {
            status_text = "OFFLINE";
            status_color = Color::Yellow;
            btnLabel = " DISCONN";
        } else {
            switch (currentStatus) {
                case RunStatus::IDLE: status_text = "IDLE"; status_color = Color::GrayDark; break;
                case RunStatus::PROCESSING: status_text = "PROCESSING"; status_color = Color::Green; break;
                case RunStatus::ABORTING: status_text = "ABORTING"; status_color = Color::Red; break;
                case RunStatus::FAULT: status_text = "FAULT"; status_color = Color::Red; break;
            }

            if (currentStatus == RunStatus::PROCESSING) btnLabel = " STOP  ";
            else if (currentStatus == RunStatus::ABORTING) btnLabel = " STOP  ";
            else if (currentStatus == RunStatus::FAULT) btnLabel = "LOCKED ";
            else btnLabel = " START ";
        }

        auto rpm_gauge = gauge(rpm_fraction) | vscroll_indicator | frame | size(HEIGHT, EQUAL, 3) | color(isOffline ? Color::GrayDark : Color::Blue);
        auto pump_gauge = gauge(pump_fraction) | vscroll_indicator | frame | size(HEIGHT, EQUAL, 3) | color(isOffline ? Color::GrayDark : Color::Green);

        Elements log_elements;
        int start_idx = std::max(0, (int)m_logs.size() - 6);
        for (size_t i = start_idx; i < m_logs.size(); ++i) {
            log_elements.push_back(text(m_logs[i]));
        }
        auto log_box = vbox(std::move(log_elements)) | size(HEIGHT, EQUAL, 6) | frame | border;

        return vbox({
            // TOP SECTION
            vbox({
                text("Cellutron GUI") | bold | center,
                separator(),
                hbox({
                    vbox({
                        text("Centrifuge RPM") | center,
                        rpm_gauge,
                        text(isOffline ? "--- RPM" : (std::to_string(rpm) + " RPM")) | center | bold,
                        separator(),
                        text("Pump Speed") | center,
                        pump_gauge,
                        text(isOffline ? "--- %" : (std::to_string(pumpSpeed) + "%" + pump_dir)) | center | bold,
                    }) | flex,
                    separator(),
                    vbox({
                        text("Control") | center,
                        btnControl->Render() | center,
                        filler(),
                        hbox({
                            text(" Status: "),
                            text(status_text) | color(status_color) | bold,
                        }) | center,
                        text(m_alarmText) | color(m_alarmActive.load() ? Color::Red : Color::Green) | bold | center,
                    }) | flex,
                }),
            }),
            // FILLER to push logs to bottom
            filler(),
            // BOTTOM SECTION
            vbox({
                text("System Logs") | dim,
                log_box,
            }),
        }) | border;
    });

    // Run Screen (blocks). While it runs, LogSink() puts log lines in the
    // System Logs pane instead of on stdout.
    try {
        auto screen = ScreenInteractive::TerminalOutput();
        m_screenActive = true;
        screen.Loop(renderer);
    } catch (const std::exception&) {
    }
    m_screenActive = false;
}

void UI::OnRpm(const CentrifugeSpeedMsg& msg) {
    m_currentRpm = msg.rpm;
    Refresh();
}

void UI::OnRunStatus(const RunStatusMsg& msg) {
    std::string status_text;
    switch (msg.status) {
        case RunStatus::IDLE: status_text = "IDLE"; break;
        case RunStatus::PROCESSING: status_text = "PROCESSING"; break;
        case RunStatus::ABORTING: status_text = "ABORTING"; break;
        case RunStatus::FAULT: status_text = "FAULT"; break;
    }
    AddLog("Status Changed: " + status_text);
    m_runStatus = msg.status;
    Refresh();
}

void UI::OnActuatorStatus(const ActuatorStatusMsg& msg) {
    if (msg.type == ActuatorType::PUMP && msg.id == 1) {
        m_currentPumpSpeed = msg.value;
        Refresh();
    }
}

void UI::OnFault(const FaultMsg&) {
    AddLog(">>> CRITICAL FAULT RECEIVED <<<");
    m_runStatus = RunStatus::FAULT;
    m_currentRpm = 0;
    m_currentPumpSpeed = 0;
    Refresh();
}

void UI::OnHeartbeat(const HeartbeatMsg&) {
    // Heartbeat received -> Controller is online
    if (m_isOffline.load()) {
        m_isOffline = false;
        Refresh();
    }
}

void UI::OnControllerTimeout() {
    // No heartbeat for HEARTBEAT_TIMEOUT -> Controller is offline
    m_isOffline = true;
    m_currentRpm = 0;
    m_currentPumpSpeed = 0;
    Refresh();
}

void UI::OnAlarmChanged(std::string message, bool active) {
    {
        LockGuard<dmq::Mutex> lock(m_uiMutex);
        m_alarmText = message;
    }
    m_alarmActive = active;
    if (active) AddLog(message);
    Refresh();
}

void UI::OnMessageDropped(size_t queueDepth) {
    AddLog("WARNING: UI message dropped, queue full (depth=" + std::to_string(queueDepth) + ")");
}

void UI::Shutdown() {
    if (!m_initialized) return;
    m_initialized = false;

    // Disconnect first so nothing new is queued, exit the thread (it drains
    // what is queued), and only then destroy the DeadlineSubscription its
    // queued callbacks point to.
    m_alarmConn.Disconnect();
    m_rpmConn.Disconnect();
    m_runConn.Disconnect();
    m_pumpConn.Disconnect();
    m_faultConn.Disconnect();
    m_thread.ExitThread();
    m_controllerWatchdog.reset();
}

} // namespace gui
} // namespace cellutron
