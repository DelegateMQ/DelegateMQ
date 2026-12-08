#ifndef CODE_SIZE_HAND_SENDER_APP_H
#define CODE_SIZE_HAND_SENDER_APP_H

// Calls a controller on a worker thread, and sends commands to another
// process, acknowledged, retried and reported when they can't be delivered.

#include "Controller.h"
#include "Protocol.h"
#include "ReliableSender.h"
#include "Worker.h"
#include <atomic>

class SenderApp
{
public:
    explicit SenderApp(Controller& ctrl)
        : m_ctrl(ctrl),
          m_sender([this] { m_acked++; }, [this](uint8_t, uint16_t) { m_failed++; }) {}

    void CallOnWorker()
    {
        m_worker.Post([this] { m_ctrl.SetSpeed(100); });
        m_worker.Post([this] { m_ctrl.SetMode("eco", 2); });
        m_worker.Post([this] { m_ctrl.Calibrate(1.5f, 0.25f); });
    }

    bool StartNetwork(uint16_t, uint16_t peerPort) { return m_sender.Start("127.0.0.1", peerPort); }

    void SendCommands()
    {
        m_sender.Send(SetSpeedMsg{ 1200 });
        m_sender.Send(SetModeMsg{ "boost", 5 });
        m_sender.Send(CalibrateMsg{ 2.0f, -0.5f });
    }

    void SendLateCommand() { m_sender.Send(SetSpeedMsg{ 0 }); }

    int Acked() const { return m_acked; }
    int Failed() const { return m_failed; }

private:
    Controller& m_ctrl;
    Worker m_worker;
    std::atomic<int> m_acked{ 0 };
    std::atomic<int> m_failed{ 0 };
    ReliableSender m_sender;
};

#endif
