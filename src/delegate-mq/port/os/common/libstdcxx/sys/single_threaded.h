#ifndef _SYS_SINGLE_THREADED_H
#define _SYS_SINGLE_THREADED_H

/// @file port/os/common/libstdcxx/sys/single_threaded.h
/// @brief DelegateMQ libstdc++ atomic-refcount shim for arm-none-eabi-g++ RTOS builds.
/// @see docs/PORTING.md
///
/// The Arm GNU Toolchain (arm-none-eabi-g++) builds libstdc++ with
/// --enable-threads=single, so std::shared_ptr / std::weak_ptr default to
/// non-atomic refcounting (_S_single). Adding this header's parent directory
/// (port/os/common/libstdcxx) to the global C++ include path together with
/// -D__GTHREADS=1 on GCC >= 11 (Cortex-M3/M4/M7/M33 with hardware LDREX/STREX)
/// switches libstdc++ to atomic refcounts (_S_atomic) across the whole image.
///
/// DelegateOpt.h checks DMQ_LIBSTDCXX_ATOMIC_SHIM alongside __GTHREADS and
/// _GLIBCXX_RELEASE >= 11 whenever DMQ_HAS_THREADING and gthr-single are active.

#ifdef __cplusplus
#define DMQ_LIBSTDCXX_ATOMIC_SHIM 1

inline constexpr char __libc_single_threaded = 0;
#endif

#endif // _SYS_SINGLE_THREADED_H
