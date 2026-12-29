// Hang tests (#11): the library's waits that can't be abandoned fault after
// DMQ_HANG_TIMEOUT_MS without progress, naming the wait, instead of hanging.
//
// Built twice (CMakeLists.txt), so the normal suites keep the 30 s default:
// hang_tests with DMQ_HANG_TIMEOUT_MS = 1000, where each hang faults in about a
// second, and hang_tests_off with 0 (wait forever), where nothing faults.
// Each case runs in a child process (this executable, with the case name as its
// argument): a case that must fault ends the child through the fault hook.
//
//   hang_tests            run every case, exit 0 if all pass
//   hang_tests <case>     run one case in this process (what the parent does)

#include "delegate-mq/DelegateMQ.h"
#include "delegate-mq/port/os/common/DispatchGate.h"
#include "delegate-mq/port/os/common/StackWatermark.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <thread>
#if !defined(_WIN32)
    #include <sys/wait.h>
#endif

using namespace dmq;
using namespace std::chrono_literals;

static_assert(DMQ_HANG_TIMEOUT_MS == 1000 || DMQ_HANG_TIMEOUT_MS == 0,
              "hang_tests is built with DMQ_HANG_TIMEOUT_MS=1000, hang_tests_off with 0");
constexpr bool LIMITED = DMQ_HANG_TIMEOUT_MS != 0;

namespace {

// Child exit codes
constexpr int EXPECTED_FAULT = 77;   // faulted with the expected WAIT_HUNG report
constexpr int WRONG_FAULT    = 78;   // faulted, but not with the expected report
constexpr int NO_FAULT       = 79;   // a case that must fault returned
constexpr int UNKNOWN_CASE   = 80;
constexpr int PASSED         = 0;    // a case that must not fault finished

// What the child expects, and what it saw
const char* g_expectFile = nullptr;
HangWait g_expectWait = HangWait::START;
const char* g_expectName = nullptr;
std::atomic<bool> g_sawReport{ false };
std::atomic<bool> g_reportMatches{ false };

void OnError(const ErrorEvent& e)
{
    if (e.source != ErrorSource::THREAD || e.code != static_cast<int>(ThreadError::WAIT_HUNG))
        return;
    g_sawReport = true;
    g_reportMatches = e.aux == static_cast<int>(g_expectWait) &&
                      e.name != nullptr && g_expectName != nullptr &&
                      std::strcmp(e.name, g_expectName) == 0;
}

void OnFault(const char* file, unsigned short line)
{
    const bool fileOk = file != nullptr && g_expectFile != nullptr && std::strstr(file, g_expectFile) != nullptr;
    const bool ok = fileOk && g_sawReport.load() && g_reportMatches.load();
    printf("hang_tests: fault at %s:%u, report %s\n", file ? file : "?", static_cast<unsigned>(line),
           g_sawReport ? (g_reportMatches ? "as expected" : "WRONG") : "MISSING");
    fflush(stdout);
    std::_Exit(ok ? EXPECTED_FAULT : WRONG_FAULT);
}

void ExpectHang(const char* file, HangWait wait, const char* name)
{
    g_expectFile = file;
    g_expectWait = wait;
    g_expectName = name;
}

void BlockForever()
{
    for (;;)
        std::this_thread::sleep_for(1s);
}

// --- Cases --------------------------------------------------------------------

// A handler that never returns: ExitThread() faults instead of joining forever
int ExitHungHandler()
{
    ExpectHang("Thread.cpp", HangWait::EXIT_SIGNAL, "HangWorker");
    static os::Thread thread("HangWorker");
    thread.CreateThread();
    MakeDelegate(std::function<void()>(&BlockForever), thread)();
    std::this_thread::sleep_for(100ms);     // the handler is running
    thread.ExitThread();
    return NO_FAULT;
}

// A start handler that never returns: CreateThread() faults
int StartHungHandler()
{
    ExpectHang("Thread.cpp", HangWait::START, "HangStarter");
    static os::Thread thread("HangStarter");
    thread.SetStartHandler(MakeDelegate(std::function<void()>(&BlockForever)));
    thread.CreateThread();
    return NO_FAULT;
}

// A handler that runs 3 s, three times the limit, with nothing else finishing:
// ExitThread() faults. With the limit off it waits, and the exit completes.
int ExitSlowHandler()
{
    ExpectHang("Thread.cpp", HangWait::EXIT_SIGNAL, "HangSlow");
    os::Thread thread("HangSlow");
    thread.CreateThread();
    MakeDelegate(std::function<void()>([] { std::this_thread::sleep_for(3s); }), thread)();
    std::this_thread::sleep_for(100ms);
    thread.ExitThread();
    return PASSED;
}

// DispatchGate (the RTOS ports' SetPriority() and exit drains): a post that
// never leaves. The fault names the caller's file, not DispatchGate.h.
int PriorityGateStuck()
{
    ExpectHang("HangTests.cpp", HangWait::PRIORITY_GATE, "GateWaiter");
    static os::detail::DispatchGate gate;
    gate.Open();
    DMQ_ASSERT_TRUE(gate.Enter());   // a post that never calls Leave()
    gate.Close();
    gate.WaitIdle([] { std::this_thread::sleep_for(1ms); }, DMQ_HANG_SITE("GateWaiter"));
    return NO_FAULT;
}

// DispatchGate::DrainIdle(): each pass drains a message (progress) for 2.5 s,
// then the post leaves. Longer than the limit, never without progress.
struct TrickleQueue
{
    std::atomic<int> left{ 25 };
    size_t DrainAndDelete() { return left.load() > 0 ? (left--, 1u) : 0u; }
};
int DrainGateKeepsMoving()
{
    static os::detail::DispatchGate gate;
    static TrickleQueue queue;
    gate.Open();
    DMQ_ASSERT_TRUE(gate.Enter());
    gate.Close();
    std::thread poster([] {
        while (queue.left.load() > 0)
            std::this_thread::sleep_for(10ms);
        gate.Leave();
    });
    (void)gate.DrainIdle(queue, [] { std::this_thread::sleep_for(100ms); }, DMQ_HANG_SITE("GateDrain"));
    poster.join();
    return PASSED;
}

// DispatchGate::DrainIdle() with a backlog of blocked posts: each pass drains
// a message, which lets one post in and out (discarded +1, in-flight -1, the
// case a sum of the two missed). 30 passes, 3 s: must not fault.
struct BacklogQueue
{
    os::detail::DispatchGate* gate = nullptr;
    int posts = 0;
    size_t DrainAndDelete()
    {
        if (posts == 0)
            return 0u;
        posts--;
        gate->Leave();      // the post its slot was waiting for finished
        return 1u;
    }
};
int DrainGateBacklog()
{
    static os::detail::DispatchGate gate;
    static BacklogQueue queue;
    queue.gate = &gate;
    gate.Open();
    for (int i = 0; i < 30; i++)
        DMQ_ASSERT_TRUE(gate.Enter());
    queue.posts = 30;
    gate.Close();
    (void)gate.DrainIdle(queue, [] { std::this_thread::sleep_for(100ms); }, DMQ_HANG_SITE("GateBacklog"));
    return PASSED;
}

// StackWatermark::Finish(): a stack query (ThreadMonitor's) that never returns
int StackQueryStuck()
{
    ExpectHang("HangTests.cpp", HangWait::STACK_QUERY, "StackOwner");
    static os::detail::StackWatermark mark;
    mark.Start();
    std::thread monitor([] { (void)mark.Get([]() -> uint32_t { BlockForever(); return 0; }); });
    monitor.detach();
    std::this_thread::sleep_for(100ms);     // the query is running
    mark.Finish(0, [] { std::this_thread::sleep_for(1ms); }, DMQ_HANG_SITE("StackOwner"));
    return NO_FAULT;
}

// ReplyScope::CancelAll() while a reply callback never returns: its wait for
// the replies in flight faults (extras/, HangWait::IDLE_WAIT)
int ReplyScopeStuck()
{
    ExpectHang("ReplyToCaller.h", HangWait::IDLE_WAIT, "ReplyToCaller");
    static os::Thread ui("HangUi");
    ui.CreateThread();
    static util::ReplyScope scope;
    auto reply = scope.MakeReply([](int) { BlockForever(); }, ui);
    (void)reply(1);
    std::this_thread::sleep_for(200ms);     // the callback is running
    scope.CancelAll();
    return NO_FAULT;
}

// The exit handler gets a full limit of its own. ExitThread() while a 0.9 s
// idle handler runs (idle handlers add no progress), then a 0.9 s exit handler:
// 1.8 s with no progress but the guard's, over the 1 s limit. Must not fault.
int ExitHandlerOwnLimit()
{
    static std::atomic<bool> idling{ false };
    os::Thread thread("HangExitHandler");
    thread.SetExitHandler(MakeDelegate(std::function<void()>([] { std::this_thread::sleep_for(900ms); })));
    thread.SetIdleHandler(MakeDelegate(std::function<void()>([] {
        if (!idling.exchange(true))
            std::this_thread::sleep_for(900ms);
    })), 10ms);
    thread.CreateThread();
    while (!idling.load())
        std::this_thread::sleep_for(1ms);
    thread.ExitThread();
    return PASSED;
}

// The same with a handler that exits its own thread while another call's
// ExitPolicy::DRAIN exit waits for it: the Thread isn't freed, so its exit
// handler still gets a full limit. 0.3 s, then a 0.9 s exit handler.
int ExitHandlerOwnLimitDrain()
{
    static std::atomic<bool> exiting{ false };
    static os::Thread thread("HangExitDrain");
    thread.SetExitHandler(MakeDelegate(std::function<void()>([] { std::this_thread::sleep_for(900ms); })));
    thread.CreateThread();
    MakeDelegate(std::function<void()>([] {
        while (!exiting.load())
            std::this_thread::sleep_for(1ms);
        std::this_thread::sleep_for(300ms);  // the other ExitThread() has claimed the exit
        thread.ExitThread();                 // on itself: ends the loop after this handler
    }), thread)();
    exiting.store(true);
    thread.ExitThread(ExitPolicy::DRAIN);
    return PASSED;
}

// ExitPolicy::DRAIN over slow handlers that keep finishing: longer than the
// limit in total, but never without progress, so no fault
int DrainKeepsMoving()
{
    os::Thread thread("HangDrain");
    thread.CreateThread();
    auto slow = MakeDelegate(std::function<void()>([] { std::this_thread::sleep_for(400ms); }), thread);
    for (int i = 0; i < 6; i++)
        slow();                             // 2.4 s of work, 0.4 s each
    thread.ExitThread(ExitPolicy::DRAIN);
    return PASSED;
}

struct Case {
    const char* name;
    int (*run)();
    int expect;     // with the limit on; with it off, only cases that end run
};

// With the limit off a hang is a hang: only the cases that end are run
const Case s_cases[] = {
    { "ExitHungHandler",      &ExitHungHandler,      EXPECTED_FAULT },
    { "StartHungHandler",     &StartHungHandler,     EXPECTED_FAULT },
    { "PriorityGateStuck",    &PriorityGateStuck,    EXPECTED_FAULT },
    { "StackQueryStuck",      &StackQueryStuck,      EXPECTED_FAULT },
    { "ReplyScopeStuck",      &ReplyScopeStuck,      EXPECTED_FAULT },
    { "ExitSlowHandler",      &ExitSlowHandler,      EXPECTED_FAULT },
    { "DrainKeepsMoving",     &DrainKeepsMoving,     PASSED },
    { "DrainGateKeepsMoving", &DrainGateKeepsMoving, PASSED },
    { "DrainGateBacklog",     &DrainGateBacklog,     PASSED },
    { "ExitHandlerOwnLimit",  &ExitHandlerOwnLimit,  PASSED },
    { "ExitHandlerOwnLimitDrain", &ExitHandlerOwnLimitDrain, PASSED },
};

// Ends with the limit off too (no case blocks forever): run in hang_tests_off
bool Ends(const Case& c)
{
    return c.expect == PASSED || std::strcmp(c.name, "ExitSlowHandler") == 0;
}

int RunCase(const char* name)
{
    dmq::SetErrorHandler(&OnError);
    dmq::util::SetFaultHook(&OnFault);
    for (const Case& c : s_cases)
        if (std::strcmp(c.name, name) == 0)
            return c.run();
    return UNKNOWN_CASE;
}

int RunChild(const char* self, const char* name)
{
#if defined(_WIN32)
    // cmd.exe strips the outer quotes: ""<self>" <case>"
    const std::string cmd = std::string("\"\"") + self + "\" " + name + "\"";
    return std::system(cmd.c_str());
#else
    const std::string cmd = std::string("\"") + self + "\" " + name;
    const int status = std::system(cmd.c_str());
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
}

} // namespace

int main(int argc, char* argv[])
{
    if (argc > 1)
        return RunCase(argv[1]);

    // A child that hangs instead of faulting would hang this run: end it
    std::thread([] {
        std::this_thread::sleep_for(120s);
        printf("hang_tests: FAILED, a case hung for 120 s\n");
        fflush(stdout);
        std::_Exit(2);
    }).detach();

    int failed = 0;
    for (const Case& c : s_cases) {
        if (!LIMITED && !Ends(c))
            continue;
        const int expect = LIMITED ? c.expect : PASSED;
        const auto start = std::chrono::steady_clock::now();
        const int code = RunChild(argv[0], c.name);
        const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count();
        const bool ok = code == expect;
        printf("hang_tests: %-18s %s (exit %d, %lld ms)\n", c.name, ok ? "OK" : "FAILED", code, ms);
        if (!ok)
            failed++;
    }
    printf(failed == 0 ? "hang_tests: all passed\n" : "hang_tests: %d FAILED\n", failed);
    return failed == 0 ? 0 : 1;
}
