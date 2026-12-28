/**
 * @file controller/platform/h755/cm7/main.cpp
 * @brief Pumptron on the NUCLEO-H755ZI-Q, Cortex-M7: the gateway between the
 *        GUI (Ethernet) and the controller on the Cortex-M4 (shared memory).
 *
 * The pump controller runs on the Cortex-M4 (cm4/controller.cpp), the same
 * code as on the other targets. This core is the network side:
 *   - Ethernet and lwIP, its address from DHCP (net.c, ethernetif.c)
 *   - the link to the M4: LinkNode over ShmRingTransport in
 *     SRAM4, a hardware semaphore interrupt as each core's doorbell. Wired
 *     the way the GUI wires its link (ConfigureGuiLink()).
 *   - the link to the GUI: a UDP NetworkNode, wired the way the controller
 *     wires its link (ConfigureControllerLink()).
 *   Both with Delivery::RELAY: a topic from one link goes out the other, so
 *   to the GUI this board is the controller, and to the controller it is the
 *   GUI. The GUI's GetStatus requests are forwarded to the M4 and answered
 *   from there.
 *   - the M4's console: its printf() output, from a ring in SRAM4, marked [M4]
 *     (a low-priority task prints it)
 *   - the tools, as on the ESP32-S3: every DataBus message this gateway relays
 *     to dmq-spy (UDP to the GUI's PC, port 9999), its node, link health and
 *     threads to dmq-monitor and dmq-thread (multicast 239.1.1.1:9998), and
 *     the M4's threads to dmq-thread too, as node "Controller"
 *
 * Start the GUI with `--udp <this board's address>` (printed at startup).
 */

#include "delegate-mq/DelegateMQ.h"
#include "delegate-mq/extras/databus/LinkNode.h"
#include "delegate-mq/extras/databus/NetworkNode.h"
#include "delegate-mq/extras/databus/SpyReporter.h"
#include "delegate-mq/extras/databus/SpyLogSink.h"
#include "delegate-mq/extras/databus/NodeReporter.h"
#include "delegate-mq/extras/util/LogSinks.h"
#include "delegate-mq/extras/util/ThreadMonitor.h"
#include "delegate-mq/extras/util/ThreadMonitorSer.h"
#include "util/Topology.h"
#include "util/Stringifiers.h"
#include "system.h"
#include "board.h"
#include "net.h"
#include "Shared.h"
#include "Iwdg.h"
#include "messages/AlarmMsg.h"
#include "messages/PumpCommandMsg.h"
#include "delegate-mq/port/transport/shm-ring/Stm32HsemSignal.h"
#include "FreeRTOS.h"
#include "task.h"
#include "timers.h"
#include <cstdio>
#include <cstring>

#ifndef PUMPTRON_GUI_ADDRESS
#define PUMPTRON_GUI_ADDRESS "192.168.0.100"    // CMakeLists.txt sets it
#endif

using namespace pumptron;
using ShmLink = dmq::databus::LinkNode<h755::ShmTransport>;
using GuiLink = dmq::databus::NetworkNode<dmq::transport::UdpTransport>;

namespace {

constexpr uint32_t DHCP_TIMEOUT_MS = 15000;
constexpr uint32_t STARTUP_STACK_WORDS = 2048;
constexpr uint32_t LINK_RX_STACK_WORDS = 1536;
constexpr auto FORWARD_TIMEOUT = std::chrono::milliseconds(1000);
constexpr uint16_t SPY_PORT = 9999;                     // dmq-spy, on the GUI's PC
constexpr const char* MONITOR_GROUP = "239.1.1.1";      // dmq-monitor and dmq-thread
constexpr uint16_t MONITOR_PORT = 9998;
constexpr int PRIORITY_DIAGNOSTICS = 2;                 // below the links and the pump
constexpr uint32_t CONSOLE_STACK_WORDS = 768;
constexpr uint32_t CONSOLE_POLL_MS = 20;

dmq::transport::Stm32HsemSignal s_signal(h755::HSEM_DOORBELL_M7, h755::HSEM_DOORBELL_M4);
ShmLink* s_shmLink = nullptr;

void ShmRxTask(void*)
{
    // Each Poll() sleeps on the doorbell until the M4 sends (up to the
    // transport's receive timeout)
    for (;;) {
        if (s_shmLink->Poll(1) < 0)
            vTaskDelay(pdMS_TO_TICKS(10));
    }
}

/// The GUI's GetStatus, answered by the controller on the M4. On the
/// service thread, not a link's receive thread, so it may block.
dmq::databus::RequestResult<PumpStatusMsg> ForwardGetStatus(const StatusRequestMsg& req)
{
    return s_shmLink->Services().Request<StatusRequestMsg, PumpStatusMsg>(RID_GET_STATUS, req, FORWARD_TIMEOUT);
}

/// The M4's printf() output (h755::Shared::console), line by line, marked [M4]
void DrainM4Console()
{
    static char line[160];
    static size_t len = 0;
    h755::ConsoleRing& r = h755::GetShared().console;
    uint32_t tail = r.tail.load(std::memory_order_relaxed);
    const uint32_t head = r.head.load(std::memory_order_acquire);
    for (; tail != head; tail++) {
        const char c = r.buf[tail & (h755::ConsoleRing::SIZE - 1)];
        if (c == '\n' || len == sizeof line - 1) {
            line[len] = '\0';
            printf("[M4] %s\n", line);
            len = 0;
            if (c == '\n')
                continue;
        }
        line[len++] = c;
    }
    r.tail.store(tail, std::memory_order_release);

    // Bytes the M4 dropped because this ring was full: reported as they grow
    static uint32_t reportedDropped = 0;
    const uint32_t dropped = r.dropped.load(std::memory_order_relaxed);
    if (dropped != reportedDropped) {
        printf("[M4] (%lu bytes of console output dropped: the ring was full)\n",
               static_cast<unsigned long>(dropped - reportedDropped));
        reportedDropped = dropped;
    }
}

/// A fault the M4 recorded: printed once
void CheckM4Fault()
{
    static bool reported = false;
    const h755::M4Fault& f = h755::GetShared().m4Fault;
    if (reported || f.magic != h755::M4Fault::FAULT_MAGIC)
        return;
    // The M4 wrote the record, then the magic (M4RecordFault()): read the
    // record only after seeing the magic
    __DMB();
    reported = true;
    char file[sizeof f.file + 1];
    memcpy(file, f.file, sizeof f.file);
    file[sizeof f.file] = '\0';
    printf("[M4] FAULT: %s line %lu (the controller stopped; IWDG2 resets the board)\n", file,
           static_cast<unsigned long>(f.line));
}

/// @brief The gateway's own alarm: CONTROLLER_LINK_DEGRADED to the GUI while
///        the shared-memory link to the M4 is down, or for LINK_DEGRADED_HOLD
///        after it fails a delivery, drops a frame or backs up.
/// @details ACKs are per hop: the GUI's command is ACKed by this gateway, so
///          only this gateway sees it fail on the way to the M4. The alarm
///          goes out on the GUI link (topics::ALARM), and again when the GUI
///          asks for the active alarms (a QUERY command, which this gateway
///          relays and sees). Every handler runs on one thread.
class ControllerLinkAlarm {
public:
    void Start(ShmLink& link, dmq::os::Thread& thread)
    {
        using dmq::MakeDelegate;
        m_stateConn   = link.OnLinkStateChanged.Connect(MakeDelegate(this, &ControllerLinkAlarm::OnLinkState, thread));
        m_failConn    = link.OnDeliveryFailed.Connect(MakeDelegate(this, &ControllerLinkAlarm::OnDeliveryFailed, thread));
        m_dropConn    = link.OnSendDropped.Connect(MakeDelegate(this, &ControllerLinkAlarm::OnSendDropped, thread));
        m_capConn     = link.OnPeerCapExceeded.Connect(MakeDelegate(this, &ControllerLinkAlarm::OnBacklog, thread));
        m_pendingConn = link.OnPeerPendingExceeded.Connect(MakeDelegate(this, &ControllerLinkAlarm::OnBacklog, thread));
        m_commandConn = dmq::databus::DataBus::Subscribe<PumpCommandMsg>(
            topics::CMD, MakeDelegate(this, &ControllerLinkAlarm::OnCommand), &thread);
        m_tickConn = m_tick.OnExpired.Connect(
            dmq::util::MakeTimerDelegate(this, &ControllerLinkAlarm::OnTick, thread));
        m_tick.Start(std::chrono::seconds(1));
    }

private:
    void OnLinkState(const dmq::xstring&, bool up)
    {
        m_linkUp = up;
        if (up) {
            m_lastError = dmq::Clock::now();    // clears LINK_DEGRADED_HOLD after it comes back
        } else {
            printf("Gateway: link to the controller (M4) DOWN\n");
            Set(true);
        }
    }

    void OnDeliveryFailed(const dmq::xstring&, dmq::DelegateRemoteId id, uint16_t seq)
    {
        printf("Gateway: delivery to the controller failed (id=%u seq=%u)\n",
               static_cast<unsigned>(id), static_cast<unsigned>(seq));
        Error();
    }
    void OnSendDropped(size_t) { Error(); }
    void OnBacklog(const dmq::xstring&, size_t) { Error(); }

    void Error()
    {
        m_lastError = dmq::Clock::now();
        Set(true);
    }

    void OnCommand(const PumpCommandMsg& msg)
    {
        if (msg.command == PumpCommand::QUERY && m_active)
            Publish(true);
    }

    void OnTick()
    {
        if (m_active && m_linkUp && dmq::Clock::now() - m_lastError >= LINK_DEGRADED_HOLD)
            Set(false);
    }

    void Set(bool active)
    {
        if (m_active == active)
            return;
        m_active = active;
        printf("Gateway: alarm %s %s\n", ToString(AlarmCode::CONTROLLER_LINK_DEGRADED),
               active ? "RAISED" : "cleared");
        Publish(active);
    }

    void Publish(bool active)
    {
        dmq::databus::DataBus::Publish<AlarmMsg>(topics::ALARM,
            AlarmMsg(AlarmCode::CONTROLLER_LINK_DEGRADED, AlarmSeverity::WARNING, active));
    }

    bool m_active = false;
    bool m_linkUp = false;
    dmq::TimePoint m_lastError{};
    dmq::util::Timer m_tick;
    dmq::ScopedConnection m_stateConn, m_failConn, m_dropConn, m_capConn, m_pendingConn;
    dmq::ScopedConnection m_commandConn, m_tickConn;
};

/// The M4's console and fault record, at low priority: printing is a polled
/// UART write (about 87 us a character), so it must not hold up the links
void M4ConsoleTask(void*)
{
    for (uint32_t tick = 1; ; ++tick) {
        DrainM4Console();
        if (tick % 25 == 0)     // every 500 ms
            CheckM4Fault();
        vTaskDelay(pdMS_TO_TICKS(CONSOLE_POLL_MS));
    }
}

/// The M4's thread statistics (cm4/controller.cpp's ThreadMonitor), received
/// on h755::M4_THREAD_STATS_TOPIC, named "Controller" and published where the
/// NodeReporter forwards this node's own to dmq-thread. So dmq-thread shows
/// the controller's threads as their own node, next to this gateway's.
void OnM4ThreadStats(const dmq::util::ThreadStatsPacket& packet)
{
    dmq::util::ThreadStatsPacket named = packet;
    named.cpu_name = "Controller";
    dmq::databus::DataBus::Publish(dmq::databus::NodeReporter::THREAD_STATS_TOPIC, named);
}

void OnToolDropped(const char* tool, uint32_t total)
{
    if (total == 1 || total % 100 == 0)
        printf("%s: %lu messages dropped (queue full or send failed)\n", tool, static_cast<unsigned long>(total));
}
void OnSpyDropped(uint32_t total) { OnToolDropped("SpyReporter", total); }
void OnMonitorDropped(uint32_t total) { OnToolDropped("NodeReporter", total); }

/// Every DataBus message on this gateway (the relayed topics, both ways) to
/// dmq-spy, as sender "Gateway"; DMQ_LOG lines too
dmq::os::Thread* StartSpy()
{
    static dmq::transport::UdpTransport transport;
    static dmq::databus::SpyReporter spy;
    static dmq::ScopedConnection droppedConn;
    RegisterStringifiers();     // values as text in dmq-spy
    if (transport.Create(dmq::transport::UdpTransport::Type::PUB, PUMPTRON_GUI_ADDRESS, SPY_PORT) != 0) {
        printf("SpyReporter: could not open UDP to %s:%u, dmq-spy off\n", PUMPTRON_GUI_ADDRESS, SPY_PORT);
        return nullptr;
    }
    droppedConn = spy.OnDropped.Connect(dmq::MakeDelegate(&OnSpyDropped));
    spy.GetThread().SetThreadPriority(PRIORITY_DIAGNOSTICS);
    if (!spy.Start(transport, "Gateway", WATCHDOG_TIMEOUT))
        return nullptr;
    dmq::databus::SpyLogSink::Attach(spy, &dmq::log::StdioSink);
    printf("SpyReporter: DataBus traffic to dmq-spy at %s:%u\n", PUMPTRON_GUI_ADDRESS, SPY_PORT);
    return &spy.GetThread();
}

/// This node, the health of both links and the threads, to dmq-monitor and
/// dmq-thread
void StartMonitor(GuiLink& guiLink, ShmLink& shmLink, dmq::os::Thread& serviceThread,
                  dmq::os::Thread* spyThread)
{
    static dmq::transport::UdpTransport transport;
    static dmq::databus::NodeReporter reporter;
    static dmq::ScopedConnection droppedConn;
    if (transport.Create(dmq::transport::UdpTransport::Type::PUB, MONITOR_GROUP, MONITOR_PORT) != 0) {
        printf("NodeReporter: could not open UDP to %s:%u, dmq-monitor off\n", MONITOR_GROUP, MONITOR_PORT);
        return;
    }
    droppedConn = reporter.OnDropped.Connect(dmq::MakeDelegate(&OnMonitorDropped));
    reporter.Watch(guiLink);     // to the GUI: ACK timeouts, failures, backlogs
    reporter.Watch(shmLink);     // to the controller on the M4: the same
    reporter.GetThread().SetThreadPriority(PRIORITY_DIAGNOSTICS);
    char address[16];
    NetGetAddress(address, sizeof address);
    if (!reporter.Start(transport, "Gateway", address, "nucleo-h755",
                        dmq::NODE_REPORTER_HEARTBEAT, WATCHDOG_TIMEOUT))
        return;

    dmq::util::ThreadMonitor::Register(guiLink.GetThread());
    dmq::util::ThreadMonitor::Register(&shmLink.GetSendThread());
    dmq::util::ThreadMonitor::Register(&serviceThread);
    dmq::util::ThreadMonitor::Register(&reporter.GetThread());
    if (spyThread)
        dmq::util::ThreadMonitor::Register(spyThread);
    dmq::util::ThreadMonitor::Enable();

    // The controller's threads, from the M4
    static dmq::ScopedConnection m4StatsConn;
    m4StatsConn = dmq::databus::DataBus::Subscribe<dmq::util::ThreadStatsPacket>(
        h755::M4_THREAD_STATS_TOPIC, dmq::MakeDelegate(&OnM4ThreadStats));
    printf("NodeReporter: to dmq-monitor and dmq-thread at %s:%u (with the M4's threads)\n",
           MONITOR_GROUP, MONITOR_PORT);
}

void SysTimerCallback(TimerHandle_t)
{
    dmq::util::Timer::ProcessTimers();
}

/// The GUI link's state (NetworkNode::SetHeartbeat()): Ethernet cable,
/// GUI process or the PC's network. Runs on the link's thread.
void OnGuiLinkState(const dmq::xstring& peer, bool up)
{
    printf("Gateway: link to %s %s\n", peer.c_str(), up ? "UP" : "DOWN (no heartbeat ACK)");
}

void StartupTask(void*)
{
    // The cycle counter: lwIP's random numbers (DHCP) are seeded from it
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->LAR = 0xC5ACCE55;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;

    // The link to the M4 first: the controller starts without waiting for the
    // network. Side A initializes the shared block; the M4 attaches to it.
    static ShmLink shmLink;
    s_shmLink = &shmLink;
    s_signal.Start();
    if (shmLink.GetTransport().Create(h755::GetShared().block, h755::ShmTransport::Side::A, &s_signal) != 0)
        BoardHalt("can't open the shared-memory link (side A)", nullptr, 0);
    ConfigureGuiLink(shmLink, dmq::databus::Delivery::RELAY);
    // The M4's thread statistics: for this node only (StartMonitor())
    static dmq::util::ThreadStatsPacketSerializer m4StatsSer;
    shmLink.Receive<dmq::util::ThreadStatsPacket>(h755::M4_THREAD_STATS_TOPIC,
                                                  h755::RID_M4_THREAD_STATS, m4StatsSer);
    shmLink.GetSendThread().SetThreadPriority(PRIORITY_LINK);
    // The link's own heartbeat: the M4 stopped or hung -> down (ControllerLinkAlarm)
    shmLink.SetHeartbeat(HEARTBEAT_PERIOD, HEARTBEAT_TIMEOUT);
    // Its failures and its state -> CONTROLLER_LINK_DEGRADED to the GUI, on
    // the service thread (low traffic: a GetStatus forward at a time)
    static dmq::os::Thread serviceThread("Services");
    if (!serviceThread.CreateThread(WATCHDOG_TIMEOUT))
        BoardHalt("can't create the service thread", nullptr, 0);
    static ControllerLinkAlarm controllerLinkAlarm;
    controllerLinkAlarm.Start(shmLink, serviceThread);
    if (!shmLink.Start("Controller", ShmLink::RecvMode::EXTERNAL_POLL, WATCHDOG_TIMEOUT))
        BoardHalt("can't start the shared-memory link", nullptr, 0);
    BaseType_t created = xTaskCreate(ShmRxTask, "ShmRx", LINK_RX_STACK_WORDS, nullptr, PRIORITY_LINK, nullptr);
    configASSERT(created == pdPASS);
    created = xTaskCreate(M4ConsoleTask, "M4Console", CONSOLE_STACK_WORDS, nullptr, PRIORITY_DIAGNOSTICS, nullptr);
    configASSERT(created == pdPASS);

    char address[16];
    const bool gotAddress = NetStart(DHCP_TIMEOUT_MS);
    NetGetAddress(address, sizeof address);
    if (gotAddress)
        printf("Ethernet: address %s (DHCP)\n", address);
    else
        printf("Ethernet: no DHCP address within %lu s; still trying\n",
               static_cast<unsigned long>(DHCP_TIMEOUT_MS / 1000));

    dmq::os::Thread* spyThread = StartSpy();

    // The link to the GUI
    static GuiLink guiLink;
    ConfigureControllerLink(guiLink, dmq::databus::Delivery::RELAY);
    guiLink.Services().Serve<StatusRequestMsg, PumpStatusMsg>(RID_GET_STATUS,
        dmq::MakeDelegate(&ForwardGetStatus), &serviceThread);
    guiLink.SetHeartbeat(HEARTBEAT_PERIOD, HEARTBEAT_TIMEOUT);
    static dmq::ScopedConnection guiStateConn =
        guiLink.OnPeerStateChanged.Connect(dmq::MakeDelegate(&OnGuiLinkState));
    if (!guiLink.Start("Gateway", CONTROLLER_UDP_PORT))
        BoardHalt("can't open the GUI link's UDP port", nullptr, 0);
    if (!guiLink.AddPeer("GUI", PUMPTRON_GUI_ADDRESS, GUI_UDP_PORT))
        BoardHalt("invalid GUI peer address", PUMPTRON_GUI_ADDRESS, GUI_UDP_PORT);

    StartMonitor(guiLink, shmLink, serviceThread, spyThread);

    NetGetAddress(address, sizeof address);
    printf("Pumptron gateway (NUCLEO-H755ZI-Q) at %s, UDP %u; GUI at %s:%u\n",
           address, CONTROLLER_UDP_PORT, PUMPTRON_GUI_ADDRESS, GUI_UDP_PORT);
    printf("On the PC: pumptron_gui --udp %s\n", address);

    // The thread watchdog, above the application's threads and quick: the
    // M4's console prints from its own low-priority task. (Timer::
    // ProcessTimers() runs in the FreeRTOS timer task, main(), so the timers
    // ran during the wait for DHCP too.)
    vTaskPrioritySet(nullptr, PRIORITY_LINK + 1);
    // Started last, after the wait for DHCP: from here on, if this loop stops
    // (hung, starved, or the core halted in BoardHalt()), IWDG1 resets the chip
    h755::IwdgStart(IWDG1);
    for (;;) {
        dmq::os::Thread::WatchdogCheckAll();
        h755::IwdgRefresh(IWDG1);
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

} // namespace

// HSEM doorbell interrupt forwarding (CM7 uses HSEM1_IRQHandler)
extern "C" void HAL_HSEM_FreeCallback(uint32_t SemMask) { s_signal.OnFreeFromIsr(SemMask); }
extern "C" void HSEM1_IRQHandler(void) { HAL_HSEM_IRQHandler(); }

// DelegateMQ's fault entry points (DMQ_CUSTOM_FAULT_HANDLER)
namespace dmq::util {
DMQ_NORETURN void FaultHandler(const char* file, unsigned short line) { BoardHalt("DelegateMQ fault", file, line); }
void InstallCrashHandlers() {}
}
extern "C" DMQ_NORETURN void FaultHandler(const char* file, unsigned short line) { BoardHalt("DelegateMQ fault", file, line); }
extern "C" DMQ_NORETURN void WatchdogHandler(const char* threadName) { BoardHalt("thread watchdog expired", threadName, 0); }
extern "C" void InstallCrashHandlers() {}

/// Before the M4 is released: no stale link, console or fault record from the
/// last run, as SRAM4 keeps its contents over a reset, and the temperature
/// sensor's calibration, which the M4 can't read itself. The M4 attaches once
/// side A's Create() initializes the block.
/// The M4's fault record from before the reset (SRAM4 keeps it), if any:
/// SharedPrepare() saves it before clearing, main() prints it
static h755::M4Fault s_lastM4Fault;

static void SharedPrepare()
{
    h755::Shared& shared = h755::GetShared();
    s_lastM4Fault.magic = 0;
    if (shared.m4Fault.magic == h755::M4Fault::FAULT_MAGIC) {
        s_lastM4Fault.line = shared.m4Fault.line;
        memcpy(s_lastM4Fault.file, shared.m4Fault.file, sizeof s_lastM4Fault.file);
        s_lastM4Fault.file[sizeof s_lastM4Fault.file - 1] = '\0';
        s_lastM4Fault.magic = h755::M4Fault::FAULT_MAGIC;
    }
    shared.block.magic.store(0, std::memory_order_relaxed);
    shared.console.head.store(0, std::memory_order_relaxed);
    shared.console.tail.store(0, std::memory_order_relaxed);
    shared.console.dropped.store(0, std::memory_order_relaxed);
    shared.m4Fault.magic = 0;
    // The temperature sensor's calibration, for the M4's H755Board
    shared.tempCal.cal1 = *TEMPSENSOR_CAL1_ADDR;
    shared.tempCal.cal2 = *TEMPSENSOR_CAL2_ADDR;
    shared.tempCal.cal1TempC = TEMPSENSOR_CAL1_TEMP;
    shared.tempCal.cal2TempC = TEMPSENSOR_CAL2_TEMP;
    shared.tempCal.valid = 1;
    __DSB();    // the clears reach SRAM4 before the HSEM release wakes the M4
}

static void OnGatewayDmqError(const dmq::ErrorEvent& e)
{
    if (e.source == dmq::ErrorSource::TIMER &&
        e.code == static_cast<int>(dmq::TimerError::FELL_BEHIND) &&
        e.aux != 1 && (e.aux % 100) != 0)
        return;

    // With the Ethernet cable out every send fails: telemetry and heartbeats
    // (REMOTE), dmq-spy and dmq-monitor (REPORTER, aux = their drop count).
    // The link state reports the outage; print the first and every 100th.
    static uint32_t s_remoteErrors = 0;   // several threads: a lost count only shifts which line prints
    if (e.source == dmq::ErrorSource::REMOTE) {
        if (++s_remoteErrors != 1 && (s_remoteErrors % 100) != 0)
            return;
        DMQ_LOG_ERR("DmqErr", "REMOTE code=%d id=%u (%lu so far)", e.code,
                    static_cast<unsigned>(e.id), static_cast<unsigned long>(s_remoteErrors));
        return;
    }
    if (e.source == dmq::ErrorSource::REPORTER && e.aux != 1 && (e.aux % 100) != 0)
        return;

    DMQ_LOG_ERR("DmqErr", "%s code=%d aux=%d id=%u seq=%u name=%s",
                dmq::ErrorSourceName(e.source), e.code, e.aux,
                static_cast<unsigned>(e.id), static_cast<unsigned>(e.seq),
                e.name ? e.name : "");
}

int main()
{
    SystemSetup();
    SharedPrepare();
    SystemReleaseCm4();
    Logger_Init();
    dmq::SetLogHandler(&dmq::log::StdioSink);
    dmq::SetErrorHandler(&OnGatewayDmqError);
    printf("\nPumptron (NUCLEO-H755ZI-Q): gateway on the Cortex-M7, controller on the Cortex-M4\n");
    if (__HAL_RCC_GET_FLAG(RCC_FLAG_IWDG1RST))
        printf("Gateway: WARNING - restarted by the M7's hardware watchdog (IWDG1)\n");
    if (__HAL_RCC_GET_FLAG(RCC_FLAG_IWDG2RST))
        printf("Gateway: WARNING - restarted by the M4's hardware watchdog (IWDG2)\n");
    __HAL_RCC_CLEAR_RESET_FLAGS();
    if (s_lastM4Fault.magic == h755::M4Fault::FAULT_MAGIC)
        printf("Gateway: the M4 faulted before the reset: %s line %lu\n", s_lastM4Fault.file,
               static_cast<unsigned long>(s_lastM4Fault.line));

    TimerHandle_t sysTimer = xTimerCreate("SysTimer",
        pdMS_TO_TICKS(std::chrono::duration_cast<std::chrono::milliseconds>(TIMER_TICK_PERIOD).count()),
        pdTRUE, nullptr, SysTimerCallback);
    configASSERT(sysTimer && xTimerStart(sysTimer, 0) == pdPASS);

    BaseType_t created = xTaskCreate(StartupTask, "Startup", STARTUP_STACK_WORDS, nullptr,
                                     configMAX_PRIORITIES - 1, nullptr);
    configASSERT(created == pdPASS);
    vTaskStartScheduler();
    BoardHalt("vTaskStartScheduler() returned", nullptr, 0);
}
