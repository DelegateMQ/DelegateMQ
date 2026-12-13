#include "delegate-mq/DelegateMQ.h"
#include "UnitTestCommon.h"
#include "delegate-mq/port/os/common/TickConversion.h"
#include "delegate-mq/port/os/nuttx/NuttXTime.h"
#include <chrono>
#include <cstdint>
#include <iostream>
#include <limits>

// detail::DurationToTicks(): the duration-to-ticks conversion every RTOS port
// uses for its timeouts and sleeps (FreeRTOSToTicks(), ThreadXToTicks(),
// ZephyrToTimeout(), CmsisRtos2ToTicks()). Plain C++, so tested here.

using namespace std::chrono;
using dmq::os::detail::DurationToTicks;

static constexpr uint64_t NO_CAP = UINT64_MAX;

static void TickConversion_ZeroAndNegativeAreZero()
{
    DMQ_ASSERT_TRUE(DurationToTicks(milliseconds(0), 1000, NO_CAP) == 0);
    DMQ_ASSERT_TRUE(DurationToTicks(milliseconds(-1), 1000, NO_CAP) == 0);
    DMQ_ASSERT_TRUE(DurationToTicks(nanoseconds(-1), 100, NO_CAP) == 0);
    DMQ_ASSERT_TRUE(DurationToTicks(hours(-5000000), 1000, NO_CAP) == 0);
    std::cout << "TickConversion_ZeroAndNegativeAreZero() complete!" << std::endl;
}

static void TickConversion_RoundsUp()
{
    // Exact multiples
    DMQ_ASSERT_TRUE(DurationToTicks(milliseconds(10), 1000, NO_CAP) == 10);
    DMQ_ASSERT_TRUE(DurationToTicks(milliseconds(20), 100, NO_CAP) == 2);
    // 15 ms at 100 Hz: 2 ticks (20 ms), never 1 (10 ms, shorter than asked)
    DMQ_ASSERT_TRUE(DurationToTicks(milliseconds(15), 100, NO_CAP) == 2);
    // Sub-millisecond and sub-tick: at least one tick, never 0
    DMQ_ASSERT_TRUE(DurationToTicks(microseconds(500), 1000, NO_CAP) == 1);
    DMQ_ASSERT_TRUE(DurationToTicks(nanoseconds(1), 1000, NO_CAP) == 1);
    DMQ_ASSERT_TRUE(DurationToTicks(milliseconds(1), 100, NO_CAP) == 1);
    // A fast tick (32768 Hz, nRF52 Zephyr): 1 ms is 32.768 ticks -> 33
    DMQ_ASSERT_TRUE(DurationToTicks(milliseconds(1), 32768, NO_CAP) == 33);
    // Seconds
    DMQ_ASSERT_TRUE(DurationToTicks(seconds(3), 1000, NO_CAP) == 3000);
    std::cout << "TickConversion_RoundsUp() complete!" << std::endl;
}

static void TickConversion_Saturates()
{
    // At the caller's cap (e.g. just below the kernel's "forever")
    const uint64_t cap = 0xFFFFFFFEu;
    DMQ_ASSERT_TRUE(DurationToTicks(hours(1000), 1000, cap) == 3600000000u);
    DMQ_ASSERT_TRUE(DurationToTicks(hours(2000), 1000, cap) == cap);
    // A 32-bit timeout at a fast tick: 1000 hours at 32768 Hz overflows
    // 32 bits, so it stops at the cap rather than wrapping
    DMQ_ASSERT_TRUE(DurationToTicks(hours(1000), 32768, 0x7FFFFFFFu) == 0x7FFFFFFFu);
    // Huge finite values don't overflow the intermediate microseconds
    DMQ_ASSERT_TRUE(DurationToTicks(hours(5000000), 1000, cap) == cap);
    DMQ_ASSERT_TRUE(DurationToTicks(seconds::max() - seconds(1), 1000, cap) == cap);
    DMQ_ASSERT_TRUE(DurationToTicks(milliseconds::max() - milliseconds(1), 1000000, NO_CAP) == NO_CAP);
    std::cout << "TickConversion_Saturates() complete!" << std::endl;
}

static void TickConversion_ThirtyTwoBitRep()
{
    // std::chrono::hours is a 32-bit int on MSVC and libc++: comparing it
    // against a 32-bit seconds count once overflowed, and 1 s saturated
    DMQ_ASSERT_TRUE(DurationToTicks(duration<int32_t>(1), 1000, NO_CAP) == 1000);
    DMQ_ASSERT_TRUE(DurationToTicks(duration<int32_t, std::milli>(15), 100, NO_CAP) == 2);
    DMQ_ASSERT_TRUE(DurationToTicks(duration<int32_t, std::ratio<3600>>(1000), 1000, NO_CAP) == 3600000000u);
    std::cout << "TickConversion_ThirtyTwoBitRep() complete!" << std::endl;
}

static void TickConversion_FastTickNoEarlySaturation()
{
    // At 10 MHz, us * rate once overflowed 64 bits after 21 days and jumped
    // to the cap: 30 days and 1000 hours must convert exactly
    DMQ_ASSERT_TRUE(DurationToTicks(hours(24 * 30), 10000000, NO_CAP) == 25920000000000ull);
    DMQ_ASSERT_TRUE(DurationToTicks(hours(1000), 10000000, NO_CAP) == 36000000000000ull);
    DMQ_ASSERT_TRUE(DurationToTicks(hours(1000) + microseconds(1), 10000000, NO_CAP) == 36000000000010ull);
    // The cap still holds exactly at the boundary
    DMQ_ASSERT_TRUE(DurationToTicks(seconds(10), 1000, 10000) == 10000);
    DMQ_ASSERT_TRUE(DurationToTicks(seconds(10) + microseconds(1), 1000, 10000) == 10000);
    DMQ_ASSERT_TRUE(DurationToTicks(seconds(9) + microseconds(1), 1000, 10000) == 9001);
    std::cout << "TickConversion_FastTickNoEarlySaturation() complete!" << std::endl;
}

// NuttXAddToDeadline() for each width and signedness NuttX's time_t has had
template<typename Sec>
struct TestTimeSpec { Sec tv_sec; long tv_nsec; };

template<typename Sec>
static void NuttXDeadline_Check()
{
    using dmq::os::detail::NuttXAddToDeadline;
    constexpr Sec MAX_SEC = (std::numeric_limits<Sec>::max)() - 1;
    // Zero adds nothing (this saturated to "forever" with an unsigned 64-bit time_t)
    TestTimeSpec<Sec> ts{ static_cast<Sec>(1700000000), 500 };
    NuttXAddToDeadline(ts, milliseconds(0));
    DMQ_ASSERT_TRUE(ts.tv_sec == static_cast<Sec>(1700000000) && ts.tv_nsec == 500);
    NuttXAddToDeadline(ts, milliseconds(-5));
    DMQ_ASSERT_TRUE(ts.tv_sec == static_cast<Sec>(1700000000) && ts.tv_nsec == 500);
    // Rounded up, with the nanosecond carry
    ts = { static_cast<Sec>(100), 999999999L };
    NuttXAddToDeadline(ts, nanoseconds(2));
    DMQ_ASSERT_TRUE(ts.tv_sec == static_cast<Sec>(101) && ts.tv_nsec == 1);
    ts = { static_cast<Sec>(100), 0 };
    NuttXAddToDeadline(ts, hours(1000));
    DMQ_ASSERT_TRUE(ts.tv_sec == static_cast<Sec>(100 + 3600000) && ts.tv_nsec == 0);
    // Saturates near the top instead of wrapping
    ts = { static_cast<Sec>(MAX_SEC - 10), 0 };
    NuttXAddToDeadline(ts, seconds(11));
    DMQ_ASSERT_TRUE(ts.tv_sec == MAX_SEC && ts.tv_nsec == 999999999L);
    ts = { static_cast<Sec>(MAX_SEC - 10), 0 };
    NuttXAddToDeadline(ts, seconds(10));
    DMQ_ASSERT_TRUE(ts.tv_sec == MAX_SEC && ts.tv_nsec == 0);
    // Already at or past MAX_SEC: zero leaves it alone, anything more saturates
    ts = { MAX_SEC, 0 };
    NuttXAddToDeadline(ts, milliseconds(0));
    DMQ_ASSERT_TRUE(ts.tv_sec == MAX_SEC && ts.tv_nsec == 0);
    ts = { (std::numeric_limits<Sec>::max)(), 0 };
    NuttXAddToDeadline(ts, seconds(1));
    DMQ_ASSERT_TRUE(ts.tv_sec == MAX_SEC && ts.tv_nsec == 999999999L);
    ts = { static_cast<Sec>(1700000000), 0 };
    NuttXAddToDeadline(ts, hours(5000000));
    if (sizeof(Sec) == 4)
        DMQ_ASSERT_TRUE(ts.tv_sec == MAX_SEC);
    else
        DMQ_ASSERT_TRUE(ts.tv_sec == static_cast<Sec>(1700000000 + 7200000000LL));
}

static void TickConversion_NuttXDeadline()
{
    NuttXDeadline_Check<int32_t>();
    NuttXDeadline_Check<uint32_t>();
    NuttXDeadline_Check<int64_t>();
    NuttXDeadline_Check<uint64_t>();
    // A negative clock (signed only)
    TestTimeSpec<int32_t> ts{ -5, 0 };
    dmq::os::detail::NuttXAddToDeadline(ts, seconds(10));
    DMQ_ASSERT_TRUE(ts.tv_sec == 5);
    // A sum that fits only because the clock is negative: no 32-bit overflow
    ts = { -10, 0 };
    dmq::os::detail::NuttXAddToDeadline(ts, seconds(2147483650LL));
    DMQ_ASSERT_TRUE(ts.tv_sec == 2147483640);
    std::cout << "TickConversion_NuttXDeadline() complete!" << std::endl;
}

static void TickConversion_ZeroRateTreatedAsOne()
{
    DMQ_ASSERT_TRUE(DurationToTicks(seconds(2), 0, NO_CAP) == 2);
    std::cout << "TickConversion_ZeroRateTreatedAsOne() complete!" << std::endl;
}

void TickConversionTests()
{
    TickConversion_ZeroAndNegativeAreZero();
    TickConversion_RoundsUp();
    TickConversion_Saturates();
    TickConversion_ThirtyTwoBitRep();
    TickConversion_FastTickNoEarlySaturation();
    TickConversion_NuttXDeadline();
    TickConversion_ZeroRateTreatedAsOne();
    std::cout << "TickConversionTests() complete!" << std::endl;
}
