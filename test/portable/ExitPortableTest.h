#ifndef EXIT_PORTABLE_TEST_H
#define EXIT_PORTABLE_TEST_H

/// @file
/// @brief Thread::ExitThread() called again while an exit is in progress, on
/// the desktop thread ports (stdlib, Win32, POSIX, Qt), with portable APIs
/// only. Run by DelegateThreadsPortableTests.cpp (os/win32, os/posix, os/qt)
/// and by the desktop unit tests. A failed check faults through DMQ_ASSERT_TRUE.
///
/// - SelfExitDuringDrain: a handler run by another thread's ExitThread()
///   (ExitPolicy::DRAIN) calls ExitThread() on its own thread. It ends the
///   loop after that handler; the other call waits for the thread and
///   discards what is still queued. Only one of the two may join (Qt: delete)
///   the thread: both did, or one detached it while the other joined.
/// - TwoExternalExits: two threads call ExitThread() at once; both return
///   only once the thread has ended.
/// - GetThreadIdNotRunning: a default id before CreateThread() and after
///   ExitThread().

#include "delegate-mq/DelegateMQ.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>

namespace ExitPortableTest {

inline dmq::os::Thread*& Target() { static dmq::os::Thread* t = nullptr; return t; }
inline std::atomic<bool>& Running() { static std::atomic<bool> b{ false }; return b; }
inline std::atomic<bool>& Release() { static std::atomic<bool> b{ false }; return b; }
inline std::atomic<bool>& Done() { static std::atomic<bool> b{ false }; return b; }
inline std::atomic<int>& Counter() { static std::atomic<int> n{ 0 }; return n; }
inline std::atomic<int>& Exited() { static std::atomic<int> n{ 0 }; return n; }
inline std::atomic<bool>& Refused() { static std::atomic<bool> b{ false }; return b; }

/// THREAD/NOT_RUNNING for the target: its ExitThread() has set the exit flag
inline void OnError(const dmq::ErrorEvent& e)
{
    if (e.source == dmq::ErrorSource::THREAD &&
        e.code == static_cast<int>(dmq::ThreadError::NOT_RUNNING) &&
        e.name != nullptr && std::strcmp(e.name, "ExitReentry") == 0)
        Refused() = true;
}

inline void SleepMs(int ms) { dmq::ThisThread::sleep_for(std::chrono::milliseconds(ms)); }

inline bool WaitFor(const std::atomic<bool>& flag)
{
    for (int i = 0; i < 1000 && !flag.load(); i++)
        SleepMs(5);
    return flag.load();
}

inline void Reset()
{
    Running() = false;
    Release() = false;
    Done() = false;
    Counter() = 0;
    Exited() = 0;
    Refused() = false;
}

inline void Count() { Counter()++; }

/// Holds the target thread until Release(), then (selfExit) exits it from
/// its own handler
inline void Blocker(bool selfExit)
{
    Running() = true;
    while (!Release().load())
        SleepMs(1);
    if (selfExit)
        Target()->ExitThread();
    Done() = true;
}

/// On a helper thread: release the blocker once ExitThread() on the main
/// thread has claimed the exit, so the blocker's own ExitThread() is the
/// second call. Probes with posts until one is refused (the exit flag is set
/// under the same lock as the claim); the ones queued before are discarded.
inline void ReleaseWhenExiting()
{
    for (int i = 0; i < 5000 && !Refused().load(); i++) {
        dmq::MakeDelegate(&Count, *Target())();
        SleepMs(1);
    }
    Release() = true;
}

/// On a helper thread: exit the target from here
inline void ExitTarget()
{
    Target()->ExitThread();
    Exited()++;
}

inline void SelfExitDuringDrain()
{
    Reset();
    dmq::os::Thread t("ExitReentry");
    dmq::os::Thread releaser("ExitReleaser");
    Target() = &t;
    DMQ_ASSERT_TRUE(t.CreateThread());
    DMQ_ASSERT_TRUE(releaser.CreateThread());

    dmq::MakeDelegate(&Blocker, t)(true);
    DMQ_ASSERT_TRUE(WaitFor(Running()));
    for (int i = 0; i < 5; i++)
        dmq::MakeDelegate(&Count, t)();

    const dmq::ErrorHandler previous = dmq::GetErrorHandler();
    dmq::SetErrorHandler(&OnError);
    dmq::MakeDelegate(&ReleaseWhenExiting, releaser)();
    t.ExitThread();   // ExitPolicy::DRAIN: the blocker exits the thread itself
    dmq::SetErrorHandler(previous);

    DMQ_ASSERT_TRUE(Refused().load());   // the re-entry path ran, not a timed guess
    DMQ_ASSERT_TRUE(Done().load());
    DMQ_ASSERT_TRUE(Counter().load() == 0);   // the self-exit ended the drain
    DMQ_ASSERT_TRUE(!t.IsThreadCreated());

    // Usable again
    DMQ_ASSERT_TRUE(t.CreateThread());
    dmq::MakeDelegate(&Count, t)();
    for (int i = 0; i < 1000 && Counter().load() == 0; i++)
        SleepMs(5);
    DMQ_ASSERT_TRUE(Counter().load() == 1);
    t.ExitThread();
    releaser.ExitThread();
    Target() = nullptr;
    printf("ExitPortableTest: self ExitThread() during a DRAIN exit\n");
}

inline void TwoExternalExits()
{
    Reset();
    dmq::os::Thread t("ExitTwice");
    dmq::os::Thread a("ExitTwiceA");
    dmq::os::Thread b("ExitTwiceB");
    Target() = &t;
    DMQ_ASSERT_TRUE(t.CreateThread());
    DMQ_ASSERT_TRUE(a.CreateThread());
    DMQ_ASSERT_TRUE(b.CreateThread());

    dmq::MakeDelegate(&Blocker, t)(false);
    DMQ_ASSERT_TRUE(WaitFor(Running()));
    dmq::MakeDelegate(&ExitTarget, a)();
    dmq::MakeDelegate(&ExitTarget, b)();
    SleepMs(20);
    DMQ_ASSERT_TRUE(Exited().load() == 0);    // both wait for the blocker
    Release() = true;
    for (int i = 0; i < 1000 && Exited().load() < 2; i++)
        SleepMs(5);
    DMQ_ASSERT_TRUE(Exited().load() == 2);
    DMQ_ASSERT_TRUE(Done().load());
    DMQ_ASSERT_TRUE(!t.IsThreadCreated());

    a.ExitThread();
    b.ExitThread();
    Target() = nullptr;
    printf("ExitPortableTest: two ExitThread() calls at once\n");
}

inline void GetThreadIdNotRunning()
{
    dmq::os::Thread t("ExitId");
    using Id = decltype(t.GetThreadId());
    DMQ_ASSERT_TRUE(t.GetThreadId() == Id{});
    DMQ_ASSERT_TRUE(t.CreateThread());
    DMQ_ASSERT_TRUE(!(t.GetThreadId() == Id{}));
    t.ExitThread();
    DMQ_ASSERT_TRUE(t.GetThreadId() == Id{});
    printf("ExitPortableTest: GetThreadId() of a thread not running\n");
}

inline void Run()
{
    SelfExitDuringDrain();
    TwoExternalExits();
    GetThreadIdNotRunning();
    printf("ExitPortableTest PASSED\n");
}

} // namespace ExitPortableTest

#endif // EXIT_PORTABLE_TEST_H
