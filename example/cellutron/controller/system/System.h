#ifndef _SYSTEM_H
#define _SYSTEM_H

#include "delegate-mq/DelegateMQ.h"
#include "util/Heartbeat.h"
#include "util/MessageGuard.h"
#include "util/NetworkTypes.h"

namespace cellutron {

struct StartProcessMsg;
struct StopProcessMsg;
struct FaultMsg;

/// @brief Top-level system coordinator for the Controller node.
/// 
/// Handles initialization of all subsystems (Process, Actuators, Sensors),
/// network configuration, and system-wide monitoring (Heartbeat/Watchdog).
class System {
public:
    static System& GetInstance() {
        static System instance;
        return instance;
    }

    /// Initialize the entire controller system.
    void Initialize();

    /// Shutdown the entire controller system.
    void Shutdown();

    /// Process periodic system maintenance.
    /// @param ms Milliseconds since last tick.
    void Tick(uint32_t ms);

    /// Get the system thread.
    dmq::os::Thread& GetThread() { return m_thread; }

private:
    System();
    ~System() = default;

    System(const System&) = delete;
    System& operator=(const System&) = delete;

    void SetupLocalSubscriptions();
    void SetupNetwork();
    void SetupWatchdog();

    void OnStart(StartProcessMsg msg);
    void OnStop(StopProcessMsg msg);
    void OnFault(FaultMsg msg);

    void OnDataBusError(const dmq::xstring& topic, dmq::DelegateError error);
    void OnDeliveryFailed(const dmq::xstring& peerName, dmq::DelegateRemoteId id, uint16_t seqNum);
    void OnPeerStateChanged(const dmq::xstring& peerName, bool up);
    void OnPeerCapExceeded(const dmq::xstring& peerName, size_t count);
    void OnPeerPendingExceeded(const dmq::xstring& peerName, size_t remaining);
    void OnPeerSendStatus(const dmq::xstring& peerName, dmq::DelegateRemoteId id, uint16_t seqNum,
                           dmq::util::TransportMonitor::Status status);
    void OnDuplicateDropped(dmq::DelegateRemoteId id, uint16_t seqNum, uint8_t nodeId);

    dmq::os::Thread m_thread;

    // Holds every controller thread until Initialize() has created them all
    // and wired subscriptions and the network; then all start together.
    // A member, not a global: on FreeRTOS its mutex needs the RTOS heap.
    dmq::os::StartGate m_startGate;

    Network m_network;

    // Connections to the local DataBus
    dmq::ScopedConnection m_startConn;
    dmq::ScopedConnection m_stopConn;
    dmq::ScopedConnection m_faultConn;

    // Error/status reporting connections
    dmq::ScopedConnection m_dataBusErrorConn;
    dmq::ScopedConnection m_deliveryFailedConn;
    dmq::ScopedConnection m_peerStateConn;
    dmq::ScopedConnection m_capExceededConn;
    dmq::ScopedConnection m_pendingExceededConn;
    dmq::ScopedConnection m_sendStatusConn;
    dmq::ScopedConnection m_dupDroppedConn;

    // Guards for incoming commands
    MessageGuard m_startGuard;
    MessageGuard m_stopGuard;

    // Heartbeat component
    util::Heartbeat m_heartbeat;
};

} // namespace cellutron

#endif // _SYSTEM_H
