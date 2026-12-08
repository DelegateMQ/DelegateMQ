/// @file firmware/cm4/main.c
/// @brief NUCLEO-H755ZI-Q Cortex-M4 boot handshake -> StressCm4Main().

#include "stm32h7xx_hal.h"

#define HSEM_ID_BOOT 0U

extern void StressCm4Main(void);

int main(void)
{
    SCB->SHCSR |= SCB_SHCSR_MEMFAULTENA_Msk | SCB_SHCSR_BUSFAULTENA_Msk | SCB_SHCSR_USGFAULTENA_Msk;

    // Wait for Cortex-M7 to finish clock & MPU init and release HSEM 0
    __HAL_RCC_HSEM_CLK_ENABLE();
    HAL_HSEM_ActivateNotification(__HAL_HSEM_SEMID_TO_MASK(HSEM_ID_BOOT));
    HAL_PWREx_ClearPendingEvent();
    HAL_PWREx_EnterSTOPMode(PWR_MAINREGULATOR_ON, PWR_STOPENTRY_WFE, PWR_D2_DOMAIN);
    __HAL_HSEM_CLEAR_FLAG(__HAL_HSEM_SEMID_TO_MASK(HSEM_ID_BOOT));
    HAL_HSEM_DeactivateNotification(__HAL_HSEM_SEMID_TO_MASK(HSEM_ID_BOOT));

    HAL_Init();
    StressCm4Main();
    return 0;
}
