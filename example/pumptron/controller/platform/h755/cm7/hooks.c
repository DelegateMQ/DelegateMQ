/// @file hooks.c
/// Pumptron on the NUCLEO-H755ZI-Q, Cortex-M7: the FreeRTOS hooks
/// FreeRTOSConfig.h asks for, newlib's malloc lock, and the faults: each
/// prints a line on the console, then the red LED blinks (BoardHalt()).

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <reent.h>

#include "FreeRTOS.h"
#include "task.h"
#include "board.h"

// newlib's malloc is thread safe only if these lock. Never called from an
// interrupt. Before the scheduler runs there is nothing to lock out, and
// xTaskResumeAll() would leave interrupts masked until it starts.
void __malloc_lock(struct _reent *r)
{
    (void)r;
    if (xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED)
        vTaskSuspendAll();
}

void __malloc_unlock(struct _reent *r)
{
    (void)r;
    if (xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED)
        (void)xTaskResumeAll();
}

static void HookWrite(const char* text)
{
    BoardWrite(text, (int)strlen(text));
}

/// Print why, then blink the red LED for ever. Interrupts off: the console is
/// written directly, not through its mutex.
void BoardHalt(const char* what, const char* file, unsigned line)
{
    taskDISABLE_INTERRUPTS();
    __disable_irq();
    HookWrite("\nHALT: ");
    HookWrite(what);
    if (file) {
        char num[16];
        snprintf(num, sizeof num, "%u", line);
        HookWrite(" (");
        HookWrite(file);
        HookWrite(" line ");
        HookWrite(num);
        HookWrite(")");
    }
    HookWrite("\n");
    BoardConsoleFlush();
    BoardLedSet(LED_GREEN, 0);
    for (;;) {
        BoardLedToggle(LED_RED);
        BoardBusyWaitMs(150);
    }
}

void vAssertCalled(unsigned long ulLine, const char *const pcFileName)
{
    BoardHalt("configASSERT failed", pcFileName, (unsigned)ulLine);
}

void vApplicationMallocFailedHook(void)
{
    BoardHalt("FreeRTOS heap exhausted (configTOTAL_HEAP_SIZE)", NULL, 0);
}

void vApplicationStackOverflowHook(TaskHandle_t pxTask, char *pcTaskName)
{
    (void)pxTask;
    BoardHalt("stack overflow in task", pcTaskName, 0);
}

void vApplicationGetIdleTaskMemory(StaticTask_t **ppxIdleTaskTCBBuffer, StackType_t **ppxIdleTaskStackBuffer,
                                   uint32_t *pulIdleTaskStackSize)
{
    static StaticTask_t xIdleTaskTCB;
    static StackType_t uxIdleTaskStack[configMINIMAL_STACK_SIZE];
    *ppxIdleTaskTCBBuffer = &xIdleTaskTCB;
    *ppxIdleTaskStackBuffer = uxIdleTaskStack;
    *pulIdleTaskStackSize = configMINIMAL_STACK_SIZE;
}

void vApplicationGetTimerTaskMemory(StaticTask_t **ppxTimerTaskTCBBuffer, StackType_t **ppxTimerTaskStackBuffer,
                                    uint32_t *pulTimerTaskStackSize)
{
    static StaticTask_t xTimerTaskTCB;
    static StackType_t uxTimerTaskStack[configTIMER_TASK_STACK_DEPTH];
    *ppxTimerTaskTCBBuffer = &xTimerTaskTCB;
    *ppxTimerTaskStackBuffer = uxTimerTaskStack;
    *pulTimerTaskStackSize = configTIMER_TASK_STACK_DEPTH;
}

// lwIP (lwip/arch/cc.h)
void LwipAssert(const char* msg, const char* file, int line)
{
    BoardHalt(msg, file, (unsigned)line);
}

unsigned int LwipRand(void)
{
    // DHCP transaction IDs: different on each boot (the cycle counter is
    // running by the time DHCP starts) and per chip (its unique ID)
    static uint32_t s_state;
    if (s_state == 0)
        s_state = HAL_GetUIDw0() ^ HAL_GetUIDw2() ^ DWT->CYCCNT ^ xTaskGetTickCount() ^ 0x9E3779B9u;
    s_state ^= s_state << 13;
    s_state ^= s_state >> 17;
    s_state ^= s_state << 5;
    return s_state;
}

// Faults (the startup code's handlers)
void NMI_Handler(void)        { BoardHalt("NMI", NULL, 0); }
void HardFault_Handler(void)  { BoardHalt("HardFault", NULL, 0); }
void MemManage_Handler(void)  { BoardHalt("MemManage fault", NULL, 0); }
void BusFault_Handler(void)   { BoardHalt("BusFault", NULL, 0); }
void UsageFault_Handler(void) { BoardHalt("UsageFault", NULL, 0); }

extern void xPortSysTickHandler(void);

/// The HAL tick (HAL_GetTick(), used for HAL timeouts) and, once the
/// scheduler runs, the FreeRTOS tick: both 1 ms
void SysTick_Handler(void)
{
    HAL_IncTick();
    if (xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED)
        xPortSysTickHandler();
}
