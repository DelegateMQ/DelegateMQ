/// @brief Implement the safe timer test using a shared_ptr-bound TimerDelegate
/// and a RAII ScopedConnection. Term() still stops the timer and drains the
/// thread before the object is released.
/// 
/// See Object Lifetime and Async Delegates in DETAILS.md for more information.

#include "SafeTimer.h"
#include <iostream>
#include "delegate-mq/DelegateMQ.h"

using namespace dmq;
using namespace dmq::os;
using namespace dmq::util;
using namespace std;

namespace Example
{
    /// @brief Demonstrates safe asynchronous callback handling using RAII and shared ownership.
    /// 
    /// @details
    /// The timer delegate is bound with `shared_from_this()`, so it holds only a weak_ptr:
    /// a tick still queued after the object is gone is skipped, and only a call already
    /// running holds a strong reference (keeping the object alive until it returns).
    /// `dmq::ScopedConnection` unsubscribes from the timer upon destruction.
    ///
    /// Caveat: the weak_ptr protects the object, not its thread. The delegate dispatches
    /// to m_thread, which this object owns, so Term() must stop the timer before the
    /// thread exits. A component that can be destroyed while ticks are pending should
    /// dispatch to a thread that outlives it (docs/APP-GUIDE.md "Which binding to use").
    class SafeTimer : public std::enable_shared_from_this<SafeTimer>
    {
    public:
        SafeTimer() : m_thread("SafeTimer Thread") {}

        void Init() {
            m_thread.CreateThread();

            // Bind the callback using Connect().
            // We use MakeTimerDelegate with shared_from_this() to ensure:
            // 1. Object lifetime safety (via weak pointer capture; not the thread's, see above)
            // 2. Queue flood prevention (at most one message in the queue)
            // We store the connection in m_timerConn so it automatically disconnects on destruction.
            m_timerConn = m_timer.OnExpired.Connect(
                MakeTimerDelegate(shared_from_this(), &SafeTimer::OnTimer, m_thread)
            );

            m_timer.Start(std::chrono::milliseconds(100));
        }

        // Unregister in Term to be clean
        void Term() {
            m_timer.Stop();

            // Drain the thread before disconnecting: ExitThread() runs or finishes any
            // OnTimer() tick already queued or in progress, so none is left running
            // on this object after Term() returns. (Disconnect() alone cancels ticks
            // still waiting in the queue, but not one already running, nor one a
            // ProcessTimers() emit queues while Disconnect() runs.)
            m_thread.ExitThread();

            m_timerConn.Disconnect();
        }

        ~SafeTimer() {
            // m_timerConn destructor runs here.
            // It guarantees the timer signal is disconnected immediately.
        }

    private:
        void OnTimer() {
            std::cout << "Timer fired safely!" << std::endl;
        }

        Thread m_thread;    // Owned here, so it dies with the object: Term() stops the timer first
        Timer m_timer;      // Declared after m_thread, so it is destroyed first (TimerDelegate.h)

        // RAII Connection Handle
        // When this object dies, the subscription to the timer is automatically removed.
        dmq::ScopedConnection m_timerConn;
    };

    void SafeTimerExample() {
        auto safeTimer = xmake_shared<SafeTimer>();
        safeTimer->Init();

        this_thread::sleep_for(chrono::milliseconds(500));

        safeTimer->Term();

        // When safeTimer goes out of scope here, everything cleans up automatically.
    }
}