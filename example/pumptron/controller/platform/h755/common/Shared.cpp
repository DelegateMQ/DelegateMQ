/// @file Shared.cpp
/// Pumptron on the NUCLEO-H755ZI-Q: the SRAM4 region both cores share
/// (Shared.h). Built into both images.
///
/// Raw bytes in the linker scripts' .shared section (NOLOAD, at the start of
/// SRAM4): no constructor runs on either core, so neither can overwrite what
/// the other already set up, and the section's only object starts at the same
/// address in both images.

#include "Shared.h"
#include "stm32h7xx_hal.h"

namespace {
alignas(dmq::transport::SHM_CACHE_LINE) __attribute__((section(".shared")))
uint8_t s_sharedMem[sizeof(h755::Shared)];
}

static_assert(sizeof(h755::Shared) <= 64 * 1024, "the shared region must fit in SRAM4 (64 KB)");

h755::Shared& h755::GetShared()
{
    // Both images must agree on the address: the linker scripts start .shared at SRAM4
    if (reinterpret_cast<uintptr_t>(s_sharedMem) != D3_SRAM_BASE)
        DMQ_ASSERT();
    return *reinterpret_cast<h755::Shared*>(s_sharedMem);
}
