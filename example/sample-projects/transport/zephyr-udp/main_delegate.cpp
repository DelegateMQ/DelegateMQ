/// @file main_delegate.cpp
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Remote delegate demo over Zephyr's native UDP transport
/// (native_sim). A Sender and Receiver both run in this one process,
/// exchanging a real UDP packet over the loopback interface (127.0.0.1)
/// rather than calling each other directly -- exercising ZephyrUdpTransport
/// end-to-end (socket(), sendto()/recvfrom(), header framing) instead of
/// just DelegateMQ's in-process delegate/thread mechanics.
///
/// sender.h/receiver.h follow transport/serializer's udp/builtin build:
/// both reference dmq::transport::UdpTransport generically, which resolves
/// to ZephyrUdpTransport here purely from DMQ_TRANSPORT_ZEPHYR_UDP at
/// compile time -- the same portability the dmq::os::Thread alias already
/// gives every DMQ_THREAD_* port.

#include "delegate-mq/DelegateMQ.h"
#include "sender.h"
#include "receiver.h"
#include <zephyr/kernel.h>
#include <cstdio>
#include <cstdlib>

using namespace dmq;
using namespace dmq::util;

// k_timer expiry runs in ISR context, and Timer::ProcessTimers() takes OS
// mutexes (a Zephyr k_mutex can't be taken from an ISR), so the handler only
// signals; TimerThreadEntry() does the processing.
K_SEM_DEFINE(g_timerTick, 0, 1);

static void SystemTimerHandler(struct k_timer* /*timer*/) {
    k_sem_give(&g_timerTick);
}
K_TIMER_DEFINE(g_systemTimer, SystemTimerHandler, nullptr);

// Highest-priority application thread: processes all delegate-based timers.
static void TimerThreadEntry(void*, void*, void*) {
    while (true) {
        k_sem_take(&g_timerTick, K_FOREVER);
        Timer::ProcessTimers();
    }
}
K_THREAD_DEFINE(g_timerThread, 8192, TimerThreadEntry, nullptr, nullptr, nullptr,
                K_HIGHEST_APPLICATION_THREAD_PRIO, 0, 0);

int main() {
    setvbuf(stdout, NULL, _IONBF, 0);

    // Periodic software timer drives DelegateMQ's Timer::ProcessTimers(),
    // which both Sender and Receiver use to schedule their send/poll ticks.
    k_timer_start(&g_systemTimer, K_MSEC(10), K_MSEC(10));

    printf("\n=========================================\n");
#if defined(SAMPLE_ZEPHYR_TCP)
    printf("   ZEPHYR TCP REMOTE DELEGATE DEMO        \n");
#else
    printf("   ZEPHYR UDP REMOTE DELEGATE DEMO        \n");
#endif
    printf("=========================================\n\n");

    const DelegateRemoteId id = 1;

    // Receiver binds (SUB) to 127.0.0.1:8080 first; Sender (PUB) targets
    // that same address. Both sockets exist before either timer's first
    // tick, so construction order here doesn't race real traffic.
    Receiver receiver(id);
    Sender sender(id);

    // A transport that failed to open (reported by Sender or Receiver) would
    // only show as no messages: stop here instead
    if (!receiver.IsCreated() || !sender.IsCreated()) {
        printf("Transport Create() failed: see the error above\n");
        exit(1);
    }

    sender.Start();
    receiver.Start();

#if defined(SAMPLE_ZEPHYR_TCP)
    printf("Exchanging data over TCP loopback (127.0.0.1:28080) for 3 seconds...\n\n");
#else
    printf("Exchanging data over UDP loopback (127.0.0.1:8080) for 3 seconds...\n\n");
#endif
    k_sleep(K_SECONDS(3));

    receiver.Stop();
    sender.Stop();

    printf("\n=========================================\n");
    printf("           DEMO COMPLETE                  \n");
    printf("=========================================\n");

    // Zephyr has no kernel-level "stop scheduler" call, and native_sim runs
    // as an ordinary Linux process -- exit() tears down every thread in the
    // process in one step, the same approach os/zephyr uses. Returning
    // from main() normally hits a native_sim/posix-arch thread-table
    // teardown edge case instead.
    exit(0);
}
