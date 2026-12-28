#include "PumpProcess.h"
#include "Logger.h"
#include "actuators/Actuators.h"
#include "messages/FaultMsg.h"
#include "util/Constants.h"

using namespace dmq;
using namespace dmq::os;
using namespace dmq::util;

namespace cellutron {
namespace process {

PumpProcess::PumpProcess() :
    StateMachine(ST_MAX_STATES)
{
}

PumpProcess::~PumpProcess()
{
}

void PumpProcess::SetThread(dmq::IThread& thread)
{
    StateMachine::SetThread(thread);
    m_valveConn = actuators::Actuators::GetInstance().OnValveChanged.Connect(dmq::MakeDelegate(this, &PumpProcess::OnValveChanged, thread));
    m_pumpConn = actuators::Actuators::GetInstance().OnPumpChanged.Connect(dmq::MakeDelegate(this, &PumpProcess::OnPumpChanged, thread));
    m_timer.SetThread(&thread);
    m_stepTimer.SetThread(&thread);
}

void PumpProcess::Abort()
{
    AbortEvent();
}

void PumpProcess::AbortEvent()
{
    BEGIN_TRANSITION_MAP(cellutron::process::PumpProcess, AbortEvent)
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_IDLE
        TRANSITION_MAP_ENTRY(ST_ABORT)       // ST_VALVE_OPEN
        TRANSITION_MAP_ENTRY(ST_ABORT)       // ST_PUMP_ON
        TRANSITION_MAP_ENTRY(ST_ABORT)       // ST_WAITING
        TRANSITION_MAP_ENTRY(ST_ABORT)       // ST_PUMP_OFF
        TRANSITION_MAP_ENTRY(ST_ABORT)       // ST_VALVE_CLOSE
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_COMPLETE
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_ABORT
    END_TRANSITION_MAP(nullptr)
}

void PumpProcess::Start(std::shared_ptr<const cellutron::process::PumpData> data)
{
    BEGIN_TRANSITION_MAP(cellutron::process::PumpProcess, Start, data)
        TRANSITION_MAP_ENTRY(ST_VALVE_OPEN) // ST_IDLE
        TRANSITION_MAP_ENTRY(ST_VALVE_OPEN) // ST_VALVE_OPEN
        TRANSITION_MAP_ENTRY(ST_VALVE_OPEN) // ST_PUMP_ON
        TRANSITION_MAP_ENTRY(ST_VALVE_OPEN) // ST_WAITING
        TRANSITION_MAP_ENTRY(ST_VALVE_OPEN) // ST_PUMP_OFF
        TRANSITION_MAP_ENTRY(ST_VALVE_OPEN) // ST_VALVE_CLOSE
        TRANSITION_MAP_ENTRY(ST_VALVE_OPEN) // ST_COMPLETE
        TRANSITION_MAP_ENTRY(ST_VALVE_OPEN) // ST_ABORT
    END_TRANSITION_MAP(data)
}

void PumpProcess::OnValveChanged(int id, bool open) 
{
    if (m_data && id == m_data->valveId)
    {
        if (open) ValveOpened();
        else ValveClosed();
    }
}

void PumpProcess::OnPumpChanged(int id, int speed) 
{
    // We only have one pump (ID 1)
    if (m_data && id == 1)
    {
        int targetSpeed = m_data->reverse ? -static_cast<int>(m_data->speed) : static_cast<int>(m_data->speed);
        if (speed == targetSpeed) PumpStarted();
        else if (speed == 0) PumpStopped();
    }
}

void PumpProcess::OnTimerExpired() 
{
    TimerDone();
}

void PumpProcess::OnStepTimeout()
{
    // The valve or pump never reported the commanded state: the command was
    // dropped or the hardware failed. Fault the instrument; CellProcess then
    // aborts this sequence.
    DMQ_LOG_ERR("PumpProcess", "actuator step timed out in state %d", static_cast<int>(GetCurrentState()));
    dmq::databus::DataBus::Publish<FaultMsg>(topics::FAULT, { FAULT_ACTUATOR_TIMEOUT });
}

void PumpProcess::ValveOpened()
{
    BEGIN_TRANSITION_MAP(cellutron::process::PumpProcess, ValveOpened)
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_IDLE
        TRANSITION_MAP_ENTRY(ST_PUMP_ON)     // ST_VALVE_OPEN
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_PUMP_ON
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_WAITING
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_PUMP_OFF
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_VALVE_CLOSE
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_COMPLETE
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_ABORT
    END_TRANSITION_MAP(m_data)
}

void PumpProcess::ValveClosed()
{
    BEGIN_TRANSITION_MAP(cellutron::process::PumpProcess, ValveClosed)
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_IDLE
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_VALVE_OPEN
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_PUMP_ON
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_WAITING
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_PUMP_OFF
        TRANSITION_MAP_ENTRY(ST_COMPLETE)    // ST_VALVE_CLOSE
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_COMPLETE
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_ABORT
    END_TRANSITION_MAP(m_data)
}

void PumpProcess::PumpStarted()
{
    BEGIN_TRANSITION_MAP(cellutron::process::PumpProcess, PumpStarted)
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_IDLE
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_VALVE_OPEN
        TRANSITION_MAP_ENTRY(ST_WAITING)     // ST_PUMP_ON
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_WAITING
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_PUMP_OFF
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_VALVE_CLOSE
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_COMPLETE
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_ABORT
    END_TRANSITION_MAP(m_data)
}

void PumpProcess::PumpStopped()
{
    BEGIN_TRANSITION_MAP(cellutron::process::PumpProcess, PumpStopped)
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_IDLE
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_VALVE_OPEN
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_PUMP_ON
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_WAITING
        TRANSITION_MAP_ENTRY(ST_VALVE_CLOSE) // ST_PUMP_OFF
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_VALVE_CLOSE
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_COMPLETE
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_ABORT
    END_TRANSITION_MAP(m_data)
}

void PumpProcess::TimerDone()
{
    BEGIN_TRANSITION_MAP(cellutron::process::PumpProcess, TimerDone)
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_IDLE
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_VALVE_OPEN
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_PUMP_ON
        TRANSITION_MAP_ENTRY(ST_PUMP_OFF)    // ST_WAITING
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_PUMP_OFF
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_VALVE_CLOSE
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_COMPLETE
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_ABORT
    END_TRANSITION_MAP(m_data)
}

STATE_DEFINE(cellutron::process::PumpProcess, Idle, NoEventData)
{
    DMQ_LOG_INF("PumpProcess", "ST_IDLE");
    m_data = nullptr;
    m_stepTimer.Stop();
}

STATE_DEFINE(cellutron::process::PumpProcess, ValveOpen, cellutron::process::PumpData)
{
    m_data = data;
    m_timer.Stop();     // a new step: an abandoned step's wait never completes it
    m_stepTimer.Start(ACTUATOR_STEP_TIMEOUT, dmq::MakeDelegate(this, &PumpProcess::OnStepTimeout));
    DMQ_LOG_INF("PumpProcess", "ST_VALVE_OPEN (ID: %d)", data->valveId);
    actuators::Actuators::GetInstance().SetValve(data->valveId, true);
}

STATE_DEFINE(cellutron::process::PumpProcess, PumpOn, cellutron::process::PumpData)
{
    DMQ_LOG_INF("PumpProcess", "ST_PUMP_ON (Speed: %d%%, Reverse: %s)",
        data->speed, data->reverse ? "YES" : "NO");
    // Use fixed Pump ID 1. Apply negative speed for reverse direction.
    int targetSpeed = data->reverse ? -static_cast<int>(data->speed) : static_cast<int>(data->speed);
    m_stepTimer.Start(ACTUATOR_STEP_TIMEOUT, dmq::MakeDelegate(this, &PumpProcess::OnStepTimeout));
    actuators::Actuators::GetInstance().SetPump(1, targetSpeed);
}

STATE_DEFINE(cellutron::process::PumpProcess, Waiting, cellutron::process::PumpData)
{
    m_stepTimer.Stop();
    DMQ_LOG_INF("PumpProcess", "ST_WAITING (%lld ms)",
        (long long)std::chrono::duration_cast<std::chrono::milliseconds>(data->duration).count());
    m_timer.Start(data->duration, dmq::MakeDelegate(this, &PumpProcess::OnTimerExpired));
}

STATE_DEFINE(cellutron::process::PumpProcess, PumpOff, cellutron::process::PumpData)
{
    DMQ_LOG_INF("PumpProcess", "ST_PUMP_OFF");
    m_stepTimer.Start(ACTUATOR_STEP_TIMEOUT, dmq::MakeDelegate(this, &PumpProcess::OnStepTimeout));
    // Use fixed Pump ID 1
    actuators::Actuators::GetInstance().SetPump(1, 0);
}

STATE_DEFINE(cellutron::process::PumpProcess, ValveClose, cellutron::process::PumpData)
{
    DMQ_LOG_INF("PumpProcess", "ST_VALVE_CLOSE (ID: %d)", data->valveId);
    m_stepTimer.Start(ACTUATOR_STEP_TIMEOUT, dmq::MakeDelegate(this, &PumpProcess::OnStepTimeout));
    actuators::Actuators::GetInstance().SetValve(data->valveId, false);
}

STATE_DEFINE(cellutron::process::PumpProcess, Complete, NoEventData)
{
    DMQ_LOG_INF("PumpProcess", "ST_COMPLETE");
    m_stepTimer.Stop();
    OnComplete();
    InternalEvent(ST_IDLE);
}

STATE_DEFINE(cellutron::process::PumpProcess, Aborted, NoEventData)
{
    DMQ_LOG_INF("PumpProcess", "ST_ABORT");
    m_timer.Stop();
    m_stepTimer.Stop();
    actuators::Actuators::GetInstance().SetPump(1, 0);
    if (m_data)
        actuators::Actuators::GetInstance().SetValve(m_data->valveId, false);
    // Idle clears m_data: valve or pump changes still on their way are ignored
    InternalEvent(ST_IDLE);
}

} // namespace process
} // namespace cellutron
