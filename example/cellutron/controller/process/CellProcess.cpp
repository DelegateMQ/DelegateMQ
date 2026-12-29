#include "CellProcess.h"
#include "Logger.h"
#include "PumpProcess.h"
#include "messages/RunStatusMsg.h"
#include "Constants.h"
#include "actuators/Actuators.h"
#include "sensors/Sensors.h"

using namespace dmq;
using namespace dmq::os;
using namespace dmq::util;

namespace cellutron {
namespace process {

CellProcess::CellProcess(actuators::Centrifuge& centrifuge, PumpProcess& pumpProcess) :
    StateMachine(ST_MAX_STATES),
    m_centrifuge(centrifuge),
    m_pumpProcess(pumpProcess)
{
}

CellProcess::~CellProcess()
{
}

void CellProcess::SetThread(dmq::IThread& thread)
{
    StateMachine::SetThread(thread);
    m_centrifugeConn = m_centrifuge.OnTargetReached.Connect(dmq::MakeDelegate(this, &CellProcess::OnCentrifugeTargetReached, thread));
    m_valveConn = actuators::Actuators::GetInstance().OnValveChanged.Connect(dmq::MakeDelegate(this, &CellProcess::OnValveChanged, thread));
    m_pumpConn = actuators::Actuators::GetInstance().OnPumpChanged.Connect(dmq::MakeDelegate(this, &CellProcess::OnPumpChanged, thread));
    m_timerConn = m_timer.OnExpired.Connect(dmq::util::MakeTimerDelegate(this, &CellProcess::OnTimerExpired, thread));
    m_pumpCompleteConn = m_pumpProcess.OnComplete.Connect(dmq::MakeDelegate(this, &CellProcess::OnPumpComplete, thread));
}

void CellProcess::StartProcess()
{
    BEGIN_TRANSITION_MAP(cellutron::process::CellProcess, StartProcess)
        TRANSITION_MAP_ENTRY(ST_FILL_SOLUTION_A) // ST_IDLE
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)      // ST_FILL_SOLUTION_A
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)      // ST_FILL_SOLUTION_B
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)      // ST_FILL_CELLS
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)      // ST_SPIN_UP
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)      // ST_SPIN_DOWN
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)      // ST_DRAIN
        TRANSITION_MAP_ENTRY(ST_FILL_SOLUTION_A) // ST_COMPLETE
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)      // ST_ABORTING
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)      // ST_FAULT (Locked)
    END_TRANSITION_MAP(nullptr)
}

void CellProcess::GenerateFault()
{
    this->FaultEvent();
}

void CellProcess::FaultEvent()
{
    BEGIN_TRANSITION_MAP(cellutron::process::CellProcess, FaultEvent)
        TRANSITION_MAP_ENTRY(ST_FAULT) // ST_IDLE
        TRANSITION_MAP_ENTRY(ST_FAULT) // ST_FILL_SOLUTION_A
        TRANSITION_MAP_ENTRY(ST_FAULT) // ST_FILL_SOLUTION_B
        TRANSITION_MAP_ENTRY(ST_FAULT) // ST_FILL_CELLS
        TRANSITION_MAP_ENTRY(ST_FAULT) // ST_SPIN_UP
        TRANSITION_MAP_ENTRY(ST_FAULT) // ST_SPIN_DOWN
        TRANSITION_MAP_ENTRY(ST_FAULT) // ST_DRAIN
        TRANSITION_MAP_ENTRY(ST_FAULT) // ST_COMPLETE
        TRANSITION_MAP_ENTRY(ST_FAULT) // ST_ABORTING
        TRANSITION_MAP_ENTRY(EVENT_IGNORED) // ST_FAULT
    END_TRANSITION_MAP(nullptr)
}

void CellProcess::AbortProcess()
{
    // Unlike the other external events, this one checks state before its
    // transition map, so it moves to the state machine thread first: the
    // check reads m_processStartTime, which the states write there.
    if (!IsOnStateMachineThread()) {
        dmq::MakeDelegate(this, &CellProcess::AbortProcess, *GetThread())();
        return;
    }

    // Debounce: Ignore aborts that happen within 1000ms of starting.
    // This prevents simulation "echoes" or race conditions from halting the system immediately.
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        dmq::Clock::now() - m_processStartTime).count();

    if (m_processStarted && elapsed < 1000) {
        DMQ_LOG_WRN("CellProcess", "ABORT IGNORED (Debounce Active, Elapsed: %lld ms)", (long long)elapsed);
        return;
    }

    BEGIN_TRANSITION_MAP(cellutron::process::CellProcess, AbortProcess)
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)      // ST_IDLE
        TRANSITION_MAP_ENTRY(ST_ABORTING)        // ST_FILL_SOLUTION_A
        TRANSITION_MAP_ENTRY(ST_ABORTING)        // ST_FILL_SOLUTION_B
        TRANSITION_MAP_ENTRY(ST_ABORTING)        // ST_FILL_CELLS
        TRANSITION_MAP_ENTRY(ST_ABORTING)        // ST_SPIN_UP
        TRANSITION_MAP_ENTRY(ST_ABORTING)        // ST_SPIN_DOWN
        TRANSITION_MAP_ENTRY(ST_ABORTING)        // ST_DRAIN
        TRANSITION_MAP_ENTRY(ST_IDLE)            // ST_COMPLETE
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)      // ST_ABORTING
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)      // ST_FAULT
    END_TRANSITION_MAP(nullptr)
}

void CellProcess::OnCentrifugeTargetReached(uint16_t rpm)
{
    if (rpm > 0)
        this->CentrifugeAtSpeed();
    else
        this->CentrifugeStopped();
}

void CellProcess::OnValveChanged(int id, bool open)
{
    this->ValveChanged(id, open);
}

void CellProcess::OnPumpChanged(int id, int speed)
{
    this->PumpChanged(id, speed);
}

void CellProcess::OnTimerExpired()
{
    this->TimerExpired();
}

void CellProcess::OnPumpComplete()
{
    this->PumpComplete();
}

void CellProcess::PumpComplete()
{
    BEGIN_TRANSITION_MAP(cellutron::process::CellProcess, PumpComplete)
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)      // ST_IDLE
        TRANSITION_MAP_ENTRY(ST_FILL_SOLUTION_B) // ST_FILL_SOLUTION_A
        TRANSITION_MAP_ENTRY(ST_FILL_CELLS)      // ST_FILL_SOLUTION_B
        TRANSITION_MAP_ENTRY(ST_SPIN_UP)         // ST_FILL_CELLS
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)      // ST_SPIN_UP
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)      // ST_SPIN_DOWN
        TRANSITION_MAP_ENTRY(ST_COMPLETE)        // ST_DRAIN
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)      // ST_COMPLETE
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)      // ST_ABORTING
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)      // ST_FAULT
    END_TRANSITION_MAP(nullptr)
}

void CellProcess::ValveChanged(int id, bool open)
{
    BEGIN_TRANSITION_MAP(cellutron::process::CellProcess, ValveChanged, id, open)
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_IDLE
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_FILL_SOLUTION_A
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_FILL_SOLUTION_B
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_FILL_CELLS
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_SPIN_UP
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_SPIN_DOWN
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_DRAIN
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_COMPLETE
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_ABORTING
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_FAULT
    END_TRANSITION_MAP(nullptr)
}

void CellProcess::PumpChanged(int id, int speed)
{
    BEGIN_TRANSITION_MAP(cellutron::process::CellProcess, PumpChanged, id, speed)
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_IDLE
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_FILL_SOLUTION_A
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_FILL_SOLUTION_B
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_FILL_CELLS
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_SPIN_UP
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_SPIN_DOWN
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_DRAIN
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_COMPLETE
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_ABORTING
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_FAULT
    END_TRANSITION_MAP(nullptr)
}

void CellProcess::TimerExpired()
{
    BEGIN_TRANSITION_MAP(cellutron::process::CellProcess, TimerExpired)
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_IDLE
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_FILL_SOLUTION_A
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_FILL_SOLUTION_B
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_FILL_CELLS
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_SPIN_UP
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_SPIN_DOWN
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_DRAIN
        TRANSITION_MAP_ENTRY(ST_FILL_SOLUTION_A) // ST_COMPLETE
        TRANSITION_MAP_ENTRY(ST_IDLE)        // ST_ABORTING
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_FAULT
    END_TRANSITION_MAP(nullptr)
}

void CellProcess::CentrifugeAtSpeed()
{
    BEGIN_TRANSITION_MAP(cellutron::process::CellProcess, CentrifugeAtSpeed)
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_IDLE
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_FILL_SOLUTION_A
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_FILL_SOLUTION_B
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_FILL_CELLS
        TRANSITION_MAP_ENTRY(ST_SPIN_DOWN)   // ST_SPIN_UP
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_SPIN_DOWN
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_DRAIN
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_COMPLETE
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_ABORTING
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_FAULT
    END_TRANSITION_MAP(nullptr)
}

void CellProcess::CentrifugeStopped()
{
    BEGIN_TRANSITION_MAP(cellutron::process::CellProcess, CentrifugeStopped)
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_IDLE
        TRANSITION_MAP_ENTRY(ST_IDLE)        // ST_FILL_SOLUTION_A
        TRANSITION_MAP_ENTRY(ST_IDLE)        // ST_FILL_SOLUTION_B
        TRANSITION_MAP_ENTRY(ST_IDLE)        // ST_FILL_CELLS
        TRANSITION_MAP_ENTRY(ST_IDLE)        // ST_SPIN_UP
        TRANSITION_MAP_ENTRY(ST_DRAIN)       // ST_SPIN_DOWN
        TRANSITION_MAP_ENTRY(ST_COMPLETE)    // ST_DRAIN
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_COMPLETE
        TRANSITION_MAP_ENTRY(ST_IDLE)        // ST_ABORTING
        TRANSITION_MAP_ENTRY(EVENT_IGNORED)  // ST_FAULT
    END_TRANSITION_MAP(nullptr)
}

STATE_DEFINE(cellutron::process::CellProcess, Idle, NoEventData)
{
    DMQ_LOG_INF("CellProcess", "ST_IDLE");
    dmq::databus::DataBus::Publish<RunStatusMsg>(topics::STATUS_RUN, { RunStatus::IDLE });
    m_timer.Stop();
}

STATE_DEFINE(cellutron::process::CellProcess, FillSolutionA, NoEventData)
{
    m_processStartTime = dmq::Clock::now();
    m_processStarted = true;
    DMQ_LOG_INF("CellProcess", "ST_FILL_SOLUTION_A");
    dmq::databus::DataBus::Publish<RunStatusMsg>(topics::STATUS_RUN, { RunStatus::PROCESSING });
    // Use Pump ID 1, Valve 1, Forward
    m_pumpProcess.Start(dmq::xmake_shared<PumpData>(1, 50, std::chrono::seconds(2), false));
}

STATE_DEFINE(cellutron::process::CellProcess, FillSolutionB, NoEventData)
{
    DMQ_LOG_INF("CellProcess", "ST_FILL_SOLUTION_B");
    // Use Pump ID 1, Valve 2, Forward
    m_pumpProcess.Start(dmq::xmake_shared<PumpData>(2, 50, std::chrono::seconds(2), false));
}

STATE_DEFINE(cellutron::process::CellProcess, FillCells, NoEventData)
{
    DMQ_LOG_INF("CellProcess", "ST_FILL_CELLS");
    // Use Pump ID 1, Valve 3, Forward
    m_pumpProcess.Start(dmq::xmake_shared<PumpData>(3, 25, std::chrono::seconds(2), false));
}

STATE_DEFINE(cellutron::process::CellProcess, SpinUp, NoEventData)
{
    DMQ_LOG_INF("CellProcess", "ST_SPIN_UP (Starting Centrifuge Ramp)");
    m_centrifuge.StartRamp(dmq::xmake_shared<actuators::Centrifuge::RampData>(MAX_CENTRIFUGE_RPM, std::chrono::milliseconds(5000)));
}

STATE_DEFINE(cellutron::process::CellProcess, SpinDown, NoEventData)
{
    DMQ_LOG_INF("CellProcess", "ST_SPIN_DOWN (Decelerating Centrifuge)");
    m_centrifuge.StopRamp(dmq::xmake_shared<actuators::Centrifuge::RampData>(0, std::chrono::milliseconds(5000)));
}

STATE_DEFINE(cellutron::process::CellProcess, Drain, NoEventData)
{
    DMQ_LOG_INF("CellProcess", "ST_DRAIN");
    // Use Pump ID 1, Valve 4, Reverse
    m_pumpProcess.Start(dmq::xmake_shared<PumpData>(4, 100, std::chrono::seconds(3), true));
}

STATE_DEFINE(cellutron::process::CellProcess, Complete, NoEventData)
{
    DMQ_LOG_INF("CellProcess", "ST_COMPLETE (Waiting 100ms to Auto-Restart)");
    dmq::databus::DataBus::Publish<RunStatusMsg>(topics::STATUS_RUN, { RunStatus::IDLE });
    m_timer.Start(std::chrono::milliseconds(100), true);
}

STATE_DEFINE(cellutron::process::CellProcess, Aborting, NoEventData)
{
    DMQ_LOG_INF("CellProcess", "ST_ABORTING (Shutting down hardware)");
    dmq::databus::DataBus::Publish<RunStatusMsg>(topics::STATUS_RUN, { RunStatus::ABORTING });

    // Abandon the pump sequence: stops the pump and closes its valve, and a
    // valve change still on its way can't restart it
    m_pumpProcess.Abort();

    // Stop centrifuge ramp
    m_centrifuge.StopRamp(dmq::xmake_shared<actuators::Centrifuge::RampData>(0, std::chrono::milliseconds(1000)));

    // Set a safety timeout to ensure we return to IDLE even if centrifuge already stopped
    m_timer.Start(std::chrono::milliseconds(2000));
}

STATE_DEFINE(cellutron::process::CellProcess, Fault, NoEventData)
{
    DMQ_LOG_INF("CellProcess", "ST_FAULT");
    dmq::databus::DataBus::Publish<RunStatusMsg>(topics::STATUS_RUN, { RunStatus::FAULT });
    
    // Abandon the pump sequence: stops the pump and closes its valve, and a
    // valve change still on its way can't restart it
    m_pumpProcess.Abort();

    m_centrifuge.StopRamp(dmq::xmake_shared<actuators::Centrifuge::RampData>(0, std::chrono::milliseconds(2000)));
}

} // namespace process
} // namespace cellutron
