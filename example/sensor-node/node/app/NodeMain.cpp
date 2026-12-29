#include "NodeMain.h"

#include <chrono>
#include <cstdio>
#include <memory>

using namespace dmq;
using namespace dmq::util;

namespace sensornode {

namespace {
    constexpr auto LOOP_PERIOD = std::chrono::milliseconds(1);
    constexpr auto WATCHDOG_PERIOD = std::chrono::milliseconds(100);
    constexpr auto SUMMARY_PERIOD = std::chrono::seconds(10);

    void PrintCounters(const char* prefix, const NodeCounters& c)
    {
        printf("%s%u stats windows, %u temperatures, %u touches published; %u commands (%u repeats dropped); "
               "dropped by NetThread %u, by ControlThread %u; network errors %u; not ACKed %u\n",
               prefix, static_cast<unsigned>(c.statsPublished), static_cast<unsigned>(c.temperaturesPublished),
               static_cast<unsigned>(c.touchesPublished), static_cast<unsigned>(c.commands),
               static_cast<unsigned>(c.duplicates), static_cast<unsigned>(c.netDropped),
               static_cast<unsigned>(c.controlDropped), static_cast<unsigned>(c.netErrors),
               static_cast<unsigned>(c.deliveryFailed));
    }
}

bool RunNode(Platform& platform, const NodeConfig& config, Duration runFor, const std::atomic<bool>* stop)
{
    // On the heap: its socket buffers would crowd a small RTOS main-task stack
    auto node = std::make_unique<SensorNode>(platform);
    node->Start(config);
    if (config.onStarted)
        config.onStarted(*node);

    // The platform's part of the timing: DelegateMQ timers, IsrDelegate posts
    // (the touch interrupt) and the thread watchdogs
    const TimePoint start = Timer::GetNow();
    TimePoint lastWatchdog = start;
    TimePoint lastSummary = start;
    for (;;) {
        Timer::ProcessTimers();
        IsrDelegates::ProcessAll();

        const TimePoint now = Timer::GetNow();
        if (now - lastWatchdog >= WATCHDOG_PERIOD) {
            os::Thread::WatchdogCheckAll();
            lastWatchdog = now;
        }
        if (now - lastSummary >= SUMMARY_PERIOD) {
            PrintCounters("Node: ", node->GetCounters());
            lastSummary = now;
        }
        if ((stop && stop->load()) || (runFor != Duration::zero() && now - start >= runFor))
            break;

        ThisThread::sleep_for(LOOP_PERIOD);
    }

    if (config.onStopping)
        config.onStopping(*node);
    node->Stop();

    // The node's own checks; the PC client checks the data and the commands.
    // A timed run (the test scripts) has a PC client, so it must have published;
    // a node stopped by Ctrl+C may never have had one. Data not ACKed is not a
    // failure: the PC client stops ACKing before the node stops publishing.
    const NodeCounters c = node->GetCounters();
    PrintCounters("Sensor node stopped: ", c);
    const bool published = c.statsPublished > 0 && c.temperaturesPublished > 0;
    const bool ok = (runFor == Duration::zero() || published)
        && c.netDropped == 0 && c.controlDropped == 0 && c.netErrors == 0;
    printf("%s\n", ok ? "NODE CHECKS PASSED" : "NODE CHECKS FAILED");
    return ok;
}

} // namespace sensornode
