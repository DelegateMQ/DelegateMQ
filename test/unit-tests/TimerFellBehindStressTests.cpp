#include "delegate-mq/DelegateMQ.h"
#include "UnitTestCommon.h"
#include "delegate-mq/extras/util/Timer.h"
#include <atomic>
#include <chrono>
#include <iostream>
#include <thread>

using namespace dmq::util;

// Two threads call Timer::ProcessTimers() while a periodic timer with a period far
// shorter than one pass falls behind on every pass, so the shared fell-behind
// counter is updated from both threads at once.
void TimerFellBehindStressTests()
{
    Timer t;
    t.Start(std::chrono::microseconds(1));
    std::atomic<bool> stop{false};
    auto caller = [&stop] { while (!stop.load()) Timer::ProcessTimers(); };
    std::thread a(caller);
    std::thread b(caller);
    std::this_thread::sleep_for(std::chrono::seconds(5));
    stop = true;
    a.join();
    b.join();
    t.Stop();
    std::cout << "TimerFellBehindStressTests() complete!" << std::endl;
}
