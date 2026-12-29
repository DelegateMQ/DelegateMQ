#ifndef _GUI_SYSTEM_H
#define _GUI_SYSTEM_H

#include "delegate-mq/DelegateMQ.h"
#include "util/Heartbeat.h"
#include "util/NetworkTypes.h"
#include <atomic>

namespace cellutron {

/// @brief Top-level system coordinator for the GUI node.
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
    ~System();

    System(const System&) = delete;
    System& operator=(const System&) = delete;

    void SetupNetwork();
    void SetupWatchdog();
    void StartTimerThread();
    void TimerTick();

    void OnDataBusError(const dmq::xstring& topic, dmq::DelegateError error);
    void OnDeliveryFailed(const dmq::xstring& peerName, dmq::DelegateRemoteId id, uint16_t seqNum);
    void OnPeerStateChanged(const dmq::xstring& peerName, bool up);
    void OnPeerCapExceeded(const dmq::xstring& peerName, size_t count);
    void OnPeerPendingExceeded(const dmq::xstring& peerName, size_t remaining);
    void OnPeerSendStatus(const dmq::xstring& peerName, dmq::DelegateRemoteId id, uint16_t seqNum,
                           dmq::util::TransportMonitor::Status status);
    void OnDuplicateDropped(dmq::DelegateRemoteId id, uint16_t seqNum, uint8_t nodeId);

    dmq::os::Thread m_thread;

    bool m_initialized = false;
    std::atomic<bool> m_timerRunning{false};
    dmq::os::Thread m_backgroundTimer;

    Network m_network;
    util::Heartbeat m_heartbeat;

    // Error/status reporting connections
    dmq::ScopedConnection m_dataBusErrorConn;
    dmq::ScopedConnection m_deliveryFailedConn;
    dmq::ScopedConnection m_peerStateConn;
    dmq::ScopedConnection m_capExceededConn;
    dmq::ScopedConnection m_pendingExceededConn;
    dmq::ScopedConnection m_sendStatusConn;
    dmq::ScopedConnection m_dupDroppedConn;
};

} // namespace cellutron

#endif // _GUI_SYSTEM_H
