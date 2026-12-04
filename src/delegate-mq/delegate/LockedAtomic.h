#ifndef DMQ_LOCKED_ATOMIC_H
#define DMQ_LOCKED_ATOMIC_H

/// @file LockedAtomic.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Read-modify-write on a std::atomic without an atomic read-modify-write
/// instruction, for code that builds on every port.
///
/// Cortex-M0/M0+ (Armv6-M) have no LDREX/STREX, so fetch_add(), exchange(),
/// compare_exchange_*() and ++/-- on a std::atomic compile to libatomic calls
/// (__atomic_fetch_add_4, ...), which arm-none-eabi toolchains don't ship: the
/// build fails to link. These helpers do the update as a plain load() and
/// store() under a short dmq::CriticalSection. Readers keep using the atomic's
/// plain load(), lock-free.
///
/// Every caller with the same Tag shares one CriticalSection (constant-
/// initialized, dmq::detail::ImmortalLock), so the lock costs no memory per
/// object; pick the owning class as the Tag. The section is a load and a store:
/// interrupts are masked for a few instructions on the embedded ports. On the
/// desktop ports CriticalSection is a mutex (not callable from a signal handler).
/// Callable from an ISR on the embedded ports.
///
/// Include DelegateOpt.h (or DelegateMQ.h), not this header directly:
/// DelegateOpt.h includes it after Immortal.h.

#include <atomic>

namespace dmq::detail {

// The second argument takes T from the atomic, not from the argument (C++17
// has no std::type_identity): LockedAdd<Tag>(u32Counter, 1) is fine
template <class T> struct NonDeducedT { using type = T; };
template <class T> using NonDeduced = typename NonDeducedT<T>::type;

/// value += delta. @return the new value
template <class Tag, class T>
T LockedAdd(std::atomic<T>& value, NonDeduced<T> delta)
{
    dmq::LockGuard<dmq::CriticalSection> lock(ImmortalLock<dmq::CriticalSection, Tag>::Get());
    const T v = static_cast<T>(value.load() + delta);
    value.store(v);
    return v;
}

/// value -= delta. @return the new value
template <class Tag, class T>
T LockedSub(std::atomic<T>& value, NonDeduced<T> delta)
{
    dmq::LockGuard<dmq::CriticalSection> lock(ImmortalLock<dmq::CriticalSection, Tag>::Get());
    const T v = static_cast<T>(value.load() - delta);
    value.store(v);
    return v;
}

/// value = desired. @return the previous value
template <class Tag, class T>
T LockedExchange(std::atomic<T>& value, NonDeduced<T> desired)
{
    dmq::LockGuard<dmq::CriticalSection> lock(ImmortalLock<dmq::CriticalSection, Tag>::Get());
    const T old = value.load();
    value.store(desired);
    return old;
}

/// value = max(value, candidate)
template <class Tag, class T>
void LockedMax(std::atomic<T>& value, NonDeduced<T> candidate)
{
    dmq::LockGuard<dmq::CriticalSection> lock(ImmortalLock<dmq::CriticalSection, Tag>::Get());
    if (candidate > value.load())
        value.store(candidate);
}

} // namespace dmq::detail

#endif // DMQ_LOCKED_ATOMIC_H
