/// @file main.cpp
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// DataBus in a bare-metal super loop: no RTOS, no threads (DMQ_THREAD_NONE),
/// no transport. The firmware's modules talk only through DataBus topics, so
/// none of them knows about the others:
///
///   Sensor     --"sensor/temp"-->  Controller  --"fan/cmd"-->  Fan
///                      \
///                       +--------> Display (joins late, rate-limited)
///
/// The super loop calls each module when its time comes (the 1 ms timer
/// interrupt drives dmq::Clock, see ../qemu/bsp.h); every Publish() runs the
/// subscribers right there, in the loop, before it returns. Local only: a
/// remote topic would need a transport and ProcessIncoming() in the loop.
///
/// Checks, then prints ALL TESTS PASSED and exits 0 (QEMU's exit status):
/// - every temperature reaches the controller, in order;
/// - the fan turns on and off once each, with hysteresis;
/// - the display, subscribed late, gets the last temperature at once
///   (QoS lastValueCache), then at most one update per 500 ms (minSeparation);
/// - after the display unsubscribes, it gets nothing more.

#include "delegate-mq/DelegateMQ.h"
#include "bsp.h"
#include <chrono>
#include <cstdio>

#if !defined(DMQ_DATABUS) || !defined(DMQ_THREAD_NONE)
    #error "This sample is DataBus (DMQ_DATABUS) on bare metal (DMQ_THREAD_NONE)"
#endif

using namespace dmq;
using namespace dmq::databus;
using namespace std::chrono_literals;

// Millisecond counter read by dmq::os::BareMetalClock, incremented by the
// target's timer interrupt (bsp.h)
volatile uint64_t g_ticks = 0;

extern "C" DMQ_NORETURN void FaultHandler(const char* file, unsigned short line)
{
    printf("FAULT: %s line %u\n", file, static_cast<unsigned int>(line));
    BspExit(2);
}

extern "C" DMQ_NORETURN void WatchdogHandler(const char* threadName)
{
    printf("WATCHDOG EXPIRED: %s\n", threadName);
    BspExit(2);
}

namespace dmq::util {
    DMQ_NORETURN void FaultHandler(const char* file, unsigned short line) { ::FaultHandler(file, line); }
}

static int g_failures = 0;
static void Check(bool ok, const char* what)
{
    printf("  %s: %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) g_failures++;
}

// --------------------------------------------------------------------------
// Messages and topics
// --------------------------------------------------------------------------
struct TempMsg { int deciC; };          // 0.1 degree units: no floating point needed
struct FanCmd { bool on; };

static const char* const TOPIC_TEMP = "sensor/temp";
static const char* const TOPIC_FAN = "fan/cmd";

// --------------------------------------------------------------------------
// Modules: each knows only its topics
// --------------------------------------------------------------------------

/// Samples the (simulated) temperature: up from 20.0 to 40.0 C, then back down
class Sensor {
public:
    void Sample() {
        m_deciC += m_rising ? 10 : -10;
        if (m_deciC >= 400) m_rising = false;
        DataBus::Publish<TempMsg>(TOPIC_TEMP, TempMsg{ m_deciC });
        m_count++;
    }
    int Count() const { return m_count; }
    int LastDeciC() const { return m_deciC; }
private:
    int m_deciC = 200;
    bool m_rising = true;
    int m_count = 0;
};

/// Fan on above 30.0 C, off below 25.0 C (hysteresis): publishes only changes
class Controller {
public:
    Controller() {
        // lastValueCache: keep the topic's newest value for subscribers that
        // join later (the display)
        QoS qos;
        qos.lastValueCache = true;
        m_conn = DataBus::Subscribe<TempMsg>(TOPIC_TEMP, MakeDelegate(this, &Controller::OnTemp), nullptr, qos);
    }
    int Received() const { return m_received; }
    bool InOrder() const { return m_inOrder; }
private:
    void OnTemp(const TempMsg& t) {
        // Each sample is 1.0 C from the one before: a skipped or repeated
        // delivery would show
        if (m_received > 0 && (t.deciC - m_last != 10 && t.deciC - m_last != -10))
            m_inOrder = false;
        m_last = t.deciC;
        m_received++;
        if (!m_fanOn && t.deciC > 300) {
            m_fanOn = true;
            DataBus::Publish<FanCmd>(TOPIC_FAN, FanCmd{ true });
        } else if (m_fanOn && t.deciC < 250) {
            m_fanOn = false;
            DataBus::Publish<FanCmd>(TOPIC_FAN, FanCmd{ false });
        }
    }
    ScopedConnection m_conn;
    bool m_fanOn = false;
    int m_last = 0;
    int m_received = 0;
    bool m_inOrder = true;
};

/// Drives the fan output (here: counts what it was told)
class Fan {
public:
    Fan() { m_conn = DataBus::Subscribe<FanCmd>(TOPIC_FAN, MakeDelegate(this, &Fan::OnCmd)); }
    int OnCount() const { return m_on; }
    int OffCount() const { return m_off; }
    bool IsOn() const { return m_state; }
private:
    void OnCmd(const FanCmd& c) {
        m_state = c.on;
        (c.on ? m_on : m_off)++;
        printf("  [Fan] %s\n", c.on ? "ON" : "OFF");
    }
    ScopedConnection m_conn;
    bool m_state = false;
    int m_on = 0;
    int m_off = 0;
};

/// A slow display, started late: the newest temperature at once, then at most
/// one update per 500 ms
class Display {
public:
    void Start() {
        QoS qos;
        qos.lastValueCache = true;
        qos.minSeparation = 500ms;
        m_conn = DataBus::Subscribe<TempMsg>(TOPIC_TEMP, MakeDelegate(this, &Display::OnTemp), nullptr, qos);
    }
    void Stop() { m_conn.Disconnect(); }
    int Updates() const { return m_updates; }
    int FirstDeciC() const { return m_first; }
private:
    void OnTemp(const TempMsg& t) {
        if (m_updates == 0) m_first = t.deciC;
        m_updates++;
        printf("  [Display] %d.%d C\n", t.deciC / 10, t.deciC % 10);
    }
    ScopedConnection m_conn;
    int m_updates = 0;
    int m_first = -1;
};

int main()
{
    setvbuf(stdout, NULL, _IONBF, 0);
    BspStartTick();

    printf("\n=========================================\n");
    printf("   DATABUS IN A BARE-METAL SUPER LOOP    \n");
    printf("   %s\n", BspName());
    printf("=========================================\n");

    Sensor sensor;
    Controller controller;
    Fan fan;
    Display display;

    // The super loop: sample every 100 ms for 4 s; the display starts at 1 s
    const auto start = Clock::now();
    auto nextSample = start;
    bool displayStarted = false;
    int tempAtDisplayStart = 0;
    for (;;) {
        const auto now = Clock::now();
        if (now - start >= 4000ms)
            break;
        if (!displayStarted && now - start >= 1000ms) {
            tempAtDisplayStart = sensor.LastDeciC();            // the last sample published
            display.Start();
            displayStarted = true;
        }
        if (now >= nextSample) {
            sensor.Sample();
            nextSample += 100ms;
        }
        // ... the rest of the firmware's loop work goes here
    }

    printf("\n[Results]\n");
    Check(sensor.Count() >= 38 && controller.Received() == sensor.Count(), "every sample reached the controller");
    Check(controller.InOrder(), "in order, none skipped or repeated");
    Check(fan.OnCount() == 1 && fan.OffCount() == 1 && !fan.IsOn(), "fan on once above 30 C, off once below 25 C");
    Check(display.FirstDeciC() == tempAtDisplayStart, "late display got the last value at once (lastValueCache)");
    // 3 s at most one per 500 ms: the cached value, then about 6
    Check(display.Updates() >= 5 && display.Updates() <= 8, "display rate-limited to one per 500 ms (minSeparation)");

    const int before = display.Updates();
    display.Stop();
    sensor.Sample();
    Check(display.Updates() == before && controller.Received() == sensor.Count(),
          "after the display unsubscribed, only the controller got the sample");

    if (g_failures == 0) {
        printf("\n=========================================\n");
        printf("           ALL TESTS PASSED              \n");
        printf("=========================================\n");
    } else {
        printf("\n%d check(s) FAILED\n", g_failures);
    }
    BspExit(g_failures == 0 ? 0 : 1);
}
