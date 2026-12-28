#ifndef _ALARMS_H
#define _ALARMS_H

#include "delegate-mq/DelegateMQ.h"
#include "messages/HeartbeatMsg.h"
#include "messages/FaultMsg.h"
#include "messages/RunStatusMsg.h"
#include "util/MessageGuard.h"
#include "delegate-mq/extras/databus/DeadlineSubscription.h"
#include <string>
#include <memory>

namespace cellutron {
namespace util {

/// @brief Singleton class for centralized alarm handling in the GUI.
class Alarms {
public:
    /// Signal emitted when an alarm state changes.
    /// std::string: The human-readable alarm message.
    /// bool: True if this is an active alarm (Red), False for "No Alarm" (Green).
    dmq::Signal<void(std::string, bool)> OnAlarmChanged;

    static Alarms& GetInstance() {
        static Alarms instance;
        return instance;
    }

    /// Initialize the Alarm subsystem.
    void Initialize();

    /// Shutdown the Alarm subsystem.
    void Shutdown();

    /// Reset the current alarm state.
    void Reset();

private:
    Alarms() = default;
    ~Alarms() { Shutdown(); }

    void SetAlarm(const std::string& message, bool active);

    bool InWarmup() const;
    void OnHeartbeatSuccess(const HeartbeatMsg&) {}
    void OnSafetyWatchdogTimeout();
    void OnControllerWatchdogTimeout();
    void OnFault(const FaultMsg& msg);
    void OnRunStatus(const RunStatusMsg& msg);
    bool OnRunStatusFilter(const RunStatusMsg& msg);
    bool CanOverrideActiveAlarm(uint32_t code);

    // Called when the alarm queue is full under FullPolicy::DROP and a message
    // is discarded. See dmq::os::Thread::SetDroppedHandler().
    void OnMessageDropped(size_t queueDepth);

    // Standardized thread name for Active Object subsystem
    dmq::os::Thread m_thread{"AlarmsThread", dmq::DEFAULT_QUEUE_SIZE, dmq::os::FullPolicy::DROP, dmq::DEFAULT_DISPATCH_TIMEOUT, "GUI"};

    dmq::ScopedConnection m_faultConn;
    dmq::ScopedConnection m_runStatusConn;
    std::unique_ptr<dmq::databus::DeadlineSubscription<HeartbeatMsg>> m_safetyWatchdog;
    std::unique_ptr<dmq::databus::DeadlineSubscription<HeartbeatMsg>> m_controllerWatchdog;

    MessageGuard m_statusGuard;

    std::string m_currentMessage = "No Alarm";
    bool m_alarmActive = false;
    bool m_initialized = false;
    // Heartbeat-loss alarms are held for HEARTBEAT_WARMUP after this, so the
    // other nodes have time to boot. Set before the thread is created.
    dmq::TimePoint m_startTime{};
};

} // namespace util
} // namespace cellutron

#endif
