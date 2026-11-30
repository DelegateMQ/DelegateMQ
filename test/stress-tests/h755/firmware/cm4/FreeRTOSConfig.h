/*
 * FreeRTOS V202212.00
 * Copyright (C) 2020 Amazon.com, Inc. or its affiliates.  All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy of
 * this software and associated documentation files (the "Software"), to deal in
 * the Software without restriction, including without limitation the rights to
 * use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of
 * the Software, and to permit persons to whom the Software is furnished to do so,
 * subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS
 * FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
 * COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
 * IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 * https://www.FreeRTOS.org
 * https://github.com/FreeRTOS
 *
 */

/* Pumptron on the NUCLEO-H755ZI-Q, Cortex-M4 (200 MHz): the controller's
 * FreeRTOS, separate from the Cortex-M7's (cm7/FreeRTOSConfig.h), in the D2
 * domain's SRAM. From the board sample's (example/sample-projects/boards/
 * stm32h755-nucleo), with a larger heap, and newlib's reentrancy: each task's
 * own stdio state, as printf() (Pumptron's Logger) and fflush() (DMQ_LOG's
 * StdioSink) run under different locks. */

#ifndef FREERTOS_CONFIG_H
#define FREERTOS_CONFIG_H

#define configUSE_PREEMPTION					1
#define configUSE_PORT_OPTIMISED_TASK_SELECTION	1
#define configUSE_IDLE_HOOK						0
#define configUSE_TICK_HOOK						0
#define configTICK_RATE_HZ						( 1000 )
#define configMINIMAL_STACK_SIZE				( ( unsigned short ) 256 )
#define configTOTAL_HEAP_SIZE					( ( size_t ) ( 128 * 1024 ) ) /* Of the 288 KB D2 SRAM */
#define configMAX_TASK_NAME_LEN					( 12 )
#define configUSE_16_BIT_TICKS					0
#define configIDLE_SHOULD_YIELD					1
#define configUSE_MUTEXES						1
#define configUSE_RECURSIVE_MUTEXES				1
#define configUSE_COUNTING_SEMAPHORES			1
#define configCHECK_FOR_STACK_OVERFLOW			2
#define configUSE_MALLOC_FAILED_HOOK			1
#define configUSE_TASK_NOTIFICATIONS			1
#define configSUPPORT_STATIC_ALLOCATION			1
#define configSUPPORT_DYNAMIC_ALLOCATION		1
#define configUSE_NEWLIB_REENTRANT				1
#define configNEWLIB_REENTRANT_IS_DYNAMIC		0

#define configUSE_TIMERS						1
#define configTIMER_TASK_PRIORITY				( configMAX_PRIORITIES - 1 )
#define configTIMER_QUEUE_LENGTH				10
#define configTIMER_TASK_STACK_DEPTH			( 1024 )

#define configMAX_PRIORITIES					( 7 )

#define INCLUDE_vTaskDelete						1
#define INCLUDE_vTaskPrioritySet				1
#define INCLUDE_uxTaskPriorityGet				1
#define INCLUDE_vTaskSuspend					1
#define INCLUDE_vTaskDelay						1
#define INCLUDE_vTaskDelayUntil					1
#define INCLUDE_xTaskGetSchedulerState			1
#define INCLUDE_xTaskGetCurrentTaskHandle		1
#define INCLUDE_uxTaskGetStackHighWaterMark		1
#define INCLUDE_xSemaphoreGetMutexHolder		1

extern void vAssertCalled( unsigned long ulLine, const char * const pcFileName );
#define configASSERT( x ) if( ( x ) == 0 ) vAssertCalled( __LINE__, __FILE__ )

/* STM32H755 Cortex-M4. SystemCoreClock is this core's clock once HAL_Init()
 * ran after the M7 set the clocks (main.c). 4 NVIC priority bits; interrupts
 * at 5 or below (numerically >= 5) may use the FromISR API. The HSEM interrupt
 * (common/HsemSignal.cpp) runs at 6. */
#include <stdint.h>
extern uint32_t SystemCoreClock;
#define configCPU_CLOCK_HZ						( SystemCoreClock )
#define configPRIO_BITS							4
#define configKERNEL_INTERRUPT_PRIORITY			( 15 << ( 8 - configPRIO_BITS ) )
#define configMAX_SYSCALL_INTERRUPT_PRIORITY	( 5 << ( 8 - configPRIO_BITS ) )

/* The startup code's CMSIS handler names. SysTick_Handler is in
 * stm32h7xx_it.c: it also drives the HAL tick. */
#define vPortSVCHandler		SVC_Handler
#define xPortPendSVHandler	PendSV_Handler

#endif /* FREERTOS_CONFIG_H */
