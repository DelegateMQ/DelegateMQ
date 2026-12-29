#ifndef DMQ_IMMORTAL_H
#define DMQ_IMMORTAL_H

/// @file Immortal.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Thread-safe, immortal (never-destroyed) singleton helpers that do not
/// rely on the C++ runtime's __cxa_guard_acquire/release.
///
/// @details
/// On arm-none-eabi-g++ and arm-zephyr-eabi-g++, the precompiled libstdc++.a
/// ships a single-threaded __cxa_guard_acquire (no mutex), and many embedded
/// projects also compile with -fno-threadsafe-statics. Plain function-local
/// statics (or placement-new `static T* p = new (storage) T();`) therefore race
/// if two RTOS tasks hit first use at the same moment.
///
/// - `ImmortalLock<Lock, Tag>`: for locks that may be taken from an ISR
///   (`dmq::CriticalSection`). Every embedded port's CriticalSection is
///   trivially destructible and constant-initialized, so the compiler emits
///   zero guard code and zero runtime init.
/// - `Immortal<T>`: for OS mutexes and library singletons (DataBus,
///   ThreadMonitor, watchdog registries, allocator lock, etc.) that need
///   runtime construction outside a critical section. Uses a constant-
///   initialized atomic state byte (acquire/release load/store only, no atomic
///   RMW) + CriticalSection + 1 ms sleep while another task initializes.
///   Not for ISR paths on first use.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <new>
#include <type_traits>

namespace dmq::detail {

/// @brief True if T{} is a valid constant expression (can be constinit'd).
/// MSVC's std::recursive_mutex is trivially destructible but NOT constexpr-
/// constructible, so checking only is_trivially_destructible_v<Lock> fails
/// under C++20 `constinit` on MSVC.
template <class T, class = void>
struct IsConstexprDefaultConstructible : std::false_type {};

template <class T>
struct IsConstexprDefaultConstructible<
    T, std::void_t<std::integral_constant<bool, (static_cast<void>(T{}), true)>>>
    : std::true_type {};

/// @brief Immortal lock helper. Constant-initialized (no guard, ISR-safe) when
/// Lock is trivially destructible and constexpr-default-constructible (every
/// embedded CriticalSection); placement-new on first use on desktop
/// (std::recursive_mutex, real compiler guards).
template <class Lock, class Tag = void,
          bool = std::is_trivially_destructible_v<Lock> &&
                 IsConstexprDefaultConstructible<Lock>::value>
struct ImmortalLock
{
    static Lock& Get()
    {
        alignas(Lock) static unsigned char storage[sizeof(Lock)]{};
        static Lock* lock = ::new (static_cast<void*>(storage)) Lock();
        return *lock;
    }
};

template <class Lock, class Tag>
struct ImmortalLock<Lock, Tag, true>
{
    static Lock& Get()
    {
#if defined(__cpp_constinit)
        constinit static Lock lock;     // compile error if runtime init needed
#else
        static Lock lock;               // constant-initialized: no guard
#endif
        return lock;
    }
};

// On every embedded/RTOS port, dmq::CriticalSection MUST take the constant-
// initialized branch above (no __cxa_guard_* on ISR paths). Only desktop ports
// (where CriticalSection is std::recursive_mutex) may fall back to placement-new.
#if !defined(DMQ_THREAD_STDLIB) && !defined(DMQ_THREAD_WIN32) && \
    !defined(DMQ_THREAD_QT) && !defined(DMQ_THREAD_POSIX)
static_assert(std::is_trivially_destructible_v<dmq::CriticalSection> &&
                  IsConstexprDefaultConstructible<dmq::CriticalSection>::value,
              "ImmortalLock: dmq::CriticalSection on embedded/RTOS ports must be trivially "
              "destructible and constexpr-default-constructible (no __cxa_guard_* on ISR paths)");
#endif

struct ImmortalInitLockTag {};

/// @brief Thread-safe run-once holder for an immortal (never-destroyed) T in
/// static storage (.bss). Declare one `static dmq::detail::Immortal<T> s_obj;`
/// per singleton site and call `s_obj.Get()`.
///
/// @note Whenever a new `Immortal<T>` site is added to the library, also add
/// it to `dmq::Init()` (`DelegateMQ.h`) so eager startup initialization stays
/// complete.
///
/// Hot path is a single acquire load of a 1-byte state (no critical section,
/// no atomic RMW, no __cxa_guard). Cold path claims initialization under
/// dmq::CriticalSection, runs `T()` OUTSIDE the critical section (so creating
/// RTOS mutexes or allocating is safe), and publishes completion with release
/// semantics. If `T()` throws (desktop builds with exceptions), an RAII guard
/// resets the state to NOT_STARTED so subsequent callers do not hang.
/// Concurrent waiters sleep 1 ms rather than yielding so a higher-priority
/// waiter never starves a lower-priority initializer.
template <class T>
class Immortal
{
public:
    constexpr Immortal() noexcept = default;
    Immortal(const Immortal&) = delete;
    Immortal& operator=(const Immortal&) = delete;

    T& Get()
    {
        if (m_state.load(std::memory_order_acquire) == DONE)
            return *std::launder(reinterpret_cast<T*>(m_storage));
        return InitSlow();
    }

private:
    static constexpr uint8_t NOT_STARTED = 0;
    static constexpr uint8_t IN_PROGRESS = 1;
    static constexpr uint8_t DONE        = 2;

    T& InitSlow()
    {
        auto& cs = ImmortalLock<dmq::CriticalSection, ImmortalInitLockTag>::Get();
#if defined(DMQ_HAS_THREADING)
        // The calling thread: 0 where the port can't tell (in an ISR, or before
        // an RTOS scheduler runs), and then re-entry isn't detected
        const uintptr_t self = dmq::ThisThread::CurrentKey();
        // Bounded wait for another thread's construction (dmq::HANG_TIMEOUT):
        // started on the first pass that finds it in progress
        bool waiting = false;
        dmq::TimePoint waitStart{};
#endif
        for (;;)
        {
            bool shouldConstruct = false;
            bool reentered = false;
            {
                dmq::LockGuard<dmq::CriticalSection> guard(cs);
                const uint8_t s = m_state.load(std::memory_order_acquire);
                if (s == DONE)
                    return *std::launder(reinterpret_cast<T*>(m_storage));
                if (s == NOT_STARTED)
                {
                    m_state.store(IN_PROGRESS, std::memory_order_relaxed);
                    shouldConstruct = true;
#if defined(DMQ_HAS_THREADING)
                    m_initOwner = self;
#endif
                }
#if defined(DMQ_HAS_THREADING)
                else if (self != 0 && m_initOwner == self)
                {
                    // T's own constructor called Get(): waiting would wait for itself
                    reentered = true;
                }
#endif
            }
            // Faulted outside the critical section (the fault handler may log)
            DMQ_ASSERT_TRUE(!reentered);

            if (shouldConstruct)
            {
                // If T() throws (desktop builds with exceptions enabled), reset
                // state to NOT_STARTED on stack unwind so waiters don't hang
                // forever. Compiles away under -fno-exceptions; no try/catch.
                struct ResetOnUnwind
                {
                    dmq::CriticalSection& lock;
                    std::atomic<uint8_t>& state;
                    bool committed = false;
                    ~ResetOnUnwind()
                    {
                        if (!committed)
                        {
                            dmq::LockGuard<dmq::CriticalSection> g(lock);
                            state.store(NOT_STARTED, std::memory_order_release);
                        }
                    }
                } unwindGuard{cs, m_state};

                // Construct outside the critical section: creating an RTOS
                // mutex or allocating inside a critical section is illegal.
                ::new (static_cast<void*>(m_storage)) T();
                unwindGuard.committed = true;
                m_state.store(DONE, std::memory_order_release);
                return *std::launder(reinterpret_cast<T*>(m_storage));
            }

#if defined(DMQ_HAS_THREADING)
            // Another thread is constructing T. Bounded: a constructor that
            // never returns faults (HangWait::INIT). Included before Error.h
            // and Log.h, so no report through them: a last line, then the fault.
            if (dmq::HANG_TIMEOUT.count() != 0)
            {
                const dmq::TimePoint now = dmq::Clock::now();
                if (!waiting)
                {
                    waiting = true;
                    waitStart = now;
                }
                else if (now - waitStart >= dmq::HANG_TIMEOUT)
                {
                    printf("DelegateMQ: INIT wait hung: a library singleton's construction on another thread "
                           "made no progress for %u ms (DMQ_HANG_TIMEOUT_MS)\n",
                           static_cast<unsigned>(dmq::HANG_TIMEOUT.count()));
                    fflush(stdout);
                    DMQ_ASSERT_TRUE(false);
                }
            }
            // Sleep 1 ms (at least 1 tick) so a higher-priority waiter yields
            // the CPU to a lower-priority initializer.
            dmq::ThisThread::sleep_for(std::chrono::milliseconds(1));
#else
            // Bare metal has no second thread: IN_PROGRESS here means T's own
            // constructor re-entered Get() recursively.
            DMQ_ASSERT_TRUE(false);
#endif
        }
    }

    alignas(T) unsigned char m_storage[sizeof(T)]{};
    std::atomic<uint8_t> m_state{NOT_STARTED};
#if defined(DMQ_HAS_THREADING)
    uintptr_t m_initOwner = 0;      // under the init lock: the thread constructing T
#endif
};

} // namespace dmq::detail

#endif // DMQ_IMMORTAL_H
