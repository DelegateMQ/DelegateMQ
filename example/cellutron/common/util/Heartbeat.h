#ifndef _HEARTBEAT_H
#define _HEARTBEAT_H

#include "delegate-mq/DelegateMQ.h"
#include "messages/HeartbeatMsg.h"
#include "util/Constants.h"
#include <string>
#include <array>
#include <memory>
#include <functional>

namespace cellutron {
namespace util {

/// @brief Generalized heartbeat emitter and monitor component.
/// 
/// This class handles periodic publication of a local heartbeat and monitors 
/// multiple remote heartbeat topics for "Loss of Signal" (LOS) conditions.
class Heartbeat {
    XALLOCATOR
public:
    /// @param name The human-readable name of this node (for logging).
    /// @param localTopic The topic this node publishes its heartbeat on.
    /// @param thread The thread to run emitter and monitor callbacks on.
    Heartbeat(const std::string& name, const char* localTopic, dmq::os::Thread& thread);
    ~Heartbeat();

    /// Start the heartbeat emitter.
    void Start();

    /// Stop the heartbeat emitter. Call before exiting the thread given to the
    /// constructor; the monitors stay until this object is destroyed, which
    /// must be after that thread has exited.
    void Stop();

    /// Add a remote node to monitor.
    /// @param remoteTopic The topic to monitor.
    /// @param faultCode The fault code to publish if this node is lost.
    /// @param nodeName The human-readable name of the monitored node.
    void MonitorNode(const char* remoteTopic, FaultCode faultCode, const std::string& nodeName);

private:
    void OnTimerExpired();
    void OnHeartbeatReceived(const HeartbeatMsg&);
    void OnMonitorTimeout(const std::string& nodeName, FaultCode faultCode);
    void TriggerFault(const std::string& nodeName, FaultCode faultCode);

    std::string m_name;
    const char* m_localTopic;
    dmq::os::Thread&     m_thread;

    dmq::util::Timer       m_timer;
    dmq::ScopedConnection m_timerConn;
    uint32_t    m_counter = 0;

    struct Monitor {
        std::string name;
        FaultCode faultCode;
        Heartbeat* parent;
        std::unique_ptr<dmq::databus::DeadlineSubscription<HeartbeatMsg>> subscription;

        void OnTimeout() { parent->OnMonitorTimeout(name, faultCode); }
    };
    std::array<Monitor, MAX_HEARTBEAT_MONITORS> m_monitors{};
    size_t m_monitorCount = 0;

    // Monitor timeouts within HEARTBEAT_WARMUP of construction are ignored, so
    // peers have time to boot. Set once here, before any thread reads it.
    const dmq::TimePoint m_startTime = dmq::Clock::now();
    bool     m_faultTriggered = false;
};

} // namespace util
} // namespace cellutron

#endif // _HEARTBEAT_H
