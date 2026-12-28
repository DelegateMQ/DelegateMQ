/// @file
/// @brief Reply-to-caller: an async service delivers each completion on the
/// thread that made the request, using dmq::util::ReplyToCaller and ReplyScope.
///
/// @details Callers pass only a ReplyToCaller callback, never a thread.
/// ReplyToCaller captures dmq::ThisThread::GetCurrent() at the call site and
/// later dispatches the callback back onto it, so a UI thread's callbacks run
/// on the UI thread, a network thread's on the network thread, and so on, with
/// no locking in the callbacks and no C++20 coroutine frames. ReplyScope guards
/// lifetime and cancels pending replies on destruction.

#include "delegate-mq/DelegateMQ.h"
#include <atomic>
#include <chrono>
#include <iostream>
#include <string>
#include <thread>

using namespace dmq;
using namespace dmq::os;
using namespace dmq::util;
using namespace std;

namespace Example
{
    // -------------------------------------------------------------------------
    // Service: does its work on its own thread. Its async API takes no thread.
    // -------------------------------------------------------------------------
    class PrimeService
    {
    public:
        PrimeService() : m_thread("PrimeService") { m_thread.CreateThread(); }
        ~PrimeService() { m_thread.ExitThread(); }

        /// Test `n` for primality on the service thread. Callable from any thread.
        /// `reply` runs on the calling thread if it is an IThread worker; otherwise
        /// (e.g. called from main) it runs on the service thread.
        void IsPrimeAsync(int n, ReplyToCaller<void(int, bool)> reply)
        {
            MakeDelegate(this, &PrimeService::ComputePrime, m_thread)
                .AsyncInvoke(n, std::move(reply));
        }

        IThread& GetThread() { return m_thread; }

    private:
        void ComputePrime(int n, ReplyToCaller<void(int, bool)> reply)
        {
            (void)reply(n, IsPrime(n));
        }

        static bool IsPrime(int n)
        {
            if (n < 2)
                return false;
            for (int i = 2; i * i <= n; i++)
                if (n % i == 0)
                    return false;
            return true;
        }

        Thread m_thread;
    };

    // -------------------------------------------------------------------------
    // Example
    // -------------------------------------------------------------------------
    bool ReplyToCallerExample()
    {
        Thread uiThread("UiThread");
        Thread netThread("NetThread");
        uiThread.CreateThread();
        netThread.CreateThread();

        PrimeService service;
        ReplyScope scope;

        // Set to the total up front: two of the request() calls below run later
        // on uiThread/netThread, so counting inside request() could let the wait
        // loop see zero after the first reply and stop early.
        std::atomic<int> pending{ 4 };
        std::atomic<int> wrongThread{ 0 };

        // Names for printing where each callback ran
        auto nameOf = [&](IThread* t) -> std::string {
            if (t == &uiThread) return "UiThread";
            if (t == &netThread) return "NetThread";
            if (t == &service.GetThread()) return "PrimeService";
            return t ? "other" : "none (main)";
        };

        // Each client asks from its own thread, then checks where the reply arrives
        auto request = [&](int n) {
            IThread* requester = ThisThread::GetCurrent();
            service.IsPrimeAsync(n, scope.MakeReply([&, requester](int value, bool isPrime) {
                IThread* here = ThisThread::GetCurrent();

                // Built first, then written once, so lines from different threads don't interleave
                const std::string line = "[ReplyToCaller] " + std::to_string(value) +
                    (isPrime ? " is prime" : " is not prime") +
                    " - requested on " + nameOf(requester) + ", reply on " + nameOf(here) + "\n";
                cout << line << flush;

                // An IThread caller gets its reply on its own thread; main's
                // reply runs on the service thread.
                IThread* expected = requester ? requester : &service.GetThread();
                if (here != expected)
                    wrongThread++;
                pending--;
            }));
        };

        MakeDelegate([&]() { request(97); request(100); }, uiThread)();
        MakeDelegate([&]() { request(7919); }, netThread)();
        request(121);  // From main: not an IThread worker

        // Wait for all replies
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (pending > 0 && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));

        const bool ok = (pending == 0 && wrongThread == 0);
        if (ok)
            cout << "[ReplyToCaller] All replies arrived on the requesting thread" << endl;
        else
            cout << "[ReplyToCaller] ERROR: " << pending << " missing, " << wrongThread << " on the wrong thread" << endl;

        scope.CancelAll();
        uiThread.ExitThread();
        netThread.ExitThread();
        return ok;
    }
}
