/// @file hooks.c
/// Pumptron on the NUCLEO-H755ZI-Q, Cortex-M4: the FreeRTOS hooks FreeRTOSConfig.h asks for,
/// and newlib's malloc lock. A failure is recorded in SRAM4 for the M7 to
/// print (M4RecordFault(), controller.cpp).

#include <reent.h>
#include "FreeRTOS.h"
#include "task.h"

extern void M4RecordFault(const char* file, unsigned line) __attribute__((noreturn));

// DelegateMQ allocates with new/malloc from several tasks (DMQ_ALLOCATOR
// without static pools on this core); newlib's malloc is thread safe only if
// these lock. Never called from an interrupt. Before the scheduler runs (a
// static constructor) there is nothing to lock out, and xTaskResumeAll()
// would leave interrupts masked until it starts.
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

void vAssertCalled(unsigned long ulLine, const char *const pcFileName)
{
    M4RecordFault(pcFileName, (unsigned)ulLine);
}

void vApplicationMallocFailedHook(void)
{
    M4RecordFault("FreeRTOS heap exhausted (configTOTAL_HEAP_SIZE)", 0);
}

void vApplicationStackOverflowHook(TaskHandle_t pxTask, char *pcTaskName)
{
    (void)pxTask;
    (void)pcTaskName;
    M4RecordFault("stack overflow", 0);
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
