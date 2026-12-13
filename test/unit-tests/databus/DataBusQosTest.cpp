#include "delegate-mq/DelegateMQ.h"
#include <iostream>
#include <string>
#include <thread>
#include <chrono>
#include <stdexcept>
#include <atomic>
#include <condition_variable>
#include <mutex>

#if defined(DMQ_DATABUS)

using namespace dmq;
using namespace dmq::databus;

namespace {
    // A type whose move constructor can be made to throw exactly once, used to
    // verify that InternalPublish's in-place LVC slot reuse recovers cleanly
    // instead of leaving corrupted shared state (see DataBus.h InternalPublish
    // exception-safety fix).
    struct ThrowOnMoveOnce {
        int value;
        static bool shouldThrow;

        ThrowOnMoveOnce() : value(0) {}
        explicit ThrowOnMoveOnce(int v) : value(v) {}
        ThrowOnMoveOnce(const ThrowOnMoveOnce& other) : value(other.value) {}
        ThrowOnMoveOnce(ThrowOnMoveOnce&& other) {
            if (shouldThrow) {
                shouldThrow = false;
                throw std::runtime_error("ThrowOnMoveOnce");
            }
            value = other.value;
        }
    };
    bool ThrowOnMoveOnce::shouldThrow = false;
}

int DataBusQosTestMain() {
    std::cout << "Starting DataBusQosTest..." << std::endl;

    // 1. Test Last Value Cache (LVC)
    {
        std::cout << "Testing LVC..." << std::endl;
        DataBus::ResetForTesting();
        
        // Use the new explicit method to enable LVC for a topic
        DataBus::LastValueCache("status", true);

        // Publish before the "real" subscriber
        DataBus::Publish<int>("status", 10);
        
        // Subscribe WITH LVC
        int receivedLvc = 0;
        {
            QoS qos;
            qos.lastValueCache = true;
            auto conn = DataBus::Subscribe<int>("status", [&](int val) {
                receivedLvc = val;
            }, nullptr, qos);
            
            DMQ_ASSERT_TRUE(receivedLvc == 10); // Should receive the cached value immediately
        }
        
        // Subscribe WITHOUT LVC
        int receivedNoLvc = 0;
        {
            auto conn = DataBus::Subscribe<int>("status", [&](int val) {
                receivedNoLvc = val;
            });
            DMQ_ASSERT_TRUE(receivedNoLvc == 0); // Should NOT receive the cached value
        }
    }

    // 1b. Test LVC exception safety: a throwing move constructor during the
    // in-place slot reuse must not corrupt the cache (regression test for the
    // DataBus.h InternalPublish LVC exception-safety fix).
    {
        std::cout << "Testing LVC exception safety..." << std::endl;
        DataBus::ResetForTesting();
        DataBus::LastValueCache("throwtopic", true);

        // First publish: no cached entry yet, goes through the "first publish"
        // allocation path, not the in-place reuse path.
        DataBus::Publish<ThrowOnMoveOnce>("throwtopic", ThrowOnMoveOnce(1));

        // Second publish hits the in-place reuse path. Force the move
        // constructor to throw during reconstruction into the cached slot.
        ThrowOnMoveOnce::shouldThrow = true;
        bool caught = false;
        try {
            DataBus::Publish<ThrowOnMoveOnce>("throwtopic", ThrowOnMoveOnce(2));
        }
        catch (const std::runtime_error&) {
            caught = true;
        }
        DMQ_ASSERT_TRUE(caught);

        // The cache slot must still be in a valid state: a subsequent publish
        // (which no longer throws) must succeed and be observable.
        DataBus::Publish<ThrowOnMoveOnce>("throwtopic", ThrowOnMoveOnce(3));

        int receivedValue = -1;
        {
            QoS qos;
            qos.lastValueCache = true;
            auto conn = DataBus::Subscribe<ThrowOnMoveOnce>("throwtopic", [&](const ThrowOnMoveOnce& v) {
                receivedValue = v.value;
            }, nullptr, qos);
            DMQ_ASSERT_TRUE(receivedValue == 3);
        }
    }

    // 2. Test Topic Filtering
    {
        std::cout << "Testing Filtering..." << std::endl;
        DataBus::ResetForTesting();

        int lastLowValue = 0;
        auto conn = DataBus::SubscribeFilter<int>("sensor", 
            [&](int val) { lastLowValue = val; },
            [](int val) { return val < 50; } // Only values < 50
        );

        DataBus::Publish<int>("sensor", 30);
        DMQ_ASSERT_TRUE(lastLowValue == 30);

        DataBus::Publish<int>("sensor", 70);
        DMQ_ASSERT_TRUE(lastLowValue == 30); // Should still be 30, 70 was filtered out

        DataBus::Publish<int>("sensor", 10);
        DMQ_ASSERT_TRUE(lastLowValue == 10);
    }

    // 3. Test Lifespan QoS
    {
        std::cout << "Testing Lifespan..." << std::endl;
        DataBus::ResetForTesting();

        // Use the new explicit method to enable LVC for a topic
        DataBus::LastValueCache("lvc/topic", true);

        DataBus::Publish<int>("lvc/topic", 42);

        // 3a. Within lifespan: LVC should be delivered
        {
            int received = 0;
            QoS qos;
            qos.lastValueCache = true;
            qos.lifespan = std::chrono::milliseconds(500);
            auto conn = DataBus::Subscribe<int>("lvc/topic", [&](int val) {
                received = val;
            }, nullptr, qos);
            DMQ_ASSERT_TRUE(received == 42);
        }

        // 3b. Without lifespan: LVC is always delivered regardless of age
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
            int received = 0;
            QoS qos;
            qos.lastValueCache = true;
            // no lifespan set
            auto conn = DataBus::Subscribe<int>("lvc/topic", [&](int val) {
                received = val;
            }, nullptr, qos);
            DMQ_ASSERT_TRUE(received == 42);
        }

        // 3c. Past lifespan: LVC should NOT be delivered
        {
            int received = 0;
            QoS qos;
            qos.lastValueCache = true;
            qos.lifespan = std::chrono::milliseconds(10); // already expired (we slept 60ms above)
            auto conn = DataBus::Subscribe<int>("lvc/topic", [&](int val) {
                received = val;
            }, nullptr, qos);
            DMQ_ASSERT_TRUE(received == 0);
        }

        // 3d. Fresh publish resets the timestamp; new subscriber within lifespan receives it
        {
            DataBus::Publish<int>("lvc/topic", 99);
            int received = 0;
            QoS qos;
            qos.lastValueCache = true;
            qos.lifespan = std::chrono::milliseconds(500);
            auto conn = DataBus::Subscribe<int>("lvc/topic", [&](int val) {
                received = val;
            }, nullptr, qos);
            DMQ_ASSERT_TRUE(received == 99);
        }
    }

    // 4. Test Min Separation QoS
    {
        std::cout << "Testing Min Separation..." << std::endl;
        DataBus::ResetForTesting();

        // 4a. Rapid publishes are throttled: only the first gets through
        {
            int deliveryCount = 0;
            QoS qos;
            qos.minSeparation = std::chrono::milliseconds(100);
            auto conn = DataBus::Subscribe<int>("fast/topic", [&](int) {
                deliveryCount++;
            }, nullptr, qos);

            for (int i = 0; i < 5; i++) {
                DataBus::Publish<int>("fast/topic", i);
            }
            DMQ_ASSERT_TRUE(deliveryCount == 1);
        }

        // 4b. After minSeparation elapses, the next publish goes through
        {
            int deliveryCount = 0;
            QoS qos;
            qos.minSeparation = std::chrono::milliseconds(50);
            auto conn = DataBus::Subscribe<int>("rate/topic", [&](int) {
                deliveryCount++;
            }, nullptr, qos);

            DataBus::Publish<int>("rate/topic", 1); // passes
            DMQ_ASSERT_TRUE(deliveryCount == 1);

            DataBus::Publish<int>("rate/topic", 2); // dropped, too soon
            DMQ_ASSERT_TRUE(deliveryCount == 1);

            std::this_thread::sleep_for(std::chrono::milliseconds(100));

            DataBus::Publish<int>("rate/topic", 3); // passes, enough time elapsed
            DMQ_ASSERT_TRUE(deliveryCount == 2);

            DataBus::Publish<int>("rate/topic", 4); // dropped, too soon
            DMQ_ASSERT_TRUE(deliveryCount == 2);
        }

        // 4b2. A message the filter rejects doesn't start a minSeparation window
        {
            int deliveryCount = 0;
            QoS qos;
            qos.minSeparation = std::chrono::milliseconds(100);
            auto conn = DataBus::SubscribeFilter<int>("filtered/rate", [&](int) {
                deliveryCount++;
            }, [](int v) { return v > 0; }, nullptr, qos);

            DataBus::Publish<int>("filtered/rate", -1); // rejected by the filter
            DataBus::Publish<int>("filtered/rate", 1);  // passes: nothing delivered yet
            DMQ_ASSERT_TRUE(deliveryCount == 1);
            DataBus::Publish<int>("filtered/rate", 2);  // dropped, too soon
            DMQ_ASSERT_TRUE(deliveryCount == 1);
        }

        // 4c. Each subscriber has an independent rate limit
        {
            DataBus::ResetForTesting();
            int throttledCount = 0;
            int unthrottledCount = 0;

            QoS slowQos;
            slowQos.minSeparation = std::chrono::milliseconds(200);

            auto conn1 = DataBus::Subscribe<int>("shared/topic", [&](int) {
                throttledCount++;
            }, nullptr, slowQos);

            auto conn2 = DataBus::Subscribe<int>("shared/topic", [&](int) {
                unthrottledCount++;
            }); // no rate limit

            DataBus::Publish<int>("shared/topic", 1);
            DataBus::Publish<int>("shared/topic", 2);
            DataBus::Publish<int>("shared/topic", 3);

            DMQ_ASSERT_TRUE(throttledCount == 1);   // only first got through
            DMQ_ASSERT_TRUE(unthrottledCount == 3); // all got through
        }

        // 4d. Min separation with LVC: the LVC delivery counts as the first delivery,
        //     so an immediate publish afterwards is throttled
        {
            DataBus::ResetForTesting();

            // Use the new explicit method to enable LVC for a topic
            DataBus::LastValueCache("lvc/fast", true);

            DataBus::Publish<int>("lvc/fast", 99);

            int deliveryCount = 0;
            QoS qos;
            qos.lastValueCache = true;
            qos.minSeparation = std::chrono::milliseconds(100);
            auto conn = DataBus::Subscribe<int>("lvc/fast", [&](int) {
                deliveryCount++;
            }, nullptr, qos);

            DMQ_ASSERT_TRUE(deliveryCount == 1); // LVC delivery went through

            DataBus::Publish<int>("lvc/fast", 100); // dropped: minSeparation not elapsed
            DMQ_ASSERT_TRUE(deliveryCount == 1);
        }
    }

    // 5. Test DataBus::SubscribeLatest (KEEP_LAST(1) latest-value-only async delivery)
#if !defined(DMQ_THREAD_NONE)
    {
        std::cout << "Testing SubscribeLatest..." << std::endl;

        // 5a. Burst then go quiet: subscriber always receives the final value
        //     (never left stuck on a stale value, unlike minSeparation).
        {
            DataBus::ResetForTesting();
            dmq::os::Thread worker("CoalesceWorker");
            DMQ_ASSERT_TRUE(worker.CreateThread());

            std::mutex mtx;
            std::condition_variable cv;
            bool blocked = false;
            bool release = false;
            MakeDelegate([&] {
                std::unique_lock<std::mutex> lk(mtx);
                blocked = true;
                cv.notify_all();
                cv.wait(lk, [&] { return release; });
            }, worker)();
            {
                std::unique_lock<std::mutex> lk(mtx);
                cv.wait(lk, [&] { return blocked; });
            }

            std::atomic<int> deliveries{0};
            std::atomic<int> lastVal{0};
            auto conn = DataBus::SubscribeLatest<int>("sensor/fast", [&](int v) {
                lastVal.store(v);
                deliveries.fetch_add(1);
            }, worker);

            for (int i = 1; i <= 50; ++i)
                DataBus::Publish<int>("sensor/fast", i);

            {
                std::lock_guard<std::mutex> lk(mtx);
                release = true;
            }
            cv.notify_all();

            worker.ExitThread(); // drains queue
            DMQ_ASSERT_TRUE(deliveries.load() == 1);
            DMQ_ASSERT_TRUE(lastVal.load() == 50);
        }

        // 5b. SubscribeLatest + LVC: cached value is delivered asynchronously on worker thread.
        {
            DataBus::ResetForTesting();
            DataBus::LastValueCache("sensor/lvc_coalesce", true);
            DataBus::Publish<int>("sensor/lvc_coalesce", 77);

            dmq::os::Thread worker("CoalesceLvc");
            DMQ_ASSERT_TRUE(worker.CreateThread());

            std::atomic<int> received{0};
            QoS qos;
            qos.lastValueCache = true;
            auto conn = DataBus::SubscribeLatest<int>("sensor/lvc_coalesce", [&](int v) {
                received.store(v);
            }, worker, qos);

            worker.ExitThread();
            DMQ_ASSERT_TRUE(received.load() == 77);
        }

        // 5c. Direct LatestDelegate connected to DataBus::Subscribe exposes overwrite count.
        {
            DataBus::ResetForTesting();
            dmq::os::Thread worker("CoalesceCount");
            DMQ_ASSERT_TRUE(worker.CreateThread());

            std::mutex mtx;
            std::condition_variable cv;
            bool blocked = false;
            bool release = false;
            MakeDelegate([&] {
                std::unique_lock<std::mutex> lk(mtx);
                blocked = true;
                cv.notify_all();
                cv.wait(lk, [&] { return release; });
            }, worker)();
            {
                std::unique_lock<std::mutex> lk(mtx);
                cv.wait(lk, [&] { return blocked; });
            }

            std::atomic<int> lastVal{0};
            auto latest = dmq::xmake_shared<dmq::util::LatestDelegate<void(const int&)>>(
                [&](const int& v) { lastVal.store(v); }, worker);
            auto conn = DataBus::Subscribe<int>(
                "sensor/counted",
                dmq::DelegateMember<dmq::util::LatestDelegate<void(const int&)>, void(const int&)>(
                    latest, &dmq::util::LatestDelegate<void(const int&)>::operator()));

            for (int i = 1; i <= 10; ++i)
                DataBus::Publish<int>("sensor/counted", i);

            DMQ_ASSERT_TRUE(latest->GetOverwrittenCount() == 9);

            {
                std::lock_guard<std::mutex> lk(mtx);
                release = true;
            }
            cv.notify_all();
            worker.ExitThread();
            DMQ_ASSERT_TRUE(lastVal.load() == 10);
        }

        // 5d. Disconnect cancels queued coalesced delivery that has not started.
        {
            DataBus::ResetForTesting();
            dmq::os::Thread worker("CoalesceCancel");
            DMQ_ASSERT_TRUE(worker.CreateThread());

            std::mutex mtx;
            std::condition_variable cv;
            bool blocked = false;
            bool release = false;
            MakeDelegate([&] {
                std::unique_lock<std::mutex> lk(mtx);
                blocked = true;
                cv.notify_all();
                cv.wait(lk, [&] { return release; });
            }, worker)();
            {
                std::unique_lock<std::mutex> lk(mtx);
                cv.wait(lk, [&] { return blocked; });
            }

            std::atomic<int> called{0};
            {
                auto conn = DataBus::SubscribeLatest<int>("sensor/cancel", [&](int) {
                    called.fetch_add(1);
                }, worker);
                DataBus::Publish<int>("sensor/cancel", 999);
            } // unsubscribes before worker unblocks

            {
                std::lock_guard<std::mutex> lk(mtx);
                release = true;
            }
            cv.notify_all();
            worker.ExitThread();
            DMQ_ASSERT_TRUE(called.load() == 0);
        }
    }
#endif

    std::cout << "DataBusQosTest PASSED!" << std::endl;
    return 0;
}

#else

int DataBusQosTestMain() {
    return 0;
}

#endif
