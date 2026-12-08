#ifndef CODE_SIZE_HARNESS_H
#define CODE_SIZE_HARNESS_H

/// @file
/// @brief The test harness both versions share. Not counted.
///
/// RunSender() and RunReceiver() drive an App class with the same methods in
/// both versions (SenderApp, ReceiverApp) and check the results. With
/// CODE_SIZE_LOSS=1 in the environment, the transport drops the sender's
/// first data frame (the retry must deliver it) and the receiver's first ACK
/// (the sender retries a frame already delivered: the receiver must drop the
/// duplicate).

#include "Controller.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

enum class Role { SENDER, RECEIVER };

inline Role& CurrentRole()
{
    static Role role = Role::SENDER;
    return role;
}

inline bool LossOn()
{
    static const bool on = [] {
        const char* v = std::getenv("CODE_SIZE_LOSS");
        return v != nullptr && v[0] == '1';
    }();
    return on;
}

inline std::atomic<bool>& LossDone()
{
    static std::atomic<bool> done{ false };
    return done;
}

inline void ReportLoss(bool isAck)
{
    printf("[test] dropped the first %s frame\n", isAck ? "ACK" : "data");
    fflush(stdout);
}

/// Called by each version's transport before it sends a frame. The sender
/// loses its first data frame, the receiver its first ACK.
inline bool ShouldDrop(bool isAck)
{
    if (!LossOn())
        return false;
    const bool target = (CurrentRole() == Role::SENDER) ? !isAck : isAck;
    bool expected = false;
    if (!target || !LossDone().compare_exchange_strong(expected, true))
        return false;
    ReportLoss(isAck);
    return true;
}

/// For a transport that sends its ACKs itself, inside its receive call:
/// whether the next ACK is to be lost, and AckLost() once it has been.
inline bool AckLossPending() { return LossOn() && CurrentRole() == Role::RECEIVER && !LossDone(); }

inline void AckLost()
{
    LossDone() = true;
    ReportLoss(true);
}

template <typename Pred>
bool WaitUntil(Pred pred, std::chrono::milliseconds timeout)
{
    const auto end = std::chrono::steady_clock::now() + timeout;
    while (!pred()) {
        if (std::chrono::steady_clock::now() > end)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return true;
}

inline int Fail(const char* what)
{
    printf("FAIL: %s\n", what);
    fflush(stdout);
    return 1;
}

inline void Pass(const char* what)
{
    printf("PASS: %s\n", what);
    fflush(stdout);
}

template <typename App>
int RunSender(uint16_t listenPort, uint16_t peerPort)
{
    using namespace std::chrono_literals;
    CurrentRole() = Role::SENDER;
    const auto mainThread = std::this_thread::get_id();
    Controller local;
    App app(local);

    // Part 1: three asynchronous calls to a worker thread
    app.CallOnWorker();
    if (!local.WaitForCalls(3, 2000ms) ||
        !local.Check({ "SetSpeed 100", "SetMode eco 2", "Calibrate 1.50 0.25" }, mainThread))
        return Fail("part 1, calls to the worker thread");
    Pass("part 1, three async calls ran on the worker thread");

    // Part 2: the same three commands to another process, acknowledged
    if (!app.StartNetwork(listenPort, peerPort))
        return Fail("network start");
    app.SendCommands();
    if (!WaitUntil([&] { return app.Acked() >= 3; }, 10000ms))
        return Fail("part 2, not every command was acknowledged");
    Pass("part 2, three commands acknowledged");

    // Part 3: the receiver has exited; a command to it must be reported as failed
    std::this_thread::sleep_for(3000ms);
    app.SendLateCommand();
    if (!WaitUntil([&] { return app.Failed() == 1; }, 10000ms))
        return Fail("part 3, the undeliverable command wasn't reported");
    Pass("part 3, undeliverable command reported after its retries");
    return 0;
}

template <typename App>
int RunReceiver(uint16_t listenPort, uint16_t peerPort)
{
    using namespace std::chrono_literals;
    CurrentRole() = Role::RECEIVER;
    const auto mainThread = std::this_thread::get_id();
    Controller ctrl;
    App app(ctrl);
    if (!app.Start(listenPort, peerPort))
        return Fail("receiver start");
    printf("receiver ready\n");
    fflush(stdout);

    if (!ctrl.WaitForCalls(3, 15000ms))
        return Fail("the receiver didn't get all three commands");
    // Stay to answer retries: a duplicate delivered would be a fourth call
    std::this_thread::sleep_for(2000ms);
    if (!ctrl.Check({ "SetSpeed 1200", "SetMode boost 5", "Calibrate 2.00 -0.50" }, mainThread))
        return Fail("receiver, calls");
    Pass("receiver, each command ran once, on the worker thread");
    return 0;
}

inline uint16_t PortArg(int argc, char* argv[], int index)
{
    return (argc > index) ? static_cast<uint16_t>(std::atoi(argv[index])) : 0;
}

#endif
