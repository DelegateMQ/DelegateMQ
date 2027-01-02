#include "delegate-mq/DelegateMQ.h"
#include "UnitTestCommon.h"
#include "delegate-mq/extras/util/DuplicateFilter.h"
#include <chrono>
#include <iostream>

using namespace dmq::util;
using namespace std::chrono_literals;

// A repeated sequence number on the same sender and id is a duplicate; the
// first sighting is not.
static void DuplicateFilter_SameSeq_SecondIsDuplicate()
{
    DuplicateFilter f(1000ms);
    const dmq::TimePoint t0 = dmq::Clock::now();
    DMQ_ASSERT_TRUE(!f.Check(1, 10, 5, t0).duplicate);
    DMQ_ASSERT_TRUE(f.Check(1, 10, 5, t0 + 10ms).duplicate);
    DMQ_ASSERT_TRUE(!f.Check(1, 10, 6, t0 + 20ms).duplicate);
    std::cout << "DuplicateFilter_SameSeq_SecondIsDuplicate() complete!" << std::endl;
}

// The key is (node ID, remote ID): the same number from another sender or on
// another id is a different message.
static void DuplicateFilter_KeyedOnNodeAndId()
{
    DuplicateFilter f(1000ms);
    const dmq::TimePoint t0 = dmq::Clock::now();
    DMQ_ASSERT_TRUE(!f.Check(1, 10, 5, t0).duplicate);
    DMQ_ASSERT_TRUE(!f.Check(2, 10, 5, t0).duplicate);    // other sender
    DMQ_ASSERT_TRUE(!f.Check(1, 11, 5, t0).duplicate);    // other id
    DMQ_ASSERT_TRUE(f.Check(2, 10, 5, t0 + 1ms).duplicate);
    std::cout << "DuplicateFilter_KeyedOnNodeAndId() complete!" << std::endl;
}

// Past the expiry window a repeat is a restarted sender's new message.
static void DuplicateFilter_Expired_NotDuplicate()
{
    DuplicateFilter f(100ms);
    const dmq::TimePoint t0 = dmq::Clock::now();
    DMQ_ASSERT_TRUE(!f.Check(1, 10, 5, t0).duplicate);
    DMQ_ASSERT_TRUE(!f.Check(1, 10, 5, t0 + 150ms).duplicate);
    // Recorded again as new: a retry of that one is caught
    DMQ_ASSERT_TRUE(f.Check(1, 10, 5, t0 + 160ms).duplicate);
    std::cout << "DuplicateFilter_Expired_NotDuplicate() complete!" << std::endl;
}

// Zero expiry turns the filter off: nothing is recorded.
static void DuplicateFilter_ZeroExpiry_Off()
{
    DuplicateFilter f(dmq::Duration::zero());
    const dmq::TimePoint t0 = dmq::Clock::now();
    DMQ_ASSERT_TRUE(!f.Check(1, 10, 5, t0).duplicate);
    DMQ_ASSERT_TRUE(!f.Check(1, 10, 5, t0).duplicate);
    f.SetExpiry(1000ms);
    DMQ_ASSERT_TRUE(f.GetExpiry() == dmq::Duration(1000ms));
    DMQ_ASSERT_TRUE(!f.Check(1, 10, 5, t0 + 1ms).duplicate);
    DMQ_ASSERT_TRUE(f.Check(1, 10, 5, t0 + 2ms).duplicate);
    std::cout << "DuplicateFilter_ZeroExpiry_Off() complete!" << std::endl;
}

// The 16-bit number wraps: the next message is new, a retry from before the
// wrap is still caught.
static void DuplicateFilter_SeqWraps()
{
    DuplicateFilter f(1000ms);
    const dmq::TimePoint t0 = dmq::Clock::now();
    DMQ_ASSERT_TRUE(!f.Check(1, 10, 0xFFFF, t0).duplicate);
    DMQ_ASSERT_TRUE(!f.Check(1, 10, 0x0000, t0 + 1ms).duplicate);
    DMQ_ASSERT_TRUE(f.Check(1, 10, 0xFFFF, t0 + 2ms).duplicate);
    DMQ_ASSERT_TRUE(f.Check(1, 10, 0x0000, t0 + 3ms).duplicate);
    std::cout << "DuplicateFilter_SeqWraps() complete!" << std::endl;
}

// Only the last SEQ_HISTORY_SIZE numbers per key are remembered.
static void DuplicateFilter_HistorySize()
{
    DuplicateFilter f(10s);
    const dmq::TimePoint t0 = dmq::Clock::now();
    for (uint16_t s = 0; s <= dmq::SEQ_HISTORY_SIZE; ++s)
        DMQ_ASSERT_TRUE(!f.Check(1, 10, s, t0).duplicate);
    DMQ_ASSERT_TRUE(!f.Check(1, 10, 0, t0).duplicate);    // pushed out
    DMQ_ASSERT_TRUE(f.Check(1, 10, static_cast<uint16_t>(dmq::SEQ_HISTORY_SIZE), t0).duplicate);
    std::cout << "DuplicateFilter_HistorySize() complete!" << std::endl;
}

// A full table drops the least recently heard history, and says so only when
// that one was still live.
static void DuplicateFilter_FullTable_ReportsLiveEviction()
{
    DuplicateFilter f(1000ms);
    const dmq::TimePoint t0 = dmq::Clock::now();
    for (size_t i = 0; i < dmq::SEQ_HISTORY_MAX_KEYS; ++i)
        DMQ_ASSERT_TRUE(!f.Check(1, static_cast<dmq::DelegateRemoteId>(100 + i), 1, t0).evicted);

    // Live: reported
    DuplicateFilter::Result r = f.Check(2, 1, 1, t0 + 1ms);
    DMQ_ASSERT_TRUE(r.evicted && !r.duplicate);

    // All expired: dropped quietly
    f.Clear();
    for (size_t i = 0; i < dmq::SEQ_HISTORY_MAX_KEYS; ++i)
        (void)f.Check(1, static_cast<dmq::DelegateRemoteId>(100 + i), 1, t0);
    r = f.Check(2, 1, 1, t0 + 2000ms);
    DMQ_ASSERT_TRUE(!r.evicted);
    std::cout << "DuplicateFilter_FullTable_ReportsLiveEviction() complete!" << std::endl;
}

void DuplicateFilterTests()
{
    DuplicateFilter_SameSeq_SecondIsDuplicate();
    DuplicateFilter_KeyedOnNodeAndId();
    DuplicateFilter_Expired_NotDuplicate();
    DuplicateFilter_ZeroExpiry_Off();
    DuplicateFilter_SeqWraps();
    DuplicateFilter_HistorySize();
    DuplicateFilter_FullTable_ReportsLiveEviction();
    std::cout << "DuplicateFilterTests() complete!" << std::endl;
}
