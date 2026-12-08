#ifndef CODE_SIZE_DMQ_SENDER_APP_H
#define CODE_SIZE_DMQ_SENDER_APP_H

// Calls a controller on a worker thread, and sends commands to another
// process, acknowledged, retried and reported when they can't be delivered.

#include "Messages.h"
#include "Controller.h"
#include "TestTransport.h"
#include "delegate-mq/extras/databus/NetworkNode.h"
#include <atomic>
#include <chrono>
#include <thread>

using namespace dmq::databus;

class SenderApp
{
public:
    explicit SenderApp(Controller& ctrl) : m_ctrl(ctrl) { m_worker.CreateThread(); }

    ~SenderApp()
    {
        m_node.Stop();
        m_running = false;
        m_timerThread.join();
        m_worker.ExitThread();
    }

    void CallOnWorker()
    {
        dmq::MakeDelegate(&m_ctrl, &Controller::SetSpeed, m_worker)(100);
        dmq::MakeDelegate(&m_ctrl, &Controller::SetMode, m_worker)("eco", 2);
        dmq::MakeDelegate(&m_ctrl, &Controller::Calibrate, m_worker)(1.5f, 0.25f);
    }

    bool StartNetwork(uint16_t listenPort, uint16_t peerPort)
    {
        m_node.Send<SetSpeed>(Topic::SET_SPEED, Topic::SET_SPEED_ID, m_speedSer, Reliability::RELIABLE);
        m_node.Send<SetMode>(Topic::SET_MODE, Topic::SET_MODE_ID, m_modeSer, Reliability::RELIABLE);
        m_node.Send<Calibrate>(Topic::CALIBRATE, Topic::CALIBRATE_ID, m_calibrateSer, Reliability::RELIABLE);
        m_statusConn = m_node.OnPeerSendStatus.Connect(dmq::MakeDelegate(this, &SenderApp::OnSendStatus));
        m_failedConn = m_node.OnDeliveryFailed.Connect(dmq::MakeDelegate(this, &SenderApp::OnDeliveryFailed));
        return m_node.Start("Sender", listenPort, std::chrono::seconds(30), std::chrono::milliseconds(20)) && m_node.AddPeer("Receiver", "127.0.0.1", peerPort);
    }

    void SendCommands()
    {
        SetSpeed speed;
        speed.rpm = 1200;
        DataBus::Publish(Topic::SET_SPEED, speed);
        SetMode mode;
        mode.name = "boost";
        mode.level = 5;
        DataBus::Publish(Topic::SET_MODE, mode);
        Calibrate calibrate;
        calibrate.gain = 2.0f;
        calibrate.offset = -0.5f;
        DataBus::Publish(Topic::CALIBRATE, calibrate);
    }

    void SendLateCommand() { DataBus::Publish(Topic::SET_SPEED, SetSpeed()); }

    int Acked() const { return m_acked; }
    int Failed() const { return m_failed; }

private:
    // NetworkNode runs on the library's timers: something must drive them.
    // Start() asks for a 20 ms tick: Windows sleeps ~15.6 ms, too slow for 10 ms
    void TimerLoop()
    {
        while (m_running) {
            dmq::util::Timer::ProcessTimers();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

    void OnSendStatus(const dmq::xstring&, dmq::DelegateRemoteId, uint16_t, dmq::util::TransportMonitor::Status status)
    {
        if (status == dmq::util::TransportMonitor::Status::SUCCESS)
            m_acked = m_acked + 1;
    }

    void OnDeliveryFailed(const dmq::xstring&, dmq::DelegateRemoteId, uint16_t) { m_failed = m_failed + 1; }

    Controller& m_ctrl;
    dmq::os::Thread m_worker{ "Worker" };
    dmq::serialization::Serializer<void(SetSpeed)> m_speedSer;
    dmq::serialization::Serializer<void(SetMode)> m_modeSer;
    dmq::serialization::Serializer<void(Calibrate)> m_calibrateSer;
    NetworkNode<TestTransport> m_node;
    std::atomic<int> m_acked{ 0 };
    std::atomic<int> m_failed{ 0 };
    dmq::ScopedConnection m_statusConn;
    dmq::ScopedConnection m_failedConn;
    std::atomic<bool> m_running{ true };
    std::thread m_timerThread{ [this] { TimerLoop(); } };   // last: starts at construction
};

#endif
