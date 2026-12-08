#include "delegate-mq/DelegateMQ.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <thread>
#include <vector>

#if !defined(DMQ_THREAD_NONE)

using namespace dmq;
using namespace dmq::os;
using namespace dmq::util;

namespace {

template <typename Pred>
bool WaitFor(Pred pred, std::chrono::milliseconds timeout = std::chrono::milliseconds(2000))
{
    auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return pred();
}

struct SampleMsg {
    int seq = 0;
    int value = 0;
};

struct CopyOnlyMsg {
    int val = 0;
    CopyOnlyMsg() = default;
    explicit CopyOnlyMsg(int v) : val(v) {}
    CopyOnlyMsg(const CopyOnlyMsg&) = default;
    CopyOnlyMsg& operator=(const CopyOnlyMsg&) = default;
    CopyOnlyMsg(CopyOnlyMsg&&) = delete;
    CopyOnlyMsg& operator=(CopyOnlyMsg&&) = delete;
};

static std::atomic<int> g_freeLastVal{0};
static std::atomic<int> g_freeCallCount{0};
static void OnFreeInt(int v)
{
    g_freeLastVal.store(v);
    g_freeCallCount.fetch_add(1);
}

class LatestTarget {
public:
    void OnInt(int v)
    {
        lastVal.store(v);
        calls.fetch_add(1);
    }

    void OnMsgConst(const SampleMsg& m) const
    {
        lastConstSeq.store(m.seq);
        constCalls.fetch_add(1);
    }

    std::atomic<int> lastVal{0};
    std::atomic<int> calls{0};
    mutable std::atomic<int> lastConstSeq{0};
    mutable std::atomic<int> constCalls{0};
};

// Gate to deterministically hold a worker thread busy while producer bursts.
class WorkerGate {
public:
    void PostBlocker(dmq::IThread& thr)
    {
        MakeDelegate(this, &WorkerGate::BlockOnWorker, thr)();
        std::unique_lock<std::mutex> lk(m_mtx);
        m_cv.wait(lk, [&] { return m_entered; });
    }

    void Release()
    {
        {
            std::lock_guard<std::mutex> lk(m_mtx);
            m_release = true;
        }
        m_cv.notify_all();
    }

private:
    void BlockOnWorker()
    {
        std::unique_lock<std::mutex> lk(m_mtx);
        m_entered = true;
        m_cv.notify_all();
        m_cv.wait(lk, [&] { return m_release; });
    }

    std::mutex m_mtx;
    std::condition_variable m_cv;
    bool m_entered = false;
    bool m_release = false;
};

} // namespace

void LatestDelegateTests()
{
    std::cout << "Starting LatestDelegateTests..." << std::endl;

    // ------------------------------------------------------------------
    // 1. Burst coalescing & overwrite counting: 100 values fired while
    //    worker is busy -> 99 overwritten, final value (100) delivered once.
    // ------------------------------------------------------------------
    {
        Thread worker("LatestWorker1");
        DMQ_ASSERT_TRUE(worker.CreateThread());

        WorkerGate gate;
        gate.PostBlocker(worker);

        std::atomic<int> deliveries{0};
        std::atomic<int> lastValue{0};
        auto latest = MakeLatestDelegate<int>([&](int v) {
            lastValue.store(v);
            deliveries.fetch_add(1);
        }, worker);

        DMQ_ASSERT_TRUE(!latest.IsInFlight());
        DMQ_ASSERT_TRUE(!latest.HasPendingValue());
        DMQ_ASSERT_TRUE(latest.GetOverwrittenCount() == 0);

        for (int i = 1; i <= 100; ++i)
            latest(i);

        DMQ_ASSERT_TRUE(latest.IsInFlight());
        DMQ_ASSERT_TRUE(latest.HasPendingValue());
        DMQ_ASSERT_TRUE(latest.GetOverwrittenCount() == 99);

        gate.Release();

        DMQ_ASSERT_TRUE(WaitFor([&] { return deliveries.load() == 1; }));
        DMQ_ASSERT_TRUE(lastValue.load() == 100);
        DMQ_ASSERT_TRUE(!latest.IsInFlight());
        DMQ_ASSERT_TRUE(!latest.HasPendingValue());

        latest.ResetOverwrittenCount();
        DMQ_ASSERT_TRUE(latest.GetOverwrittenCount() == 0);

        worker.ExitThread();
    }

    // ------------------------------------------------------------------
    // 2. Mid-flight coalescing: burst arriving while handler is running
    //    coalesces into one follow-up delivery with the newest value.
    // ------------------------------------------------------------------
    {
        Thread worker("LatestWorker2");
        DMQ_ASSERT_TRUE(worker.CreateThread());

        std::mutex mtx;
        std::condition_variable cv;
        bool inFirstCall = false;
        bool releaseFirst = false;
        std::vector<int> received;

        auto latest = MakeLatestDelegate<const SampleMsg&>([&](const SampleMsg& m) {
            {
                std::lock_guard<std::mutex> lk(mtx);
                received.push_back(m.seq);
            }
            if (m.seq == 1) {
                std::unique_lock<std::mutex> lk(mtx);
                inFirstCall = true;
                cv.notify_all();
                cv.wait(lk, [&] { return releaseFirst; });
            }
        }, worker);

        latest(SampleMsg{ 1, 10 });
        {
            std::unique_lock<std::mutex> lk(mtx);
            cv.wait(lk, [&] { return inFirstCall; });
        }

        // Handler is currently executing seq==1; burst 2..50.
        for (int i = 2; i <= 50; ++i)
            latest(SampleMsg{ i, i * 10 });

        DMQ_ASSERT_TRUE(latest.GetOverwrittenCount() == 48);

        {
            std::lock_guard<std::mutex> lk(mtx);
            releaseFirst = true;
        }
        cv.notify_all();

        DMQ_ASSERT_TRUE(WaitFor([&] {
            std::lock_guard<std::mutex> lk(mtx);
            return received.size() == 2;
        }));
        {
            std::lock_guard<std::mutex> lk(mtx);
            DMQ_ASSERT_TRUE(received[0] == 1);
            DMQ_ASSERT_TRUE(received[1] == 50);
        }

        worker.ExitThread();
    }

    // ------------------------------------------------------------------
    // 3. Cancellation on Clear() and Signal disconnect: queued wake-up
    //    that has not started is skipped.
    // ------------------------------------------------------------------
    {
        Thread worker("LatestWorker3");
        DMQ_ASSERT_TRUE(worker.CreateThread());

        WorkerGate gate;
        gate.PostBlocker(worker);

        std::atomic<int> called{0};
        Signal<void(int)> sig;
        {
            auto conn = sig.Connect(MakeLatestDelegate<int>([&](int) {
                called.fetch_add(1);
            }, worker));
            sig(42);
            sig(43);
        } // ScopedConnection disconnects & destroys the LatestDelegate clone

        gate.Release();
        worker.ExitThread(); // drains queue completely

        DMQ_ASSERT_TRUE(called.load() == 0);
    }

    // ------------------------------------------------------------------
    // 4. FullPolicy::DROP recovery: if the target thread drops the wake-up
    //    message, ~LatestWakeToken clears inFlight so later calls recover.
    // ------------------------------------------------------------------
    {
        Thread worker("LatestDrop", /*maxQueueSize=*/1, FullPolicy::DROP);
        DMQ_ASSERT_TRUE(worker.CreateThread());

        WorkerGate gate;
        gate.PostBlocker(worker);

        // Fill the single queue slot with a dummy task so the next dispatch drops.
        std::atomic<int> dummyRan{0};
        MakeDelegate([&] { dummyRan.fetch_add(1); }, worker)();

        std::atomic<int> delivered{0};
        std::atomic<int> lastVal{0};
        auto latest = MakeLatestDelegate<int>([&](int v) {
            lastVal.store(v);
            delivered.fetch_add(1);
        }, worker);

        // Queue is full -> wake-up is dropped, ~LatestWakeToken resets inFlight.
        latest(10);
        DMQ_ASSERT_TRUE(!latest.IsInFlight());
        DMQ_ASSERT_TRUE(latest.HasPendingValue());

        // Drain the worker, then send a newer value -> must recover and deliver 20.
        gate.Release();
        DMQ_ASSERT_TRUE(WaitFor([&] { return dummyRan.load() == 1; }));

        latest(20);
        DMQ_ASSERT_TRUE(latest.GetOverwrittenCount() == 1);
        DMQ_ASSERT_TRUE(WaitFor([&] { return delivered.load() == 1; }));
        DMQ_ASSERT_TRUE(lastVal.load() == 20);

        worker.ExitThread();
    }

    // ------------------------------------------------------------------
    // 5. Factory overloads, Equal(), Copy/Move independence, CopyOnlyMsg.
    // ------------------------------------------------------------------
    {
        Thread worker("LatestWorker5");
        DMQ_ASSERT_TRUE(worker.CreateThread());

        // Free function
        g_freeLastVal.store(0);
        g_freeCallCount.store(0);
        auto freeDel = MakeLatestDelegate(&OnFreeInt, worker);
        auto freeDel2 = MakeLatestDelegate(&OnFreeInt, worker);
        DMQ_ASSERT_TRUE(freeDel == freeDel2);
        freeDel(77);
        DMQ_ASSERT_TRUE(WaitFor([&] { return g_freeCallCount.load() == 1; }));
        DMQ_ASSERT_TRUE(g_freeLastVal.load() == 77);

        // Raw pointer member & const member
        LatestTarget target;
        auto memDel = MakeLatestDelegate(&target, &LatestTarget::OnInt, worker);
        auto constDel = MakeLatestDelegate(static_cast<const LatestTarget*>(&target),
                                           &LatestTarget::OnMsgConst, worker);
        memDel(88);
        constDel(SampleMsg{ 9, 90 });
        DMQ_ASSERT_TRUE(WaitFor([&] { return target.calls.load() == 1 && target.constCalls.load() == 1; }));
        DMQ_ASSERT_TRUE(target.lastVal.load() == 88);
        DMQ_ASSERT_TRUE(target.lastConstSeq.load() == 9);

        // shared_ptr member (weak_ptr safety on expiry)
        auto spTarget = dmq::xmake_shared<LatestTarget>();
        auto spDel = MakeLatestDelegate(spTarget, &LatestTarget::OnInt, worker);
        spDel(99);
        DMQ_ASSERT_TRUE(WaitFor([&] { return spTarget->calls.load() == 1; }));
        DMQ_ASSERT_TRUE(spTarget->lastVal.load() == 99);

        // Copy independence: clearing copy does not cancel original
        WorkerGate gate;
        gate.PostBlocker(worker);
        LatestDelegate<void(int)> orig(dmq::MakeDelegate(&target, &LatestTarget::OnInt), worker);
        LatestDelegate<void(int)> copy(orig);
        DMQ_ASSERT_TRUE(orig == copy);
        orig(123);
        copy(456);
        copy.Clear();
        DMQ_ASSERT_TRUE(copy.Empty());
        DMQ_ASSERT_TRUE(!orig.Empty());
        gate.Release();
        DMQ_ASSERT_TRUE(WaitFor([&] { return target.calls.load() == 2; }));
        DMQ_ASSERT_TRUE(target.lastVal.load() == 123);

        // Copy-only type (deleted move ctor)
        std::atomic<int> copyOnlyVal{0};
        auto copyOnlyDel = MakeLatestDelegate<const CopyOnlyMsg&>([&](const CopyOnlyMsg& m) {
            copyOnlyVal.store(m.val);
        }, worker);
        copyOnlyDel(CopyOnlyMsg(321));
        DMQ_ASSERT_TRUE(WaitFor([&] { return copyOnlyVal.load() == 321; }));

        // UnicastDelegate direct construction
        std::atomic<int> udVal{0};
        UnicastDelegate<void(int)> ud;
        ud = DelegateFunction<void(int)>([&](int v) { udVal.store(v); });
        LatestDelegate<void(int)> fromUd(std::move(ud), worker);
        fromUd(555);
        DMQ_ASSERT_TRUE(WaitFor([&] { return udVal.load() == 555; }));

        worker.ExitThread();
    }

    // ------------------------------------------------------------------
    // 6. Concurrent multi-producer stress: exact accounting
    //    (delivered + overwritten == totalCalls).
    // ------------------------------------------------------------------
    {
        Thread worker("LatestStress");
        DMQ_ASSERT_TRUE(worker.CreateThread());

        std::atomic<uint32_t> delivered{0};
        auto latest = MakeLatestDelegate<int>([&](int) {
            delivered.fetch_add(1);
        }, worker);

        constexpr int NUM_PRODUCERS = 4;
        constexpr int CALLS_PER_PRODUCER = 500;
        std::vector<std::thread> producers;
        for (int p = 0; p < NUM_PRODUCERS; ++p) {
            producers.emplace_back([&, p] {
                for (int i = 0; i < CALLS_PER_PRODUCER; ++i)
                    latest(p * 1000 + i);
            });
        }
        for (auto& t : producers)
            t.join();

        // Drain all queued work cleanly.
        worker.ExitThread();

        const uint32_t total = static_cast<uint32_t>(NUM_PRODUCERS * CALLS_PER_PRODUCER);
        const uint32_t d = delivered.load();
        const uint32_t o = latest.GetOverwrittenCount();
        DMQ_ASSERT_TRUE(d >= 1);
        DMQ_ASSERT_TRUE(d + o == total);
    }

    // ------------------------------------------------------------------
    // 7. DeliverIfEmpty(): accepts initial value only when untouched;
    //    never overwrites or rewinds a value already submitted via operator().
    // ------------------------------------------------------------------
    {
        Thread worker("LatestEmpty");
        DMQ_ASSERT_TRUE(worker.CreateThread());

        // Case A: untouched delegate accepts DeliverIfEmpty once, rejects second.
        {
            WorkerGate gate;
            gate.PostBlocker(worker);

            std::atomic<int> got{0};
            std::atomic<int> calls{0};
            auto latest = MakeLatestDelegate<int>([&](int v) {
                got.store(v);
                calls.fetch_add(1);
            }, worker);

            DMQ_ASSERT_TRUE(latest.DeliverIfEmpty(77));
            DMQ_ASSERT_TRUE(!latest.DeliverIfEmpty(88)); // already populated
            DMQ_ASSERT_TRUE(latest.GetOverwrittenCount() == 0);

            gate.Release();
            DMQ_ASSERT_TRUE(WaitFor([&] { return calls.load() == 1; }));
            DMQ_ASSERT_TRUE(got.load() == 77);
        }

        // Case B: live operator() already arrived -> DeliverIfEmpty is skipped
        // (even after the live value has already been delivered!).
        {
            std::atomic<int> got{0};
            std::atomic<int> calls{0};
            auto latest = MakeLatestDelegate<int>([&](int v) {
                got.store(v);
                calls.fetch_add(1);
            }, worker);

            latest(200);
            DMQ_ASSERT_TRUE(WaitFor([&] { return calls.load() == 1; }));
            DMQ_ASSERT_TRUE(!latest.DeliverIfEmpty(100)); // stale LVC rejected
            DMQ_ASSERT_TRUE(latest.GetOverwrittenCount() == 0);
            DMQ_ASSERT_TRUE(got.load() == 200);
        }

        worker.ExitThread();
    }

    std::cout << "LatestDelegateTests PASSED!" << std::endl;
}

#else

void LatestDelegateTests() {}

#endif
