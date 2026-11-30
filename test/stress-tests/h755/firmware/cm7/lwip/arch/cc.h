/// @file cc.h
/// Pumptron on the NUCLEO-H755ZI-Q, Cortex-M7: lwIP's compiler and platform
/// definitions (arm-none-eabi-gcc, newlib). With lwIP's FreeRTOS port
/// (external/lwip/contrib/ports/freertos) for sys_arch.

#ifndef PUMPTRON_LWIP_ARCH_CC_H
#define PUMPTRON_LWIP_ARCH_CC_H

#include <stdio.h>
#include <stdlib.h>

#include <machine/endian.h>     // BYTE_ORDER, LITTLE_ENDIAN (newlib)

// newlib has struct timeval (sys/time.h) and errno
#define LWIP_TIMEVAL_PRIVATE 0
#include <sys/time.h>
#define LWIP_ERRNO_STDINCLUDE 1

#define LWIP_PLATFORM_DIAG(x)   do { printf x; } while (0)

#ifdef __cplusplus
extern "C" {
#endif
void LwipAssert(const char* msg, const char* file, int line) __attribute__((noreturn));
unsigned int LwipRand(void);
#ifdef __cplusplus
}
#endif
#define LWIP_PLATFORM_ASSERT(x) LwipAssert((x), __FILE__, __LINE__)
#define LWIP_RAND()             LwipRand()

// lwIP's memory arrays (its heap and each memp pool), each in its own .bss.
// section: cm7/stm32h755_cm7.ld moves the Ethernet receive pool
// (memp_memory_RX_POOL_base, ethernetif.c) to the non-cacheable RAM_ETH; the
// others stay in .bss. 32-byte aligned: a cache line.
#define LWIP_DECLARE_MEMORY_ALIGNED(variable_name, size) \
    u8_t variable_name[LWIP_MEM_ALIGN_BUFFER(size)] \
        __attribute__((section(".bss.lwip." #variable_name), aligned(32)))

#endif // PUMPTRON_LWIP_ARCH_CC_H
