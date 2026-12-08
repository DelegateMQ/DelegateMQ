/// @file Shared.cpp
/// @brief Places the shared SRAM4 control block at 0x38000000 in both images.

#include "Shared.h"
#include <new>

namespace h755 {

namespace {
alignas(64) unsigned char s_sharedStorage[sizeof(Shared)] __attribute__((section(".shared")));
}

Shared& GetShared()
{
    return *std::launder(reinterpret_cast<Shared*>(s_sharedStorage));
}

} // namespace h755
