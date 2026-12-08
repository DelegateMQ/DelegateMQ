/**
 * @file gui/main.cpp
 * @brief GUI CPU — Human Machine Interface & Data Logger
 * 
 * This node provides the operator interface for the Cellutron system. 
 * It runs on a standard desktop OS (Windows/Linux) and handles:
 * 1. User commands (Start/Abort) via FTXUI terminal interface.
 * 2. Real-time visualization of instrument telemetry (RPM, Pump Speed).
 * 3. System-wide audit logging to 'logs.txt'.
 * 4. Active alarm monitoring and visualization.
 */

#include "system/System.h"
#include "ui/UI.h"
#include "delegate-mq/extras/util/NetworkConnect.h"
#include "delegate-mq/DelegateMQ.h"
#include <iostream>

using namespace cellutron;

static void OnUnhandledTopic(const dmq::xstring& topic) {
    DMQ_LOG_WRN("GUI", "unhandled topic: %s", topic.c_str());
}

static void OnDmqError(const dmq::ErrorEvent& e) {
    if (e.source == dmq::ErrorSource::TIMER &&
        e.code == static_cast<int>(dmq::TimerError::FELL_BEHIND) &&
        e.aux != 1 && (e.aux % 100) != 0)
        return;

    DMQ_LOG_ERR("DmqErr", "[GUI] %s code=%d aux=%d id=%u seq=%u name=%s",
                dmq::ErrorSourceName(e.source), e.code, e.aux,
                static_cast<unsigned>(e.id), static_cast<unsigned>(e.seq),
                e.name ? e.name : "");
}

static void OnTick() {
    while (true) {
        cellutron::System::GetInstance().Tick(50);
        dmq::os::Thread::Sleep(std::chrono::milliseconds(50));
    }
}

static void OnWatchdog() {
    while (true) {
        dmq::os::Thread::WatchdogCheckAll();
        dmq::os::Thread::Sleep(std::chrono::milliseconds(100));
    }
}

int main() {
    ::InstallCrashHandlers();
    dmq::SetErrorHandler(&OnDmqError);
    static dmq::util::NetworkContext networkContext;
    std::cout << "Cellutron GUI Processor starting..." << std::endl;

    cellutron::System::GetInstance().Initialize();

    // Catch unhandled topics (sent but no subscribers)
    static auto unhandledConn = dmq::databus::DataBus::SubscribeUnhandled(dmq::MakeDelegate(&OnUnhandledTopic));

    // Start a background thread to tick the system (heartbeat warmup, etc.)
    // since UI::Start() is a blocking call.
    static dmq::os::Thread tickThread{"TickThread"};
    tickThread.CreateThread();

    dmq::MakeDelegate(&OnTick, tickThread).AsyncInvoke();

    // Start a watchdog thread
    static dmq::os::Thread watchdogThread{"Watchdog", 0, dmq::os::FullPolicy::FAULT, dmq::DEFAULT_DISPATCH_TIMEOUT, "GUI"};
    watchdogThread.CreateThread();

    dmq::MakeDelegate(&OnWatchdog, watchdogThread).AsyncInvoke();

    // 4. Start the User Interface (blocks until UI exit)
    cellutron::gui::UI::GetInstance().Start();

    cellutron::System::GetInstance().Shutdown();
    dmq::SetErrorHandler(nullptr);

    return 0;
}
