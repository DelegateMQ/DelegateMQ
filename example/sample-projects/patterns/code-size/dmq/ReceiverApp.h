#ifndef CODE_SIZE_DMQ_RECEIVER_APP_H
#define CODE_SIZE_DMQ_RECEIVER_APP_H

// Receives the commands, acknowledges them, drops duplicates and runs each
// on the controller's worker thread.

#include "Messages.h"
#include "Controller.h"
#include "TestTransport.h"
#include "delegate-mq/extras/databus/NetworkNode.h"
#include <atomic>
#include <chrono>
#include <thread>

using namespace dmq::databus;

class ReceiverApp
{
public:
    explicit ReceiverApp(Controller& ctrl) : m_ctrl(ctrl) { m_worker.CreateThread(); }

    ~ReceiverApp()
    {
        m_node.Stop();
        m_running = false;
        m_timerThread.join();
        m_worker.ExitThread();
    }

    bool Start(uint16_t listenPort, uint16_t peerPort)
    {
        m_node.Receive<SetSpeed>(Topic::SET_SPEED, Topic::SET_SPEED_ID, m_speedSer);
        m_node.Receive<SetMode>(Topic::SET_MODE, Topic::SET_MODE_ID, m_modeSer);
        m_node.Receive<Calibrate>(Topic::CALIBRATE, Topic::CALIBRATE_ID, m_calibrateSer);
        m_speedConn = DataBus::Subscribe<SetSpeed>(Topic::SET_SPEED,
            [this](const SetSpeed& m) { m_ctrl.SetSpeed(m.rpm); }, &m_worker);
        m_modeConn = DataBus::Subscribe<SetMode>(Topic::SET_MODE,
            [this](const SetMode& m) { m_ctrl.SetMode(m.name, m.level); }, &m_worker);
        m_calibrateConn = DataBus::Subscribe<Calibrate>(Topic::CALIBRATE,
            [this](const Calibrate& m) { m_ctrl.Calibrate(m.gain, m.offset); }, &m_worker);
        return m_node.Start("Receiver", listenPort, std::chrono::seconds(30), std::chrono::milliseconds(20)) && m_node.AddPeer("Sender", "127.0.0.1", peerPort);
    }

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

    Controller& m_ctrl;
    dmq::os::Thread m_worker{ "Worker" };
    dmq::serialization::Serializer<void(SetSpeed)> m_speedSer;
    dmq::serialization::Serializer<void(SetMode)> m_modeSer;
    dmq::serialization::Serializer<void(Calibrate)> m_calibrateSer;
    NetworkNode<TestTransport> m_node;
    dmq::ScopedConnection m_speedConn;
    dmq::ScopedConnection m_modeConn;
    dmq::ScopedConnection m_calibrateConn;
    std::atomic<bool> m_running{ true };
    std::thread m_timerThread{ [this] { TimerLoop(); } };   // last: starts at construction
};

#endif
