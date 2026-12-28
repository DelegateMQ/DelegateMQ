#ifndef _SAFETY_SYSTEM_H
#define _SAFETY_SYSTEM_H

#include "delegate-mq/DelegateMQ.h"
#include "util/Heartbeat.h"
#include "util/MessageGuard.h"
#include "util/NetworkTypes.h"
#include "delegate-mq/extras/databus/DeadlineSubscription.h"
#include <memory>

namespace cellutron {

struct CentrifugeSpeedMsg;
struct FaultMsg;

/// @brief Top-level system coordinator for the Safety node.
class System {
public:
    static System& GetInstance() {
        static System instance;
        return instance;
    }

    void Initialize();
    void Shutdown();

    dmq::os::Thread& GetThread() { return m_thread; }

private:
    System();
    ~System() = default;

    System(const System&) = delete;
    System& operator=(const System&) = delete;

    void SetupLocalSubscriptions();
    void SetupNetwork();
    void SetupWatchdog();

    void OnSpeed(const CentrifugeSpeedMsg& msg);
    void OnRpm(const CentrifugeSpeedMsg& msg);
    void OnRpmLost();
    void CheckSpeed(const char* what, uint16_t rpm);
    void OnFault(const FaultMsg& msg);

    void OnDataBusError(const dmq::xstring& topic, dmq::DelegateError error);
    void OnDeliveryFailed(const dmq::xstring& peerName, dmq::DelegateRemoteId id, uint16_t seqNum);
    void OnPeerStateChanged(const dmq::xstring& peerName, bool up);
    void OnPeerCapExceeded(const dmq::xstring& peerName, size_t count);
    void OnPeerPendingExceeded(const dmq::xstring& peerName, size_t remaining);
    void OnPeerSendStatus(const dmq::xstring& peerName, dmq::DelegateRemoteId id, uint16_t seqNum,
                           dmq::util::TransportMonitor::Status status);
    void OnDuplicateDropped(dmq::DelegateRemoteId id, uint16_t seqNum, uint8_t nodeId);

    dmq::os::Thread m_thread;

    Network m_network;

    dmq::ScopedConnection m_speedConn;
    dmq::ScopedConnection m_faultConn;

    // Error/status reporting connections
    dmq::ScopedConnection m_dataBusErrorConn;
    dmq::ScopedConnection m_deliveryFailedConn;
    dmq::ScopedConnection m_peerStateConn;
    dmq::ScopedConnection m_capExceededConn;
    dmq::ScopedConnection m_pendingExceededConn;
    dmq::ScopedConnection m_sendStatusConn;
    dmq::ScopedConnection m_dupDroppedConn;

    MessageGuard m_speedGuard;

    // The measured RPM (topics::RPM, every 50 ms): checked for overspeed like
    // the setpoint, and a fault if it stops arriving
    std::unique_ptr<dmq::databus::DeadlineSubscription<CentrifugeSpeedMsg>> m_rpmWatch;
    // RPM loss is ignored for HEARTBEAT_WARMUP after construction, so the
    // controller has time to boot
    const dmq::TimePoint m_startTime = dmq::Clock::now();

    util::Heartbeat m_heartbeat;
    bool      m_faulted = false;
};

} // namespace cellutron

#endif // _SAFETY_SYSTEM_H
