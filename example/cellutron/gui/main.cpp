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
#include <atomic>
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

// Cleared at shutdown: a handler that never returns would block ExitThread().
static std::atomic<bool> s_watchdogRunning{true};

static void OnWatchdog() {
    while (s_watchdogRunning.load()) {
        dmq::os::Thread::WatchdogCheckAll();
        dmq::os::Thread::Sleep(std::chrono::milliseconds(100));
    }
}

int main() {
    ::InstallCrashHandlers();
    dmq::SetErrorHandler(&OnDmqError);
    static dmq::util::NetworkContext networkContext;
    std::cout << "Cellutron GUI Processor starting..." << std::endl;

    // 1. Subscribers first, so nothing that arrives once the network starts
    //    finds no subscriber
    cellutron::gui::UI::GetInstance().Initialize();
    dmq::ScopedConnection unhandledConn = dmq::databus::DataBus::SubscribeUnhandled(dmq::MakeDelegate(&OnUnhandledTopic));

    // 2. The system, the network and the other subsystems
    cellutron::System::GetInstance().Initialize();

    // 3. Watchdog thread
    dmq::os::Thread watchdogThread{"Watchdog", 0, dmq::os::FullPolicy::FAULT, dmq::DEFAULT_DISPATCH_TIMEOUT, "GUI"};
    if (watchdogThread.CreateThread())
        (void)dmq::MakeDelegate(&OnWatchdog, watchdogThread).AsyncInvoke();
    else
        DMQ_LOG_ERR("GUI", "failed to create the Watchdog thread");

    // 4. The User Interface (blocks until the operator quits)
    cellutron::gui::UI::GetInstance().Run();

    // 5. Shutdown: the watchdog, then the system (network first, UI last)
    s_watchdogRunning = false;
    watchdogThread.ExitThread();
    cellutron::System::GetInstance().Shutdown();
    unhandledConn.Disconnect();
    dmq::SetErrorHandler(nullptr);

    return 0;
}
