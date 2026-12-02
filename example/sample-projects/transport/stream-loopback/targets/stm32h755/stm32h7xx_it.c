#include "board.h"
#include "FreeRTOS.h"
#include "task.h"

extern void xPortSysTickHandler(void);

void SysTick_Handler(void)
{
    HAL_IncTick();
    if (xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED)
        xPortSysTickHandler();
}

static void FaultExit(const char* what)
{
    BoardWrite("\n", 1);
    BoardWrite(what, (int)__builtin_strlen(what));
    BspExit(4);
}

void NMI_Handler(void)        { FaultExit("NMI"); }
void HardFault_Handler(void)  { FaultExit("HardFault"); }
void MemManage_Handler(void)  { FaultExit("MemManage fault"); }
void BusFault_Handler(void)   { FaultExit("BusFault"); }
void UsageFault_Handler(void) { FaultExit("UsageFault"); }
