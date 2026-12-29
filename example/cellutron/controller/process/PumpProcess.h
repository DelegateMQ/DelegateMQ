/**
 * @file PumpProcess.h
 * @brief Atomic fluidics sequence state machine.
 * 
 * Handles the coordinated sequence of opening a valve, running a pump
 * for a specific duration, stopping the pump, and closing the valve.
 * Used as a sub-process by the CellProcess state machine.
 */

#ifndef _PUMP_PROCESS_H
#define _PUMP_PROCESS_H

#include "delegate-mq/DelegateMQ.h"
#include "StateMachine.h"   // active-fsm
#include "delegate-mq/extras/util/OneShotTimer.h"

namespace cellutron {
namespace process {

/// @brief Event data for PumpProcess containing all info needed for the sequence.
struct PumpData : public EventData
{
    uint8_t valveId;
    uint8_t speed;
    bool reverse;
    dmq::Duration duration;

    // Default to Pump ID 1 for all operations
    PumpData(uint8_t v, uint8_t s, dmq::Duration d, bool r = false) :
        valveId(v), speed(s), duration(d), reverse(r) {}
};

/// @brief Sub-process state machine that handles: Valve Open -> Pump On -> Wait -> Pump Off -> Valve Close.
class PumpProcess : public StateMachine
{
public:
    /// Signal emitted when the full sequence is complete.
    dmq::Signal<void()> OnComplete;

    PumpProcess();
    ~PumpProcess();

    virtual void SetThread(dmq::IThread& thread) override;

    /// Command the pump process to start a sequence.
    void Start(std::shared_ptr<const PumpData> data);

    /// Abandon the current sequence: stop the pump, close its valve and go
    /// idle. A valve or pump change still on its way is then ignored, so the
    /// sequence can't resume. Never emits OnComplete.
    void Abort();

private:
    enum States
    {
        ST_IDLE,
        ST_VALVE_OPEN,
        ST_PUMP_ON,
        ST_WAITING,
        ST_PUMP_OFF,
        ST_VALVE_CLOSE,
        ST_COMPLETE,
        ST_ABORT,
        ST_MAX_STATES
    };

    // States
    STATE_DECLARE(PumpProcess, Idle, NoEventData)
    STATE_DECLARE(PumpProcess, ValveOpen, PumpData)
    STATE_DECLARE(PumpProcess, PumpOn, PumpData)
    STATE_DECLARE(PumpProcess, Waiting, PumpData)
    STATE_DECLARE(PumpProcess, PumpOff, PumpData)
    STATE_DECLARE(PumpProcess, ValveClose, PumpData)
    STATE_DECLARE(PumpProcess, Complete, NoEventData)
    STATE_DECLARE(PumpProcess, Aborted, NoEventData)

    // State map
    BEGIN_STATE_MAP
        STATE_MAP_ENTRY(&Idle)
        STATE_MAP_ENTRY(&ValveOpen)
        STATE_MAP_ENTRY(&PumpOn)
        STATE_MAP_ENTRY(&Waiting)
        STATE_MAP_ENTRY(&PumpOff)
        STATE_MAP_ENTRY(&ValveClose)
        STATE_MAP_ENTRY(&Complete)
        STATE_MAP_ENTRY(&Aborted)
    END_STATE_MAP

    // Event methods using transition maps
    void ValveOpened();
    void ValveClosed();
    void PumpStarted();
    void PumpStopped();
    void TimerDone();
    void AbortEvent();

    // Internal signal handlers
    void OnValveChanged(int id, bool open);
    void OnPumpChanged(int id, int speed);
    void OnTimerExpired();
    void OnStepTimeout();

    dmq::ScopedConnection m_valveConn;
    dmq::ScopedConnection m_pumpConn;
    // The pump step's duration; its callback runs on the process thread, and
    // never for a step that was already abandoned
    dmq::util::OneShotTimer m_timer;
    // Limits each valve or pump step: a command the actuators dropped would
    // otherwise leave the sequence waiting forever
    dmq::util::OneShotTimer m_stepTimer;
    std::shared_ptr<const PumpData> m_data;
};

} // namespace process
} // namespace cellutron

#endif // _PUMP_PROCESS_H
