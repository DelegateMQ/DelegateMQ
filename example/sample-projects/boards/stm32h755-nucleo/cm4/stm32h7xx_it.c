/// @file stm32h7xx_it.c
/// NUCLEO-H755ZI-Q, Cortex-M4: SysTick and the fault handlers. SVC_Handler
/// and PendSV_Handler are FreeRTOS's (FreeRTOSConfig.h); the HSEM interrupt
/// (HSEM2_IRQHandler) is in amp_cm4.cpp, forwarding to Stm32HsemSignal
/// (port/transport/shm-ring/Stm32HsemSignal.h). A fault is recorded in SRAM4 for the M7 to
/// print (M4RecordFault(), amp_cm4.cpp): this core has no console.

#include "stm32h7xx_hal.h"
#include "FreeRTOS.h"
#include "task.h"

extern void xPortSysTickHandler(void);
extern void M4RecordFault(const char* file, unsigned line) __attribute__((noreturn));

/// The HAL tick and, once the scheduler runs, the FreeRTOS tick: both 1 ms
void SysTick_Handler(void)
{
    HAL_IncTick();
    if (xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED)
        xPortSysTickHandler();
}

void NMI_Handler(void)        { M4RecordFault("NMI", 0); }
void HardFault_Handler(void)  { M4RecordFault("HardFault", 0); }
void MemManage_Handler(void)  { M4RecordFault("MemManage fault", 0); }
void BusFault_Handler(void)   { M4RecordFault("BusFault", 0); }
void UsageFault_Handler(void) { M4RecordFault("UsageFault", 0); }
