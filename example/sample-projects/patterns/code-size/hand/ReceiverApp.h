#ifndef CODE_SIZE_HAND_RECEIVER_APP_H
#define CODE_SIZE_HAND_RECEIVER_APP_H

// Receives the commands, acknowledges them, drops duplicates and runs each
// on the controller's worker thread.

#include "Controller.h"
#include "Protocol.h"
#include "ReliableReceiver.h"
#include "Worker.h"

class ReceiverApp
{
public:
    explicit ReceiverApp(Controller& ctrl)
        : m_ctrl(ctrl), m_receiver([this](uint8_t msgId, Reader& payload) { Dispatch(msgId, payload); }) {}

    bool Start(uint16_t listenPort, uint16_t) { return m_receiver.Start(listenPort); }

private:
    void Dispatch(uint8_t msgId, Reader& payload)
    {
        switch (msgId) {
        case MSG_SET_SPEED: {
            SetSpeedMsg m;
            if (Decode(payload, m))
                m_worker.Post([this, m] { m_ctrl.SetSpeed(m.rpm); });
            break;
        }
        case MSG_SET_MODE: {
            SetModeMsg m;
            if (Decode(payload, m))
                m_worker.Post([this, m] { m_ctrl.SetMode(m.name, m.level); });
            break;
        }
        case MSG_CALIBRATE: {
            CalibrateMsg m;
            if (Decode(payload, m))
                m_worker.Post([this, m] { m_ctrl.Calibrate(m.gain, m.offset); });
            break;
        }
        }
    }

    Controller& m_ctrl;
    Worker m_worker;
    ReliableReceiver m_receiver;   // last: stops before the worker it posts to
};

#endif
