/// @file
/// @brief The app-wide error and log hooks: one place to see every recoverable
/// error the library reports, and every line it logs.
///
/// - **Error handler (dmq::SetErrorHandler()):** a plain function pointer that
///   gets a dmq::ErrorEvent (source, code, aux, id, seq, name) for each
///   recoverable error across the library: a thread queue drop, a post to a
///   thread that isn't running, a failed remote send, a timer falling behind...
///   It runs on the thread that hit the error, outside the library's locks.
///   Keep it short; count or rate-limit rather than log every event.
/// - **Log handler (dmq::SetLogHandler()):** every DMQ_LOG_* line, from the
///   library and the application alike, goes to it: route lines to a UART,
///   syslog, a file or dmq-spy. GetLogHandler() returns the current one, so a
///   new handler can chain to it.
/// - **Set both once, at startup**, before any thread is created. This sample
///   swaps them in and puts the previous ones back only because it runs inside
///   the test app, which installs its own (test/main.cpp).
///
/// Per-subsystem signals report the same errors locally, alongside the hook:
/// DataBus::SubscribeError() gives (topic, DelegateError) for one DataBus,
/// Thread::SetDroppedHandler() a queue's drops. The global hook sees them all.

#include "ErrorHandling.h"
#include "delegate-mq/DelegateMQ.h"
#include <atomic>
#include <chrono>
#include <cstring>
#include <iostream>
#include <thread>

using namespace dmq;
using namespace dmq::os;
using namespace std;
using namespace std::chrono_literals;

namespace Example
{
    namespace
    {
        constexpr const char* WORKER = "ErrHandlingWorker";     // the thread this sample breaks
        constexpr const char* TAG = "ErrorHandling";            // its log tag

        // The handlers that were set before this sample's (the test app's)
        std::atomic<dmq::ErrorHandler> s_prevError{ nullptr };
        std::atomic<dmq::LogHandler> s_prevLog{ nullptr };

        std::atomic<int> s_dropped{ 0 };
        std::atomic<int> s_notRunning{ 0 };
        std::atomic<int> s_warnLines{ 0 };
        std::atomic<bool> s_blocked{ false };
        std::atomic<bool> s_release{ false };

        // The error handler: on whichever thread reported the error
        void OnError(const dmq::ErrorEvent& e)
        {
            const bool mine = e.source == ErrorSource::THREAD &&
                e.name != nullptr && std::strcmp(e.name, WORKER) == 0;
            if (!mine) {
                // Another thread's error (the test app's timer, say): hand it
                // to the handler that was there before. An application with one
                // handler wouldn't need this
                if (dmq::ErrorHandler prev = s_prevError.load())
                    prev(e);
                return;
            }

            if (e.code == static_cast<int>(ThreadError::QUEUE_DROPPED))
                s_dropped++;
            else if (e.code == static_cast<int>(ThreadError::NOT_RUNNING))
                s_notRunning++;

            // e.name is valid only during this call: log it, or copy it
            DMQ_LOG_WRN(TAG, "%s code=%d aux=%d id=%u seq=%u name=%s",
                        dmq::ErrorSourceName(e.source), e.code, e.aux,
                        static_cast<unsigned>(e.id), static_cast<unsigned>(e.seq),
                        e.name ? e.name : "");
        }

        // The log handler: every DMQ_LOG_* line, on the thread that logged it
        void OnLog(dmq::LogLevel level, const char* tag, const char* msg)
        {
            if (level == dmq::LogLevel::WRN && std::strcmp(tag, TAG) == 0)
                s_warnLines++;

            // Chain to the previous handler, so the line is still printed
            if (dmq::LogHandler prev = s_prevLog.load())
                prev(level, tag, msg);
        }

        void Block()                // on the worker: holds it until released
        {
            s_blocked = true;
            const auto giveUp = std::chrono::steady_clock::now() + 1s;
            while (!s_release.load() && std::chrono::steady_clock::now() < giveUp)
                std::this_thread::yield();
        }

        void Work(int /*item*/) {}  // on the worker
    }

    bool ErrorHandlingExample()
    {
        s_dropped = 0;
        s_notRunning = 0;
        s_warnLines = 0;
        s_blocked = false;
        s_release = false;

        // In an application: SetErrorHandler()/SetLogHandler() once in main(),
        // nothing to save or restore. Here: save the test app's, put them back
        // on return (the previous ones are stored first, so OnError and OnLog
        // can chain to them from the moment they are installed)
        s_prevError = dmq::GetErrorHandler();
        s_prevLog = dmq::GetLogHandler();
        dmq::SetErrorHandler(&OnError);
        dmq::SetLogHandler(&OnLog);
        struct Restore
        {
            ~Restore()
            {
                dmq::SetErrorHandler(s_prevError.load());
                dmq::SetLogHandler(s_prevLog.load());
            }
        } restore;

        // 1. A full queue under FullPolicy::DROP: THREAD/QUEUE_DROPPED, aux = depth
        Thread worker(WORKER, 2, FullPolicy::DROP);
        worker.CreateThread();
        MakeDelegate(&Block, worker)();
        const auto giveUp = std::chrono::steady_clock::now() + 1s;
        while (!s_blocked.load() && std::chrono::steady_clock::now() < giveUp)
            std::this_thread::yield();

        auto work = MakeDelegate(&Work, worker);
        for (int i = 0; i < 5; i++)
            work(i);                // 2 fit in the queue, 3 are dropped (reported)

        s_release = true;
        worker.ExitThread();        // runs the 2 queued

        // 2. A post to a thread that has exited: THREAD/NOT_RUNNING. The call
        // isn't run; a timer or Signal still connected to a stopped thread
        // hits this
        work(99);

        const bool logged = dmq::LOG_LEVEL < 2 || s_warnLines.load() > 0;     // DMQ_LOG_WRN compiled in?
        const bool ok = s_dropped.load() > 0 && s_notRunning.load() == 1 && logged;
        cout << "[ErrorHandling] " << s_dropped << " QUEUE_DROPPED, " << s_notRunning
             << " NOT_RUNNING reported; " << s_warnLines << " warning lines captured"
             << (ok ? "" : " (FAILED)") << endl;
        return ok;
    }
}
