/// @file
/// @brief dmq::util::OneShotTimer for debounce and for a reply timeout: one
/// member each instead of a Timer, a ScopedConnection and "is this still
/// current?" checks.
///
/// - **Debounce:** every raw edge restarts the same one-shot. Only when the
///   input has been quiet for the settle time does the callback run, once.
/// - **Timeout:** a request starts a one-shot; the reply stops it. After
///   Stop(), the callback never runs, even if the expiry was already queued to
///   the thread, so the reply handler and the timeout handler can't both run.
///
/// Callbacks run on the component's own thread (the OneShotTimer is given it),
/// so neither handler needs a lock. Like every Timer, OneShotTimer only fires
/// while something calls Timer::ProcessTimers() (here, test/main.cpp's loop).

#include "Debounce.h"
#include "delegate-mq/DelegateMQ.h"
#include <chrono>
#include <iostream>
#include <thread>

using namespace dmq;
using namespace dmq::os;
using namespace dmq::util;
using namespace std;
using namespace std::chrono_literals;

namespace Example
{
    // -------------------------------------------------------------------------
    // A button input with contact bounce: report a level only once it is stable
    // -------------------------------------------------------------------------
    class Button
    {
    public:
        Button() : m_thread("Button"), m_settle(&m_thread) {}
        ~Button() { Stop(); }

        void Start() { m_thread.CreateThread(); }

        void Stop()
        {
            m_settle.Stop();            // no settle callback during the drain...
            m_thread.ExitThread();      // ...which may run a queued OnEdge() and re-arm it
            m_settle.Stop();            // so disarm again once the thread is gone
        }

        /// A raw edge, from any thread (an ISR would post it with IsrDelegate)
        void OnEdge(bool level)
        {
            if (!m_thread.IsCurrentThread()) {
                MakeDelegate(this, &Button::OnEdge, m_thread).AsyncInvoke(level);
                return;
            }
            m_level = level;
            m_edges++;
            // Restart the settle time: only the last edge of a burst counts
            m_settle.Start(50ms, MakeDelegate(this, &Button::OnSettled));
        }

        int Reports() const { return m_reports; }      // after Stop()
        int Edges() const { return m_edges; }

    private:
        void OnSettled()                                // on m_thread, once per burst
        {
            if (m_level != m_reported) {
                m_reported = m_level;
                m_reports++;
                cout << "[Button] " << (m_level ? "pressed" : "released") << " after "
                     << m_edges << " raw edges so far\n";
            }
        }

        Thread m_thread;
        OneShotTimer m_settle;      // after m_thread: destroyed (stopped) before it
        bool m_level = false;
        bool m_reported = false;
        int m_edges = 0;
        int m_reports = 0;
    };

    // -------------------------------------------------------------------------
    // A request that gives up if no reply arrives in time
    // -------------------------------------------------------------------------
    class Requester
    {
    public:
        Requester() : m_thread("Requester"), m_timeout(&m_thread) {}
        ~Requester() { Stop(); }

        void Start() { m_thread.CreateThread(); }

        void Stop()
        {
            m_timeout.Stop();
            m_thread.ExitThread();      // a queued Send() may re-arm the timeout...
            m_timeout.Stop();           // ...so disarm again once the thread is gone
        }

        void Send(int id)                               // on any thread
        {
            MakeDelegate(this, &Requester::SendOnThread, m_thread)(id);
        }

        void OnReply(int id)                            // on any thread
        {
            MakeDelegate(this, &Requester::OnReplyOnThread, m_thread)(id);
        }

        int Replies() const { return m_replies; }      // after Stop()
        int Timeouts() const { return m_timeouts; }

    private:
        void SendOnThread(int id)
        {
            m_pending = id;
            cout << "[Requester] request " << id << " sent\n";
            m_timeout.Start(100ms, MakeDelegate(this, &Requester::OnTimeout));
        }

        void OnReplyOnThread(int id)
        {
            if (id != m_pending)
                return;                                 // late reply to an abandoned request
            m_timeout.Stop();                           // OnTimeout() won't run for it now
            m_pending = 0;
            m_replies++;
            cout << "[Requester] reply " << id << " in time\n";
        }

        void OnTimeout()
        {
            cout << "[Requester] request " << m_pending << " timed out\n";
            m_pending = 0;
            m_timeouts++;
        }

        Thread m_thread;
        OneShotTimer m_timeout;
        int m_pending = 0;
        int m_replies = 0;
        int m_timeouts = 0;
    };

    void DebounceExample()
    {
        Button button;
        button.Start();

        // A press with 5 bounces, then a release with 3. Each burst's edges
        // arrive back to back (a sleep between them can take 15 ms or more on
        // Windows, long enough to look like a settled input), and the input is
        // then quiet for well over the 50 ms settle time
        for (bool level : { true, false, true, false, true })
            button.OnEdge(level);
        std::this_thread::sleep_for(200ms);
        for (bool level : { false, true, false })
            button.OnEdge(level);
        std::this_thread::sleep_for(200ms);
        button.Stop();
        cout << "Button: " << button.Edges() << " raw edges, " << button.Reports()
             << " reports (expected 8 and 2)" << endl;

        Requester requester;
        requester.Start();
        requester.Send(1);
        std::this_thread::sleep_for(10ms);
        requester.OnReply(1);                           // in time
        requester.Send(2);                              // never answered
        std::this_thread::sleep_for(250ms);             // past the 100 ms timeout
        requester.OnReply(2);                           // too late: ignored
        requester.Stop();
        cout << "Requester: " << requester.Replies() << " reply, " << requester.Timeouts()
             << " timeout (expected 1 and 1)" << endl;
    }
}
