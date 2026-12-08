/// @file SpscRingTests.cpp
/// @brief dmq::util::SpscRing on the desktop: single-threaded behavior, and a
/// producer thread against a consumer thread (run under ThreadSanitizer in the
/// Linux suite). The interrupt-to-main-loop path is tested on real interrupts
/// by the bare-metal/qemu sample.

#include "delegate-mq/DelegateMQ.h"
#include "UnitTestCommon.h"
#include <atomic>
#include <cstdint>
#include <iostream>
#include <thread>

using namespace dmq::util;

namespace {

struct Sample { uint32_t seq; int16_t value; };

void SpscRing_PushPop_FifoOrder()
{
    SpscRing<int, 8> ring;
    DMQ_ASSERT_TRUE(ring.Empty() && ring.Size() == 0 && ring.Capacity() == 8);
    for (int i = 0; i < 5; i++)
        DMQ_ASSERT_TRUE(ring.Push(i));
    DMQ_ASSERT_TRUE(ring.Size() == 5);
    int v = -1;
    for (int i = 0; i < 5; i++) {
        DMQ_ASSERT_TRUE(ring.Pop(v));
        DMQ_ASSERT_TRUE(v == i);
    }
    DMQ_ASSERT_TRUE(!ring.Pop(v) && v == 4);        // empty: unchanged
    std::cout << "SpscRing_PushPop_FifoOrder() complete!" << std::endl;
}

void SpscRing_Full_DropsAndCounts()
{
    SpscRing<int, 4> ring;
    for (int i = 0; i < 4; i++)
        DMQ_ASSERT_TRUE(ring.Push(i));
    DMQ_ASSERT_TRUE(ring.Full());
    DMQ_ASSERT_TRUE(!ring.Push(99));
    DMQ_ASSERT_TRUE(ring.GetDroppedCount() == 1);
    int v = 0;
    DMQ_ASSERT_TRUE(ring.Pop(v) && v == 0);         // the oldest kept, the newest dropped
    DMQ_ASSERT_TRUE(ring.Push(4));
    const int vals[3] = { 5, 6, 7 };
    DMQ_ASSERT_TRUE(ring.PushN(vals, 3) == 0);
    DMQ_ASSERT_TRUE(ring.GetDroppedCount() == 4);
    ring.Reset();
    DMQ_ASSERT_TRUE(ring.Empty() && ring.GetDroppedCount() == 0);
    // Zero counts: nothing taken, nothing dropped, no pointer used
    DMQ_ASSERT_TRUE(ring.PushN(nullptr, 0) == 0 && ring.PopN(nullptr, 0) == 0);
    DMQ_ASSERT_TRUE(ring.Empty() && ring.GetDroppedCount() == 0);
    // An element type aligned more strictly than the index padding
    SpscRing<double, 4> doubles;
    const double d = 1.5;
    double got = 0;
    DMQ_ASSERT_TRUE(doubles.Push(d) && doubles.Pop(got) && got == 1.5);
    std::cout << "SpscRing_Full_DropsAndCounts() complete!" << std::endl;
}

// Bulk copies across the wrap point, many times round (index wrap-safety)
void SpscRing_BulkAcrossWrap_InOrder()
{
    SpscRing<Sample, 16> ring;
    uint32_t next = 0, expect = 0;
    Sample in[11], out[11];
    for (int round = 0; round < 1000; round++) {
        for (auto& s : in) s = Sample{ next++, static_cast<int16_t>(next) };
        DMQ_ASSERT_TRUE(ring.PushN(in, 11) == 11);
        const size_t n = ring.PopN(out, 11);
        DMQ_ASSERT_TRUE(n == 11);
        for (size_t i = 0; i < n; i++)
            DMQ_ASSERT_TRUE(out[i].seq == expect++);
    }
    // A partial bulk push: as many as fit
    DMQ_ASSERT_TRUE(ring.PushN(in, 11) == 11);
    DMQ_ASSERT_TRUE(ring.PushN(in, 11) == 5);
    DMQ_ASSERT_TRUE(ring.GetDroppedCount() == 6);
    DMQ_ASSERT_TRUE(ring.PopN(out, 3) == 3);        // fewer than waiting
    DMQ_ASSERT_TRUE(ring.Size() == 13);
    std::cout << "SpscRing_BulkAcrossWrap_InOrder() complete!" << std::endl;
}

// A producer thread and a consumer thread: every value arrives once, in
// order, or is counted as dropped
void SpscRing_TwoThreads_InOrderNoneLost()
{
    static SpscRing<uint32_t, 256> ring;
    ring.Reset();
    constexpr uint32_t COUNT = 500000;
    std::atomic<bool> done{ false };
    uint32_t pushed = 0;

    std::thread producer([&] {
        uint32_t block[7];
        uint32_t seq = 0;
        while (seq < COUNT) {
            if (seq % 3 == 0) {
                if (ring.Push(seq)) { seq++; pushed++; }
                else std::this_thread::yield();
            } else {
                uint32_t n = 0;
                for (; n < 7 && seq + n < COUNT; n++) block[n] = seq + n;
                const size_t took = ring.PushN(block, n);
                // Values it couldn't take were dropped: re-send them, so
                // the consumer must see every sequence number
                seq += static_cast<uint32_t>(took);
                pushed += static_cast<uint32_t>(took);
                if (took < n) std::this_thread::yield();
            }
        }
        done = true;
    });

    uint32_t expect = 0;
    bool inOrder = true;
    uint32_t out[32];
    while (!done.load() || !ring.Empty()) {
        const size_t n = ring.PopN(out, 32);
        for (size_t i = 0; i < n; i++)
            if (out[i] != expect++) inOrder = false;
        if (n == 0) std::this_thread::yield();
    }
    producer.join();
    DMQ_ASSERT_TRUE(inOrder);
    DMQ_ASSERT_TRUE(expect == COUNT && pushed == COUNT);
    std::cout << "SpscRing_TwoThreads_InOrderNoneLost() complete! (dropped and re-sent "
              << ring.GetDroppedCount() << ")" << std::endl;
}

} // namespace

void SpscRingTests()
{
    SpscRing_PushPop_FifoOrder();
    SpscRing_Full_DropsAndCounts();
    SpscRing_BulkAcrossWrap_InOrder();
    SpscRing_TwoThreads_InOrderNoneLost();
    std::cout << "SpscRingTests() complete!" << std::endl;
}
