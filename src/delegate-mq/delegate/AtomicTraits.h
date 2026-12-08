#ifndef DMQ_ATOMIC_TRAITS_H
#define DMQ_ATOMIC_TRAITS_H

/// @file AtomicTraits.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Compile-time trait for lock-free 32-bit atomic loads and stores.

#include <atomic>
#include <cstdint>

namespace dmq::detail {

/// True when aligned 32-bit atomic load() and store() (acquire/release, no
/// read-modify-write) are lock-free on this target.
///
/// std::atomic<uint32_t>::is_always_lock_free can be false even when plain
/// 32-bit loads and stores are hardware-atomic, because the compiler also
/// checks for hardware read-modify-write instructions (CAS / fetch_add):
///   - Armv6-M (Cortex-M0/M0+, no LDREX/STREX)
///   - RISC-V without the A extension
///   - Xtensa (e.g. ESP32-S3 PSRAM builds passing -mdisable-hardware-atomics,
///     which disables S32C1I RMW while aligned 32-bit load/store still emit
///     lock-free memw + l32i/s32i)
inline constexpr bool ATOMIC_32_LOAD_STORE_LOCK_FREE =
    std::atomic<uint32_t>::is_always_lock_free
#if defined(__ARM_ARCH_6M__) || (defined(__riscv) && !defined(__riscv_atomic)) || defined(__xtensa__)
    || true
#endif
    ;

} // namespace dmq::detail

#endif // DMQ_ATOMIC_TRAITS_H
