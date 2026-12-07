/// @file
/// @brief Demonstrate dmq::Priority::URGENT messages bypassing queued NORMAL work.
///
/// Each async delegate carries a priority tag (NORMAL or URGENT). The thread
/// keeps one FIFO queue per priority and always takes from the URGENT one
/// first, so an URGENT message enqueued while NORMAL messages are waiting is
/// processed next, before any of them. Within a priority, order is FIFO.
///
/// Priority only affects queued messages. A message already being executed cannot
/// be interrupted; the URGENT message runs as soon as the current handler returns.

#include "MessagePriority.h"
#include "delegate-mq/DelegateMQ.h"
#include <iostream>
#include <future>
#include <string>

using namespace dmq;
using namespace dmq::os;
using namespace std;

namespace Example
{
    // Task 1 holds the worker until the queue is set up, so the example's
    // order doesn't depend on timing: started is set once it runs, go releases it
    static std::promise<void>* s_started = nullptr;
    static std::shared_future<void> s_go;

    static void NormalTask(int id)
    {
        cout << "[NORMAL] task " << id << " started\n";
        if (id == 1) {
            s_started->set_value();     // the worker is busy with task 1 now...
            s_go.wait();                // ...until tasks 2-5 and the EMERGENCY are queued
        }
        cout << "[NORMAL] task " << id << " done\n";
    }

    static void EmergencyTask()
    {
        cout << "[URGENT] EMERGENCY handled - jumped ahead of queued NORMAL tasks\n";
    }

    // -------------------------------------------------------------------------
    // MessagePriorityExample
    //
    // Five NORMAL tasks are queued. While task 1 is running, an EMERGENCY
    // (URGENT priority) is posted. The thread takes URGENT messages first, so
    // EMERGENCY runs as soon as task 1 returns, ahead of tasks 2-5 that were
    // queued before it.
    //
    // Expected output:
    //   [NORMAL] task 1 started       <- already running when EMERGENCY arrives
    //   [NORMAL] task 1 done
    //   [URGENT] EMERGENCY handled    <- taken before tasks 2-5
    //   [NORMAL] task 2 started       <- tasks 2-5 then run in the order posted
    //   ...
    // -------------------------------------------------------------------------
    void MessagePriorityExample()
    {
        Thread worker_thread("WorkerThread");
        worker_thread.CreateThread();

        // Both futures are taken before task 1 can run: a promise's members
        // aren't safe to call from two threads at once
        std::promise<void> started, go;
        auto startedFuture = started.get_future();
        s_started = &started;
        s_go = go.get_future().share();

        // Task 1 starts running; tasks 2-5 wait in the NORMAL queue behind it
        for (int i = 1; i <= 5; i++) {
            MakeDelegate(&NormalTask, worker_thread)(i);
            if (i == 1)
                startedFuture.wait();
        }

        // Post the EMERGENCY with URGENT priority: it goes ahead of tasks 2-5
        auto d = MakeDelegate(&EmergencyTask, worker_thread);
        d.SetPriority(Priority::URGENT);
        d();

        go.set_value();                 // let task 1 finish

        // ExitThread() runs the rest of the queue (ExitPolicy::DRAIN), then returns
        worker_thread.ExitThread();
        s_started = nullptr;
        s_go = {};
    }
}
