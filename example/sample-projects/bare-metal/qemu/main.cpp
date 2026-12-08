/// @file main.cpp
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// DelegateMQ on bare metal: no RTOS, no threads (DMQ_THREAD_NONE). The tests
/// here are the same on every target; targets/<name>/ supplies the startup
/// code, linker script, toolchain and the 1 ms timer interrupt (bsp.h).
///
/// Each test checks its own results. The program prints ALL TESTS PASSED and
/// exits with status 0, or lists what failed and exits with status 1. Output
/// and exit go through semihosting, so under QEMU the exit status becomes
/// QEMU's own. See README.md.

#include "delegate-mq/DelegateMQ.h"
#include "bsp.h"
#include <cstdio>
#include <chrono>
#include <functional>

using namespace dmq;
using namespace dmq::os;
using namespace dmq::util;

// Millisecond counter read by dmq::os::BareMetalClock, incremented by the
// target's timer interrupt (bsp.h). BareMetalClock.h declares it extern "C".
volatile uint64_t g_ticks = 0;

// --------------------------------------------------------------------------
// PORT FUNCTIONS
// --------------------------------------------------------------------------

// C linkage version (called from C files and by the C++ overload below)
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

// C++ overload — delegates to the C version above
namespace dmq::util {
    DMQ_NORETURN void FaultHandler(const char* file, unsigned short line)
    {
        ::FaultHandler(file, line);
    }
}

// --------------------------------------------------------------------------
// TEST HELPERS
// --------------------------------------------------------------------------
static int g_failures = 0;

static void Check(bool ok, const char* what)
{
    if (!ok) {
        printf("  FAIL: %s\n", what);
        g_failures++;
    }
}

// What each callback saw since the last Reset()
struct Calls {
    int free = 0, member = 0, lambda = 0, timer = 0;
    int lastValue = 0;
    void Reset() { *this = Calls(); }
};
static Calls g_calls;

// --------------------------------------------------------------------------
// CALLBACK FUNCTIONS
// --------------------------------------------------------------------------
void FreeFunction(int val) {
    printf("  [Callback] FreeFunction called! Value: %d\n", val);
    g_calls.free++;
    g_calls.lastValue = val;
}

class TestHandler {
public:
    void MemberFunc(int val) {
        printf("  [Callback] MemberFunc called! Value: %d (Instance: %p)\n", val, static_cast<void*>(this));
        g_calls.member++;
        g_calls.lastValue = val;
    }

    void OnTimerExpired() {
        printf("  [Callback] Timer Expired!\n");
        g_calls.timer++;
    }
};

// --------------------------------------------------------------------------
// MAIN
// --------------------------------------------------------------------------
int main() {
    // Unbuffered output: each printf goes straight to semihosting
    setvbuf(stdout, NULL, _IONBF, 0);

    // 1 ms timer interrupt: drives BareMetalClock and Timer::ProcessTimers().
    // With ProcessTimers() in an interrupt, follow Timer.h's "Bare Metal:
    // ProcessTimers() in an ISR" rules: the tests below connect each OnExpired
    // before Start() and disconnect it after Stop(), because a signal's
    // subscriber list has no lock on bare metal.
    BspStartTick();

    printf("\n=========================================\n");
    printf("   BARE METAL DELEGATE SYSTEM ONLINE     \n");
    printf("   %s\n", BspName());
    printf("=========================================\n");

    // --- TEST 1: Unicast Delegate ---
    printf("\n[Test 1] Unicast Delegate (Free Function):\n");
    g_calls.Reset();
    UnicastDelegate<void(int)> unicast;
    unicast = MakeDelegate(FreeFunction);
    unicast(100);
    Check(g_calls.free == 1 && g_calls.lastValue == 100, "free function called once with 100");

    // --- TEST 2: Lambda Support ---
    printf("\n[Test 2] Unicast Delegate (Lambda):\n");
    g_calls.Reset();
    int capture_value = 42;
    int lambdaSum = 0;
    unicast = MakeDelegate(std::function<void(int)>([capture_value, &lambdaSum](int val) {
        printf("  [Callback] Lambda called! Capture: %d, Arg: %d\n", capture_value, val);
        g_calls.lambda++;
        lambdaSum = capture_value + val;
    }));
    unicast(200);
    Check(g_calls.lambda == 1 && lambdaSum == 242, "lambda called once with capture 42 and 200");

    // --- TEST 3: Multicast Delegate ---
    printf("\n[Test 3] Multicast Delegate (Broadcast):\n");
    g_calls.Reset();
    MulticastDelegate<void(int)> multicast;
    TestHandler handler;

    multicast += MakeDelegate(FreeFunction);
    multicast += MakeDelegate(&handler, &TestHandler::MemberFunc);
    multicast += MakeDelegate(std::function<void(int)>([](int val) {
        printf("  [Callback] Multicast Lambda called! Val: %d\n", val);
        g_calls.lambda++;
    }));

    printf("Firing all 3 targets...\n");
    multicast(300);
    Check(g_calls.free == 1 && g_calls.member == 1 && g_calls.lambda == 1,
          "each of the 3 targets called once");

    // --- TEST 4: Removal ---
    printf("\n[Test 4] Removing a Delegate:\n");
    g_calls.Reset();
    multicast -= MakeDelegate(FreeFunction);
    printf("Firing remaining targets (Expected: 2)...\n");
    multicast(400);
    Check(g_calls.free == 0 && g_calls.member == 1 && g_calls.lambda == 1,
          "removed free function not called; the other 2 called once");

    // --- TEST 5: Signals & Connections (RAII) ---
    printf("\n[Test 5] Signals & Scoped Connections:\n");
    g_calls.Reset();
    Signal<void(int)> signal;
    {
        // The connection lasts only for this block
        printf("  -> Creating ScopedConnection inside block...\n");
        ScopedConnection conn = signal.Connect(MakeDelegate(FreeFunction));

        printf("  -> Firing Signal (Expect Callback):\n");
        signal(500);
        Check(g_calls.free == 1 && g_calls.lastValue == 500, "connected signal called the slot");

        printf("  -> Exiting block (ScopedConnection will destruct)...\n");
    }
    // The connection's destructor disconnected it
    printf("  -> Firing Signal outside block (Expect NO Callback):\n");
    signal(600);
    Check(g_calls.free == 1, "disconnected signal did not call the slot");

    // --- TEST 6: Timer (one-shot), driven by the real timer interrupt ---
    printf("\n[Test 6] Timer Delegate (One-Shot):\n");
    g_calls.Reset();
    {
        // ~Timer() unregisters it from the global timer list, so it's a plain local
        Timer myTimer;
        ScopedConnection timerConn = myTimer.OnExpired.Connect(MakeDelegate(&handler, &TestHandler::OnTimerExpired));

        printf("  -> Starting Timer (200ms delay)...\n");
        myTimer.Start(std::chrono::milliseconds(200), true); // true = one-shot, not periodic

        // No sleep on bare metal: busy-wait on the same BareMetalClock the
        // Timer uses. The interrupt handler, not this loop, detects the expiry
        // and fires OnExpired through Timer::ProcessTimers(). If the interrupt
        // never runs, g_ticks never moves and the bounded loop gives up.
        const uint64_t startTicks = g_ticks;
        auto waitStart = BareMetalClock::now();
        for (unsigned long spins = 0; spins < 500000000UL; spins++) {
            if (BareMetalClock::now() - waitStart >= std::chrono::milliseconds(400))
                break;
        }
        myTimer.Stop();
        Check(g_ticks != startTicks, "timer interrupt advanced g_ticks");
        Check(g_calls.timer == 1, "one-shot timer fired exactly once");
    }

    // --- TEST 7: IsrDelegate: the timer interrupt posts, the main loop calls ---
    // A periodic Timer's OnExpired runs in the timer interrupt here
    // (Timer::ProcessTimers() is called from it). Its slot posts a sequence
    // number to an IsrDelegate; the main loop runs IsrDelegates::ProcessAll(),
    // which calls OnIsrPost() outside the interrupt.
    printf("\n[Test 7] IsrDelegate (posted from the timer interrupt, called from the main loop):\n");
    {
        static volatile uint32_t posted = 0;        // written in the interrupt
        static uint32_t received = 0, last = 0, gaps = 0, outOfOrder = 0;
        received = last = gaps = outOfOrder = 0;
        auto onIsrPost = [](uint32_t seq) {
            if (seq <= last)
                outOfOrder++;
            else
                gaps += seq - last - 1;
            last = seq;
            received++;
        };
        IsrDelegate<void(uint32_t)> isrPost(MakeDelegate(std::function<void(uint32_t)>(onIsrPost)));
        static IsrDelegate<void(uint32_t)>* s_isrPost = nullptr;
        s_isrPost = &isrPost;

        Timer postTimer;
        ScopedConnection conn = postTimer.OnExpired.Connect(MakeDelegate(std::function<void()>([]() {
            posted = posted + 1;
            s_isrPost->Post(posted);                // interrupt context
        })));
        postTimer.Start(std::chrono::milliseconds(1));

        auto waitStart = BareMetalClock::now();
        for (unsigned long spins = 0; spins < 500000000UL; spins++) {
            IsrDelegates::ProcessAll();
            if (BareMetalClock::now() - waitStart >= std::chrono::milliseconds(300))
                break;
        }
        postTimer.Stop();
        IsrDelegates::ProcessAll();

        // One more from the main loop: also closes a gap left by final drops
        posted = posted + 1;
        Check(isrPost.Post(posted), "IsrDelegate::Post() from the main loop");
        IsrDelegates::ProcessAll();

        const uint32_t dropped = static_cast<uint32_t>(isrPost.GetDroppedCount());
        printf("  -> %lu posted, %lu called from the main loop, %lu dropped (ring full)\n",
               static_cast<unsigned long>(posted), static_cast<unsigned long>(received),
               static_cast<unsigned long>(dropped));
        Check(posted >= 20, "the timer interrupt posted");
        Check(received + dropped == posted, "every post called once or counted as dropped");
        Check(outOfOrder == 0, "posts called in order");
        Check(gaps == dropped, "each gap in the sequence is a counted drop");
    }

    // --- TEST 8: SpscRing: the timer interrupt pushes blocks, the main loop pops ---
    // Bulk data from an interrupt (as from a DMA half-transfer): each tick the
    // interrupt pushes a block of 5 sequence numbers with PushN(); the main loop
    // drains them with PopN(). No lock: plain 32-bit atomic loads and stores,
    // which also link on the Cortex-M0 (no LDREX/STREX).
    printf("\n[Test 8] SpscRing (blocks pushed from the timer interrupt, popped in the main loop):\n");
    {
        static SpscRing<uint32_t, 64> ring;
        static volatile uint32_t produced = 0;      // written in the interrupt only
        ring.Reset();
        produced = 0;

        Timer pushTimer;
        ScopedConnection conn = pushTimer.OnExpired.Connect(MakeDelegate(std::function<void()>([]() {
            uint32_t block[5];
            uint32_t seq = produced;
            for (auto& v : block) v = seq++;
            produced = seq;
            ring.PushN(block, 5);                   // interrupt context; what doesn't fit is counted
        })));
        pushTimer.Start(std::chrono::milliseconds(1));

        uint32_t received = 0, next = 0, gaps = 0, outOfOrder = 0;
        uint32_t out[16];
        auto drain = [&]() {
            while (size_t n = ring.PopN(out, 16)) {
                for (size_t i = 0; i < n; i++) {
                    if (out[i] < next)
                        outOfOrder++;
                    else
                        gaps += out[i] - next;      // values dropped before this one
                    next = out[i] + 1;
                    received++;
                }
            }
        };
        auto waitStart = BareMetalClock::now();
        for (unsigned long spins = 0; spins < 500000000UL; spins++) {
            drain();
            if (BareMetalClock::now() - waitStart >= std::chrono::milliseconds(300))
                break;
        }
        pushTimer.Stop();
        drain();

        const uint32_t dropped = ring.GetDroppedCount();
        printf("  -> %lu pushed by the interrupt, %lu popped by the main loop, %lu dropped (ring full)\n",
               static_cast<unsigned long>(produced), static_cast<unsigned long>(received),
               static_cast<unsigned long>(dropped));
        Check(produced >= 100, "the timer interrupt pushed");
        Check(received + dropped == produced, "every value popped once or counted as dropped");
        Check(outOfOrder == 0, "popped in order");
        Check(gaps + (produced - next) == dropped, "each gap is a counted drop");
    }

    printf("\n=========================================\n");
    if (g_failures == 0)
        printf("           ALL TESTS PASSED              \n");
    else
        printf("           %d CHECK(S) FAILED             \n", g_failures);
    printf("=========================================\n");

    // Semihosting exit: under QEMU this ends QEMU with the same status
    BspExit(g_failures == 0 ? 0 : 1);
}
