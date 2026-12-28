#ifndef _UI_H
#define _UI_H

#include "delegate-mq/DelegateMQ.h"
#include "messages/RunStatusMsg.h"
#include "messages/ActuatorStatusMsg.h"
#include "messages/HeartbeatMsg.h"
#include "Constants.h"
#include <atomic>
#include <memory>
#include <string>
#include <vector>
#include <chrono>

namespace cellutron {

struct CentrifugeSpeedMsg;
struct FaultMsg;

namespace gui {

/// @brief Singleton class for the User Interface.
class UI {
public:
    static UI& GetInstance() {
        static UI instance;
        return instance;
    }

    /// Start the UI thread and its DataBus subscriptions. Call before the
    /// network starts, so nothing that arrives finds no subscriber.
    void Initialize();

    /// Run the UI event loop (blocks until the operator quits).
    void Run();

    /// Shutdown the UI: disconnect, exit the thread, then destroy what it used.
    void Shutdown();

    /// dmq::LogHandler: DMQ_LOG_* lines go to the System Logs pane while the
    /// screen runs (stdout would draw over it), and to the console otherwise.
    static void LogSink(dmq::LogLevel level, const char* tag, const char* msg);

private:
    UI() = default;
    ~UI();

    UI(const UI&) = delete;
    UI& operator=(const UI&) = delete;

    void AddLog(const std::string& msg);
    static void Refresh();

    void OnRpm(const CentrifugeSpeedMsg& msg);
    void OnRunStatus(const RunStatusMsg& msg);
    void OnActuatorStatus(const ActuatorStatusMsg& msg);
    void OnFault(const FaultMsg& msg);
    void OnHeartbeat(const HeartbeatMsg& msg);
    void OnControllerTimeout();
    void OnAlarmChanged(std::string message, bool active);

    // Called when the UI update queue is full under FullPolicy::DROP and a
    // message is discarded. See dmq::os::Thread::SetDroppedHandler().
    void OnMessageDropped(size_t queueDepth);

    // --- State Members ---
    std::atomic<uint16_t> m_currentRpm{0};
    std::atomic<int16_t> m_currentPumpSpeed{0};
    std::atomic<RunStatus> m_runStatus{RunStatus::IDLE};
    std::atomic<bool> m_isOffline{false};
    std::atomic<bool> m_alarmActive{false};
    std::atomic<bool> m_screenActive{false};
    bool m_initialized = false;

    dmq::Mutex m_uiMutex;
    std::vector<std::string> m_logs;
    std::string m_alarmText = "No Alarm";
    dmq::TimePoint m_lastClickTime = dmq::Clock::now();

    // Use standardized thread name for Active Object subsystem
    dmq::os::Thread m_thread{"UIThread", dmq::DEFAULT_QUEUE_SIZE, dmq::os::FullPolicy::DROP};

    dmq::ScopedConnection m_rpmConn;
    dmq::ScopedConnection m_runConn;
    dmq::ScopedConnection m_pumpConn;
    dmq::ScopedConnection m_faultConn;
    dmq::ScopedConnection m_alarmConn;

    std::unique_ptr<dmq::databus::DeadlineSubscription<HeartbeatMsg>> m_controllerWatchdog;
};

} // namespace gui
} // namespace cellutron

#endif
