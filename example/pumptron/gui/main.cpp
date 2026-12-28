/**
 * @file gui/main.cpp
 * @brief Pumptron operator console (Windows/Linux, FTXUI).
 *
 * Usage:
 *   pumptron_gui --serial <port> [--baud <rate>]   Real STM32F4 Discovery over RS-232
 *   pumptron_gui --udp                             FreeRTOS simulator on localhost
 *   pumptron_gui --udp <address>                   ESP32-S3 (Wi-Fi) or NUCLEO-H755 (Ethernet)
 *   Add --selftest to run a headless end-to-end check instead of the UI.
 *   Add --monitor to report this node, its link health and its threads to
 *   dmq-monitor and dmq-thread (multicast 239.1.1.1:9998).
 *   Add --spy to mirror all DataBus traffic, including messages received over
 *   the link, to dmq-spy (see PUMPTRON.md, "Monitoring with dmq-spy").
 *   Add --mqtt <broker-uri> to publish pump status/telemetry/alarms to MQTT, and
 *   --mqtt-control to also accept pump commands from MQTT (see PUMPTRON.md,
 *   "MQTT Gateway").
 */

#include "delegate-mq/DelegateMQ.h"
#include "delegate-mq/extras/util/NetworkConnect.h"
#include "system/System.h"
#include "ui/UI.h"
#include "selftest/SelfTest.h"
#include "util/Constants.h"
#include "SpyBridge.h"
#include "delegate-mq/extras/databus/SpyLogSink.h"
#include "delegate-mq/extras/util/LogSinks.h"
#include "delegate-mq/extras/util/ThreadMonitor.h"
#include "NodeBridge.h"
#if defined(PUMPTRON_HAVE_MQTT)
#include "system/MqttGateway.h"
#include "JsonTopics.h"
#endif
#if defined(PUMPTRON_HAVE_SERIAL)
#include "libserialport.h"
#endif
#if defined(_WIN32)
#include <windows.h>
#include <timeapi.h>
#endif
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

using namespace pumptron;

/// dmq-spy's default listen port.
static constexpr int SPY_DEFAULT_PORT = 9999;

/// Where dmq-monitor and dmq-thread listen (both on one port, so multicast).
static constexpr const char* MONITOR_GROUP = "239.1.1.1";
static constexpr uint16_t MONITOR_PORT = 9998;

struct SpyOptions {
    bool enabled = false;
    std::string host = "127.0.0.1";
    int port = SPY_DEFAULT_PORT;
};

struct MqttOptions {
    std::string brokerUri;          ///< Empty: MQTT gateway off
    std::string topicPrefix = "pumptron";
    bool allowControl = false;
};

static void PrintUsage(const char* exe)
{
    printf("Pumptron operator console\n\n");
    printf("Usage:\n");
    printf("  %s --serial <port> [--baud <rate>]   STM32F4 Discovery over RS-232 (default %d baud)\n", exe, SERIAL_BAUD);
    printf("  %s --udp                             FreeRTOS simulator (pumptron_controller) on localhost\n", exe);
    printf("  %s --udp <address>                   ESP32-S3 (Wi-Fi) or NUCLEO-H755 (Ethernet) controller\n", exe);
    printf("  Add --selftest to run a headless end-to-end check of the controller instead of the UI.\n");
    printf("  Add --spy [--spy-address <host:port>] to mirror DataBus traffic to dmq-spy (default 127.0.0.1:%d).\n",
           SPY_DEFAULT_PORT);
    printf("  Add --monitor to report to dmq-monitor and dmq-thread (multicast %s:%u).\n", MONITOR_GROUP,
           static_cast<unsigned>(MONITOR_PORT));
#if defined(PUMPTRON_HAVE_MQTT)
    printf("  Add --mqtt <broker-uri> [--mqtt-prefix <name>] [--mqtt-control] to publish pump data to MQTT\n");
    printf("    (e.g. tcp://127.0.0.1:1883, prefix \"pumptron\"); --mqtt-control also accepts pump commands.\n\n");
#else
    printf("  (Built without Paho MQTT: --mqtt is unavailable.)\n\n");
#endif

#if defined(PUMPTRON_HAVE_SERIAL)
    printf("Serial ports found:\n");
    sp_port** ports = nullptr;
    if (sp_list_ports(&ports) == SP_OK && ports && ports[0]) {
        for (int i = 0; ports[i]; ++i) {
            const char* desc = sp_get_port_description(ports[i]);
            printf("  %-12s %s\n", sp_get_port_name(ports[i]), desc ? desc : "");
        }
    } else {
        printf("  (none)\n");
    }
    if (ports) sp_free_port_list(ports);
#else
    printf("(Built without libserialport: --serial is unavailable.)\n");
#endif
}

static bool ParseSpyAddress(const std::string& addr, SpyOptions& spy)
{
    auto colon = addr.rfind(':');
    spy.host = addr.substr(0, colon);
    if (colon != std::string::npos)
        spy.port = atoi(addr.c_str() + colon + 1);
    return !spy.host.empty() && spy.port > 0 && spy.port <= 65535;
}

static bool ParseArgs(int argc, char* argv[], System::Options& options, bool& selfTest, SpyOptions& spy,
                      bool& monitor, MqttOptions& mqtt)
{
    bool haveLink = false;
    options.baud = SERIAL_BAUD;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--serial") && i + 1 < argc) {
            options.link = System::LinkType::SERIAL;
            options.serialPort = argv[++i];
            haveLink = true;
        } else if (!strcmp(argv[i], "--baud") && i + 1 < argc) {
            options.baud = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--selftest")) {
            selfTest = true;
        } else if (!strcmp(argv[i], "--spy")) {
            spy.enabled = true;
        } else if (!strcmp(argv[i], "--spy-address") && i + 1 < argc) {
            spy.enabled = true;
            if (!ParseSpyAddress(argv[++i], spy))
                return false;
        } else if (!strcmp(argv[i], "--monitor")) {
            monitor = true;
        } else if (!strcmp(argv[i], "--mqtt") && i + 1 < argc) {
            mqtt.brokerUri = argv[++i];
        } else if (!strcmp(argv[i], "--mqtt-prefix") && i + 1 < argc) {
            mqtt.topicPrefix = argv[++i];
        } else if (!strcmp(argv[i], "--mqtt-control")) {
            mqtt.allowControl = true;
        } else if (!strcmp(argv[i], "--udp")) {
            options.link = System::LinkType::UDP;
            // Optional controller address (the ESP32-S3); default localhost (the simulator)
            if (i + 1 < argc && strncmp(argv[i + 1], "--", 2) != 0)
                options.udpHost = argv[++i];
            haveLink = true;
        } else {
            return false;
        }
    }
    return haveLink;
}

/// Cleared at shutdown, so OnWatchdog() returns and its thread can exit
static std::atomic<bool> s_watchdogRunning{true};

static void OnWatchdog()
{
    // Checks every watchdog-enabled dmq thread until shutdown
    while (s_watchdogRunning) {
        dmq::os::Thread::WatchdogCheckAll();
        dmq::os::Thread::Sleep(std::chrono::milliseconds(500));
    }
}

/// Stop sending to dmq-spy: log lines first (SpyBridge::Stop() destroys the
/// reporter they go to), then the bridge
static void StopSpy()
{
    dmq::databus::SpyLogSink::Detach();
    SpyBridge::Stop();
}

/// Stop dmq-monitor and dmq-thread reporting (--monitor)
static void StopMonitor()
{
    dmq::util::ThreadMonitor::Disable();
    NodeBridge::Stop();
}

int main(int argc, char* argv[])
{
    System::Options options;
    bool selfTest = false;
    SpyOptions spy;
    MqttOptions mqtt;
    bool monitor = false;
    if (!ParseArgs(argc, argv, options, selfTest, spy, monitor, mqtt)) {
        PrintUsage(argv[0]);
        return 1;
    }
#if !defined(PUMPTRON_HAVE_MQTT)
    if (!mqtt.brokerUri.empty()) {
        fprintf(stderr, "Pumptron GUI: this build has no MQTT support (Paho MQTT C not found at configure time)\n");
        return 1;
    }
#endif

    ::InstallCrashHandlers();
    static dmq::util::NetworkContext networkContext;
#if defined(_WIN32)
    // 1 ms sleeps: System's timer thread runs Timer::ProcessTimers() every
    // 10 ms, which Windows' default ~15.6 ms granularity makes miss whole
    // periods of the link's 10 ms timers (TIMER FELL_BEHIND)
    timeBeginPeriod(1);
#endif

    // Before the link starts, so the first messages are already labeled for
    // the Bus Monitor pane and dmq-spy.
    gui::RegisterStringifiers();

    // SpyBridge sends everything on this node's DataBus to dmq-spy over UDP --
    // including every message received from the controller, which the link
    // re-publishes locally. Started before the full-screen UI, since it logs
    // a line to stdout.
    // DMQ_LOG_* lines (the link, the library): in the UI to its Events pane
    // while the screen runs, as the full-screen UI owns the console; in the
    // self-test to stdout. With --spy, to dmq-spy too, as "log/<level>/<tag>".
    const dmq::LogHandler logSink = selfTest ? &dmq::log::StdioSink : &gui::UI::LogSink;
    dmq::SetLogHandler(logSink);
    if (spy.enabled) {
        SpyBridge::Start(spy.host, static_cast<uint16_t>(spy.port), "GUI");
        if (auto* reporter = SpyBridge::GetReporter())
            dmq::databus::SpyLogSink::Attach(*reporter, logSink);
    }

    // Subscribe to controller topics before System::Initialize() opens the link,
    // so early packets from an already-running board never arrive unhandled.
    if (selfTest)
        gui::SubscribeSelfTest();
    else
        gui::UI::GetInstance().Subscribe();

    auto cleanupSubscribers = [selfTest] {
        if (selfTest)
            gui::UnsubscribeSelfTest();
        else
            gui::UI::GetInstance().Shutdown();
    };

    std::string error;
    if (!System::GetInstance().Initialize(options, error)) {
        fprintf(stderr, "Pumptron GUI: %s\n", error.c_str());
        if (spy.enabled)
            StopSpy();
        System::GetInstance().Shutdown();
        cleanupSubscribers();
        return 1;
    }

    // --monitor: this node, its link health and its threads to dmq-monitor and
    // dmq-thread, which share port 9998 on the multicast group
    if (monitor) {
        NodeBridge::StartMulticast("GUI", MONITOR_GROUP, MONITOR_PORT);
        System::GetInstance().StartNodeMonitor();
    }

#if defined(PUMPTRON_HAVE_MQTT)
    // After the link is up. The bridge re-publishes retained state on connect,
    // so a status received before the broker connection isn't lost.
    static dmq::ScopedConnection mqttEventConn;
    bool mqttStarted = false;
    if (!mqtt.brokerUri.empty()) {
        // In the UI, bridge events (connect, disconnect, rejected commands) go to
        // the Events pane; printing would corrupt the full-screen display. The
        // self-test leaves them on stderr.
        if (!selfTest) {
            mqttEventConn = JsonTopics::OnEvent().Connect(dmq::MakeDelegate([](const std::string& text) {
                System::GetInstance().OnEvent(text);    // already prefixed "MQTT: " by the bridge
            }));
        }
        std::string control = mqtt.allowControl
            ? ", accepting commands on " + mqtt.topicPrefix + "/pump/cmd/set" : std::string();
        printf("MQTT gateway: %s, topics under \"%s/\"%s\n", mqtt.brokerUri.c_str(), mqtt.topicPrefix.c_str(),
               control.c_str());
        MqttGatewayOptions gatewayOptions;
        gatewayOptions.brokerUri = mqtt.brokerUri;
        gatewayOptions.topicPrefix = mqtt.topicPrefix;
        gatewayOptions.allowControl = mqtt.allowControl;
        if (!StartMqttGateway(gatewayOptions)) {
            fprintf(stderr, "Pumptron GUI: could not start the MQTT gateway for %s\n", mqtt.brokerUri.c_str());
            mqttEventConn.Disconnect();
            if (spy.enabled)
                StopSpy();
            if (monitor)
                StopMonitor();
            System::GetInstance().Shutdown();
            cleanupSubscribers();
            return 1;
        }
        mqttStarted = true;
    }
#endif

    dmq::os::Thread watchdogThread{ "GUI_Watchdog" };
    if (watchdogThread.CreateThread())
        dmq::MakeDelegate(&OnWatchdog, watchdogThread).AsyncInvoke();
    else
        fprintf(stderr, "Pumptron GUI: could not create the watchdog thread, threads unwatched\n");

    int result = 0;
    if (selfTest) {
        result = gui::RunSelfTest();
    } else {
        // Blocks until the operator quits.
        gui::UI::GetInstance().Run(System::GetInstance().GetLinkDescription());
    }

    // The watchdog first, so it doesn't check threads as they stop
    s_watchdogRunning = false;
    watchdogThread.ExitThread();

#if defined(PUMPTRON_HAVE_MQTT)
    if (mqttStarted)
        StopMqttGateway();      // publishes <prefix>/online = false
    mqttEventConn.Disconnect();
#endif
    if (spy.enabled)
        StopSpy();
    if (monitor)
        StopMonitor();
    System::GetInstance().Shutdown();
    cleanupSubscribers();
    dmq::SetLogHandler(&dmq::log::StdioSink);
#if defined(_WIN32)
    timeEndPeriod(1);
#endif
    return result;
}
