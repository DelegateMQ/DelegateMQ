/// @file main.c
/// NUCLEO-H755ZI-Q, Cortex-M4: the boot handshake, then FreeRTOS and side B
/// of the link to the Cortex-M7 (amp_cm4.cpp).
///
/// At reset this core puts its domain (D2) in STOP mode and waits for the
/// Cortex-M7 to set the clocks and release it with a hardware semaphore (HSEM 0)
/// notification (ST's BootCM4_CM7 scheme).

#include "stm32h7xx_hal.h"

#define HSEM_ID_BOOT 0U

extern void AmpM4Main(void);    // amp_cm4.cpp; doesn't return

int main(void)
{
    // MemManage, BusFault and UsageFault get their own handlers (and names in
    // the fault record) instead of escalating to HardFault
    SCB->SHCSR |= SCB_SHCSR_MEMFAULTENA_Msk | SCB_SHCSR_BUSFAULTENA_Msk | SCB_SHCSR_USGFAULTENA_Msk;

    // Wait for the Cortex-M7's release
    __HAL_RCC_HSEM_CLK_ENABLE();
    HAL_HSEM_ActivateNotification(__HAL_HSEM_SEMID_TO_MASK(HSEM_ID_BOOT));
    HAL_PWREx_ClearPendingEvent();
    HAL_PWREx_EnterSTOPMode(PWR_MAINREGULATOR_ON, PWR_STOPENTRY_WFE, PWR_D2_DOMAIN);
    __HAL_HSEM_CLEAR_FLAG(__HAL_HSEM_SEMID_TO_MASK(HSEM_ID_BOOT));
    // HSEM 0 was only for the wake-up: its notification off again, so the
    // HSEM interrupt (HSEM2_IRQHandler in amp_cm4.cpp) sees only the link's doorbell
    HAL_HSEM_DeactivateNotification(__HAL_HSEM_SEMID_TO_MASK(HSEM_ID_BOOT));

    // The clocks are set now: SystemCoreClock is this core's 200 MHz
    HAL_Init();

    AmpM4Main();
    return 0;
}
