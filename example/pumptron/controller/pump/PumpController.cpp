#include "PumpController.h"
#include "util/Constants.h"
#include "messages/TelemetryMsg.h"

using namespace dmq;
using namespace dmq::databus;
using namespace pumptron::board;

namespace pumptron {
namespace pump {

PumpController::PumpController(IBoard& board)
    : m_board(board)
    , m_thread("Pump", dmq::DEFAULT_QUEUE_SIZE, dmq::os::FullPolicy::FAULT)
    , m_setpointRpm(DEFAULT_SETPOINT_RPM)
{
}

PumpController::~PumpController()
{
    Stop();
}

bool PumpController::Start(std::optional<dmq::Duration> watchdog)
{
    if (!m_thread.CreateThread(watchdog)) {
        DMQ_LOG_ERR("Pump", "failed to create thread");
        return false;
    }

    // Board init touches peripherals; do it on the pump thread that will own
    // them, and wait for it: once Start() returns, the commands topic has its
    // subscriber, so the platform can start the link
    auto init = MakeDelegate(this, &PumpController::Init, m_thread, dmq::WAIT_INFINITE);
    init();
    if (!init.IsSuccess() || !m_ready) {
        DMQ_LOG_ERR("Pump", "Init() did not run on the pump thread");
        return false;
    }
    return true;
}

void PumpController::Stop()
{
    // The sources first (the timers, the DataBus), then the thread they post
    // to; the deadline watch only after the thread that runs its callbacks
    m_ready = false;
    m_controlTimer.Stop();
    m_heartbeatTimer.Stop();
    m_controlConn.Disconnect();
    m_heartbeatConn.Disconnect();
    m_commandConn.Disconnect();
    m_thread.ExitThread();
    m_guiWatch.reset();
    m_linkErrorPending = false;
    m_resyncPending = false;
}

void PumpController::Init()
{
    m_board.Init();
    m_board.Sample(0.0f);   // seed the filters
    m_model.Reset(m_board.ReadAmbientTempC());
    m_board.SetIndicator(Indicator::POWER, true);

    // Late local subscribers get the current state immediately.
    DataBus::LastValueCache(topics::STATUS, true);

    m_commandConn = DataBus::Subscribe<PumpCommandMsg>(
        topics::CMD, MakeDelegate(this, &PumpController::OnCommand), &m_thread);

    // GUI liveness: any heartbeat re-arms the deadline; silence for
    // HEARTBEAT_TIMEOUT fires OnGuiLinkLost() (repeatedly, until it resumes).
    m_guiWatch.emplace(
        topics::HB_GUI,
        HEARTBEAT_TIMEOUT,
        MakeDelegate(this, &PumpController::OnGuiHeartbeat),
        MakeDelegate(this, &PumpController::OnGuiLinkLost),
        &m_thread);

    m_lastTick = Clock::now();
    m_controlConn = m_controlTimer.OnExpired.Connect(
        util::MakeTimerDelegate(this, &PumpController::OnControlTick, m_thread));
    m_controlTimer.Start(CONTROL_PERIOD);

    m_heartbeatConn = m_heartbeatTimer.OnExpired.Connect(
        util::MakeTimerDelegate(this, &PumpController::OnHeartbeatTick, m_thread));
    m_heartbeatTimer.Start(HEARTBEAT_PERIOD);

    EnterState(PumpState::IDLE);
    m_ready = true;
    DMQ_LOG_INF("Pump", "ready on %s board", m_board.Name());
}

// ---------------------------------------------------------------------------
// Commands
// ---------------------------------------------------------------------------

void PumpController::OnCommand(const PumpCommandMsg& msg)
{
    switch (msg.command) {
    case PumpCommand::START:
        if (m_state == PumpState::IDLE) {
            DMQ_LOG_INF("Pump", "START");
            EnterState(PumpState::PRIMING);
        }
        break;

    case PumpCommand::STOP:
        if (m_state == PumpState::PRIMING || m_state == PumpState::RUNNING) {
            DMQ_LOG_INF("Pump", "STOP");
            EnterState(PumpState::STOPPING);
        }
        break;

    case PumpCommand::ESTOP:
        DMQ_LOG_WRN("Pump", "E-STOP (remote)");
        Trip(AlarmCode::ESTOP_REMOTE);
        break;

    case PumpCommand::RESET:
        TryReset();
        break;

    case PumpCommand::SET_SPEED: {
        uint16_t rpm = msg.setpointRpm;
        if (rpm < MIN_SETPOINT_RPM) rpm = MIN_SETPOINT_RPM;
        if (rpm > MAX_SETPOINT_RPM) rpm = MAX_SETPOINT_RPM;
        m_setpointRpm = rpm;
        PublishStatus();
        break;
    }

    case PumpCommand::QUERY:
        PublishStatus();
        RepublishActiveAlarms();
        break;
    }
}

// ---------------------------------------------------------------------------
// Control loop
// ---------------------------------------------------------------------------

void PumpController::OnControlTick()
{
    const TimePoint now = Clock::now();
    float dt = std::chrono::duration<float>(now - m_lastTick).count();
    m_lastTick = now;
    if (dt < 0.0f || dt > 0.25f) dt = 0.05f;   // guard against first tick / debugger halt

    m_board.Sample(dt);
    const float ambientC = m_board.ReadAmbientTempC();
    const float extVibG = m_board.ReadVibrationG();

    // Local stop button (edge-triggered)
    const bool pressed = m_board.IsLocalStopPressed();
    if (pressed && !m_localStopWasPressed) {
        DMQ_LOG_WRN("Pump", "E-STOP (board button)");
        Trip(AlarmCode::ESTOP_LOCAL);
    }
    m_localStopWasPressed = pressed;

    m_model.Step(dt, TargetRpm(), RampRate(), ambientC, extVibG);

    switch (m_state) {
    case PumpState::PRIMING:
        if (now - m_stateEntered >= PRIME_TIME)
            EnterState(PumpState::RUNNING);
        break;
    case PumpState::STOPPING:
        if (m_model.Rpm() < STOPPED_RPM)
            EnterState(PumpState::IDLE);
        break;
    default:
        break;
    }

    CheckProtections(dt);


    if (++m_tickCount % TELEMETRY_DIVIDER == 0)
        PublishTelemetry(ambientC);
}

void PumpController::CheckProtections(float dtSec)
{
    const float tempC = m_model.MotorTempC();
    const float vibG = m_model.VibrationG();
    const bool turning = m_state == PumpState::PRIMING
                      || m_state == PumpState::RUNNING
                      || m_state == PumpState::STOPPING;

    // Over-temperature
    if (tempC > TEMP_TRIP_C)
        Trip(AlarmCode::OVER_TEMP);

    const size_t tempIdx = static_cast<size_t>(AlarmCode::TEMP_HIGH);
    if (!m_alarmActive[tempIdx] && tempC > TEMP_WARN_C)
        SetAlarm(AlarmCode::TEMP_HIGH, AlarmSeverity::WARNING, true);
    else if (m_alarmActive[tempIdx] && tempC < TEMP_WARN_C - 3.0f)
        SetAlarm(AlarmCode::TEMP_HIGH, AlarmSeverity::WARNING, false);

    // Vibration: warn any time, trip only while the pump is turning and
    // the level is sustained (a single knock should not fault the pump).
    const size_t vibIdx = static_cast<size_t>(AlarmCode::VIBRATION_HIGH);
    if (!m_alarmActive[vibIdx] && vibG > VIB_WARN_G)
        SetAlarm(AlarmCode::VIBRATION_HIGH, AlarmSeverity::WARNING, true);
    else if (m_alarmActive[vibIdx] && vibG < VIB_WARN_G * 0.85f)
        SetAlarm(AlarmCode::VIBRATION_HIGH, AlarmSeverity::WARNING, false);

    if (turning && vibG > VIB_TRIP_G)
        m_vibOverTripSec += dtSec;
    else
        m_vibOverTripSec = 0.0f;

    if (m_vibOverTripSec >= std::chrono::duration<float>(VIB_TRIP_TIME).count())
        Trip(AlarmCode::VIBRATION_TRIP);
}

float PumpController::TargetRpm() const
{
    switch (m_state) {
    case PumpState::PRIMING: return static_cast<float>(PRIME_RPM);
    case PumpState::RUNNING: return static_cast<float>(m_setpointRpm);
    default:                 return 0.0f;
    }
}

float PumpController::RampRate() const
{
    switch (m_state) {
    case PumpState::STOPPING: return RAMP_DOWN_RPM_PER_S;
    case PumpState::FAULT:    return COAST_RPM_PER_S;
    default:                  return RAMP_UP_RPM_PER_S;
    }
}

// ---------------------------------------------------------------------------
// State machine
// ---------------------------------------------------------------------------

void PumpController::EnterState(PumpState state, AlarmCode fault)
{
    m_state = state;
    m_fault = fault;
    m_stateEntered = Clock::now();
    m_vibOverTripSec = 0.0f;

    m_board.SetIndicator(Indicator::RUNNING, state == PumpState::PRIMING || state == PumpState::RUNNING);
    m_board.SetIndicator(Indicator::FAULT, state == PumpState::FAULT);

    DMQ_LOG_INF("Pump", "-> %s", ToString(state));
    // Not Init()'s first IDLE: the link starts after Start(), so it would have
    // no subscriber; a GUI gets the status when it connects (OnGuiHeartbeat())
    if (m_ready)
        PublishStatus();
}

void PumpController::Trip(AlarmCode code)
{
    if (m_state == PumpState::FAULT)
        return;     // first fault wins and stays latched

    SetAlarm(code, AlarmSeverity::FAULT, true);
    EnterState(PumpState::FAULT, code);
}

void PumpController::TryReset()
{
    if (m_state != PumpState::FAULT)
        return;

    const char* refusal = nullptr;
    if (m_model.Rpm() >= STOPPED_RPM)
        refusal = "pump still turning";
    else if (m_model.MotorTempC() >= TEMP_RESET_C)
        refusal = "motor still hot";
    else if (m_board.IsLocalStopPressed())
        refusal = "board stop button held";

    if (refusal) {
        DMQ_LOG_WRN("Pump", "RESET refused (%s)", refusal);
        PublishStatus();   // resync the GUI's view of the latched fault
        return;
    }

    DMQ_LOG_INF("Pump", "RESET");
    SetAlarm(m_fault, AlarmSeverity::FAULT, false);
    EnterState(PumpState::IDLE);
}

// ---------------------------------------------------------------------------
// Link supervision
// ---------------------------------------------------------------------------

void PumpController::OnHeartbeatTick()
{
    DataBus::Publish<HeartbeatMsg>(topics::HB_CONTROLLER, HeartbeatMsg(++m_heartbeatCount));

    // LINK_DEGRADED: blink POWER while active, clear once error-free for a while.
    const size_t linkIdx = static_cast<size_t>(AlarmCode::LINK_DEGRADED);
    if (m_alarmActive[linkIdx]) {
        if (Clock::now() - m_lastLinkError >= LINK_DEGRADED_HOLD) {
            SetAlarm(AlarmCode::LINK_DEGRADED, AlarmSeverity::WARNING, false);
            m_board.SetIndicator(Indicator::POWER, true);
        } else {
            m_board.ToggleIndicator(Indicator::POWER);
        }
    }
}

// ---------------------------------------------------------------------------
// Link / DataBus error reporting (callable from any thread)
// ---------------------------------------------------------------------------

void PumpController::ReportLinkError(const char* what)
{
    DMQ_LOG_WRN("Pump", "link error: %s", what);
    if (!m_ready)
        return;     // before Init(): nothing to raise yet, log only
    // A full queue faults (FullPolicy::FAULT), so a post that returns was queued
    if (!m_linkErrorPending.exchange(true))
        MakeDelegate(this, &PumpController::HandleLinkError, m_thread).AsyncInvoke();
}

void PumpController::RequestResync()
{
    if (!m_ready)
        return;
    if (!m_resyncPending.exchange(true))
        MakeDelegate(this, &PumpController::HandleResync, m_thread).AsyncInvoke();
}

void PumpController::HandleLinkError()
{
    m_linkErrorPending = false;
    const TimePoint now = Clock::now();
    // No GUI, or one that just connected: the failure is a message sent while
    // nobody was listening, already superseded by the reconnect resync.
    if (!m_guiOnline || now - m_guiOnlineSince < LINK_UP_GRACE) {
        DMQ_LOG_WRN("Pump", "link error while GUI offline or just connected, not raised");
        return;
    }
    m_lastLinkError = now;
    SetAlarm(AlarmCode::LINK_DEGRADED, AlarmSeverity::WARNING, true);
}

void PumpController::HandleResync()
{
    m_resyncPending = false;
    const TimePoint now = Clock::now();
    // No GUI -> nothing to resync (it resyncs itself on reconnect via QUERY).
    if (!m_guiOnline || now - m_lastResync < RESYNC_MIN_INTERVAL)
        return;
    m_lastResync = now;
    DMQ_LOG_WRN("Pump", "resyncing status/alarms after delivery failure");
    PublishStatus();
    RepublishActiveAlarms();
}

void PumpController::OnGuiHeartbeat(const HeartbeatMsg&)
{
    if (!m_guiOnline) {
        m_guiOnline = true;
        m_guiOnlineSince = Clock::now();
        DMQ_LOG_INF("Pump", "GUI link up");
        SetAlarm(AlarmCode::GUI_LINK_LOST, AlarmSeverity::WARNING, false);
        // Bring a (re)connected GUI up to date without waiting for a change.
        PublishStatus();
        RepublishActiveAlarms();
    }
}

void PumpController::OnGuiLinkLost()
{
    // Fires every HEARTBEAT_TIMEOUT while the GUI stays silent; log the transition only.
    if (m_guiOnline)
        DMQ_LOG_WRN("Pump", "GUI link lost");
    m_guiOnline = false;

    // No operator watching -> never keep the pump running unattended.
    if (m_state == PumpState::PRIMING || m_state == PumpState::RUNNING) {
        SetAlarm(AlarmCode::GUI_LINK_LOST, AlarmSeverity::WARNING, true);
        EnterState(PumpState::STOPPING);
    }
}

// ---------------------------------------------------------------------------
// Publishing
// ---------------------------------------------------------------------------

void PumpController::Serve(dmq::databus::ServiceLink& services)
{
    // On m_thread, like every other handler here: the state it reads is
    // this thread's alone, so no lock is needed
    services.Serve<StatusRequestMsg, PumpStatusMsg>(RID_GET_STATUS,
        dmq::MakeDelegate(this, &PumpController::GetStatus), &m_thread);
}

dmq::databus::RequestResult<PumpStatusMsg> PumpController::GetStatus(const StatusRequestMsg&)
{
    return PumpStatusMsg(m_state, m_fault, m_setpointRpm);
}

void PumpController::PublishStatus()
{
    DataBus::Publish<PumpStatusMsg>(topics::STATUS, PumpStatusMsg(m_state, m_fault, m_setpointRpm));
}

void PumpController::PublishTelemetry(float ambientC)
{
    TelemetryMsg msg;
    msg.rpm = m_model.Rpm();
    msg.flowLpm = m_model.FlowLpm();
    msg.pressureBar = m_model.PressureBar();
    msg.motorTempC = m_model.MotorTempC();
    msg.ambientTempC = ambientC;
    msg.vibrationG = m_model.VibrationG();
    DataBus::Publish<TelemetryMsg>(topics::TELEMETRY, msg);

    m_board.ToggleIndicator(Indicator::ACTIVITY);
}

void PumpController::SetAlarm(AlarmCode code, AlarmSeverity severity, bool active)
{
    const size_t idx = static_cast<size_t>(code);
    if (code == AlarmCode::NONE || idx >= ALARM_COUNT || m_alarmActive[idx] == active)
        return;

    m_alarmActive[idx] = active;
    m_alarmSeverity[idx] = severity;
    DMQ_LOG_WRN("Pump", "alarm %s %s", ToString(code), active ? "RAISED" : "cleared");
    DataBus::Publish<AlarmMsg>(topics::ALARM, AlarmMsg(code, severity, active));
}

void PumpController::RepublishActiveAlarms()
{
    for (size_t i = 1; i < ALARM_COUNT; ++i) {
        if (m_alarmActive[i])
            DataBus::Publish<AlarmMsg>(topics::ALARM,
                AlarmMsg(static_cast<AlarmCode>(i), m_alarmSeverity[i], true));
    }
}

} // namespace pump
} // namespace pumptron
