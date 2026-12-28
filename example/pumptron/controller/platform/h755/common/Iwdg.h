/// @file Iwdg.h
/// Pumptron on the NUCLEO-H755ZI-Q: each core's independent hardware watchdog
/// (IWDG1 for the Cortex-M7, IWDG2 for the Cortex-M4). Each core's platform
/// loop refreshes its own after Thread::WatchdogCheckAll(), as the F4's does:
/// if that loop stops (hung, starved, interrupts left off, or a fault halted
/// the core), the IWDG resets the chip, both cores. Built into both images.
///
/// Registers directly, no HAL module: start, set the timeout, refresh.

#ifndef PUMPTRON_H755_IWDG_H
#define PUMPTRON_H755_IWDG_H

#include "stm32h7xx_hal.h"
#include <cstdint>

namespace h755 {

/// Timeout: LSI (32 kHz) / 64 = 500 Hz, 1000 counts = 2 s. The platform loops
/// refresh every 500 ms.
inline constexpr uint32_t IWDG_PRESCALER_DIV64 = 4;     // IWDG_PR value for /64
inline constexpr uint32_t IWDG_RELOAD = 1000;

/// Start the watchdog: from here on, IwdgRefresh() at least every 2 s. It can't
/// be stopped again except by a reset. Stopped while a debugger halts this core.
inline void IwdgStart(IWDG_TypeDef* iwdg)
{
#if defined(CORE_CM7)
    __HAL_DBGMCU_FREEZE_IWDG1();
#else
    __HAL_DBGMCU_FREEZE2_IWDG2();
#endif
    iwdg->KR = 0xCCCC;                  // start (turns the LSI on)
    iwdg->KR = 0x5555;                  // unlock PR and RLR
    iwdg->PR = IWDG_PRESCALER_DIV64;
    iwdg->RLR = IWDG_RELOAD;
    while (iwdg->SR != 0) {}            // the new values reached the LSI domain
    iwdg->KR = 0xAAAA;                  // refresh with them
}

inline void IwdgRefresh(IWDG_TypeDef* iwdg)
{
    iwdg->KR = 0xAAAA;
}

} // namespace h755

#endif // PUMPTRON_H755_IWDG_H
