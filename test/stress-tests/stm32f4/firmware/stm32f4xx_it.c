/**
 * @file stm32f4xx_it.c
 * @brief Cortex-M4 exception handlers for the STM32F4 Discovery stress test.
 */

#include "stm32f4xx_hal.h"
#include "stm32f4_discovery.h"
#include "FreeRTOS.h"
#include "task.h"

extern void xPortSysTickHandler(void);
extern void StressFaultHalt(const char* reason);

void NMI_Handler(void)        {}
void HardFault_Handler(void)  { StressFaultHalt("HardFault"); }
void MemManage_Handler(void)  { StressFaultHalt("MemManage"); }
void BusFault_Handler(void)   { StressFaultHalt("BusFault"); }
void UsageFault_Handler(void) { StressFaultHalt("UsageFault"); }
void DebugMon_Handler(void)   {}

void SysTick_Handler(void)
{
    HAL_IncTick();
    if (xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED)
        xPortSysTickHandler();
}
