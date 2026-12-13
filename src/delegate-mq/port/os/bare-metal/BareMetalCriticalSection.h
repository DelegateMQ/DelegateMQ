#ifndef BARE_METAL_CRITICAL_SECTION_H
#define BARE_METAL_CRITICAL_SECTION_H

/// @file BareMetalCriticalSection.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief ISR-safe critical section for bare metal (no RTOS).
///
/// @details
/// Bare metal has no threads, so dmq::Mutex/RecursiveMutex are correctly a
/// no-op (NullMutex) there -- but that same no-op is NOT correct for a
/// critical section: real hardware ISRs still exist and can still preempt
/// the main loop even with no RTOS at all. dmq::util::Timer::ProcessTimers()
/// is commonly driven from a hardware ISR on this port (e.g.
/// SysTick_Handler), so its lock genuinely needs interrupt masking.
///
/// Uses the same save-and-disable/restore technique, and the same per-
/// architecture branching, that BareMetalClock.h already uses for the
/// identical reason -- raw inline assembly (ARM: MRS/MSR PRIMASK: RISC-V:
/// CSRRCI/CSRS on mstatus.MIE) rather than a vendor intrinsics header,
/// since a minimal bare-metal build may not pull in the full CMSIS-Core
/// headers CmsisRtos2CriticalSection.h relies on for ARM, and there is no
/// RISC-V equivalent of CMSIS-Core at all. IAR (ARM and RISC-V) uses its
/// own intrinsics instead (__get_interrupt_state()), since it has no GCC
/// inline assembly; Arm Compiler 5 uses the CMSIS ones.
///
/// An ARM or RISC-V target built with any other compiler, or a bare-metal
/// AArch64 target (no masking branch yet), is an #error:
/// without masking, the critical section and BareMetalClock's 64-bit
/// g_ticks read would silently protect nothing. A host build
/// (Windows, Linux or Mac, e.g. the desktop unit tests, on any CPU) keeps a
/// no-op: it runs in user mode, with no interrupts to mask.
///
/// *** NARROW PURPOSE -- DO NOT USE THIS AS A GENERAL-PURPOSE LOCK ***
/// Holding this masks ALL maskable interrupts on the CPU for as long as it
/// is held. Only use it to protect something genuinely tiny and bounded
/// that may be touched from ISR context.
///
/// *** NOT RE-LOCKABLE ON THE SAME INSTANCE ***
/// Calling lock() twice on the SAME instance without an intervening
/// unlock() is incorrect -- see ThreadXCriticalSection.h for the full
/// explanation; the same reasoning applies here. Locking two DIFFERENT
/// instances in proper LIFO lock/unlock order is fine.

#include <cstdint>
#if defined(__ICCARM__) || defined(__ICCRISCV__)
#include <intrinsics.h>
#endif

// The masking branch: GCC/clang inline assembly, IAR or Arm Compiler 5
// intrinsics, or none (a host build, checked first). Architecture before
// compiler, so a RISC-V target never tries the ARM instructions.
#if defined(_WIN32) || defined(__linux__) || defined(__APPLE__)
    // A host build (the desktop tests, also on an ARM or RISC-V Linux or
    // Mac host): no masking, and user mode couldn't mask anyway
#elif defined(__ICCARM__) || defined(__ICCRISCV__)
    #define DMQ_BARE_METAL_IRQ_IAR
#elif defined(__riscv) && (defined(__GNUC__) || defined(__clang__))
    #define DMQ_BARE_METAL_IRQ_RISCV
#elif defined(__arm__) && (defined(__GNUC__) || defined(__clang__))
    #define DMQ_BARE_METAL_IRQ_ARM
#elif defined(__CC_ARM)
    #define DMQ_BARE_METAL_IRQ_ARMCC
#elif defined(__riscv) || defined(__arm__) || defined(__thumb__) || (defined(__ARM_ARCH_PROFILE) && __ARM_ARCH_PROFILE == 'M') || defined(__aarch64__)
    #error "BareMetalCriticalSection: no interrupt masking for this compiler on ARM/RISC-V; add a branch (see BareMetalCriticalSection.h)"
#endif

namespace dmq::os {

    // =========================================================================
    // BareMetalCriticalSection
    // See the file-level comment above before using this type anywhere new.
    // =========================================================================
    class BareMetalCriticalSection {
    public:
        BareMetalCriticalSection() = default;

        /// Mask interrupts, saving the previous state. The state goes to a
        /// local first and into the member only once masked: an ISR that
        /// takes the same instance between the read and the mask can't
        /// overwrite what unlock() restores.
        void lock() {
#if defined(DMQ_BARE_METAL_IRQ_RISCV)
            // csrrci reads mstatus and clears the bits in the immediate
            // (0x8 = MIE, bit 3) in one instruction. The "memory" clobber
            // keeps the compiler from moving loads and stores of the
            // protected data above it.
            unsigned long prev;
            __asm__ volatile ("csrrci %0, mstatus, 0x8" : "=r" (prev) :: "memory");
            m_savedState = static_cast<uint32_t>(prev & 0x8ul);
#elif defined(DMQ_BARE_METAL_IRQ_ARM)
            uint32_t prev;
            __asm__ volatile ("mrs %0, primask" : "=r" (prev) :: "memory");
            __asm__ volatile ("cpsid i" ::: "memory");
            m_savedState = prev;
#elif defined(DMQ_BARE_METAL_IRQ_IAR)
            const __istate_t prev = __get_interrupt_state();
            __disable_interrupt();
            m_savedState = prev;
#elif defined(DMQ_BARE_METAL_IRQ_ARMCC)
            const uint32_t prev = __get_PRIMASK();
            __disable_irq();
            m_savedState = prev;
#else
            // A host build: no interrupts to mask
            m_savedState = 0;
#endif
        }

        void unlock() {
#if defined(DMQ_BARE_METAL_IRQ_RISCV)
            // Restore mstatus.MIE only if it was set before lock() --
            // csrs ORs its argument's set bits into mstatus, and lock()
            // kept only the MIE bit, so an already-clear MIE (interrupts
            // were off before this lock() at all, e.g. nested inside another
            // disabled region) stays clear rather than being forced back on.
            const unsigned long prev = m_savedState;
            __asm__ volatile ("csrs mstatus, %0" :: "r" (prev) : "memory");
#elif defined(DMQ_BARE_METAL_IRQ_ARM)
            __asm__ volatile ("msr primask, %0" :: "r" (m_savedState) : "memory");
#elif defined(DMQ_BARE_METAL_IRQ_IAR)
            __set_interrupt_state(m_savedState);
#elif defined(DMQ_BARE_METAL_IRQ_ARMCC)
            __set_PRIMASK(m_savedState);
#endif
        }

        // No try_lock(): interrupt masking cannot fail to "acquire", so a
        // try_lock() here would always trivially succeed and isn't meaningful.

        BareMetalCriticalSection(const BareMetalCriticalSection&) = delete;
        BareMetalCriticalSection& operator=(const BareMetalCriticalSection&) = delete;

    private:
#if defined(DMQ_BARE_METAL_IRQ_IAR)
        __istate_t m_savedState = 0;    // Its own width (64 bits on RV64)
#else
        uint32_t m_savedState = 0;
#endif
    };

} // namespace dmq::os

#endif // BARE_METAL_CRITICAL_SECTION_H
