/// @file board.c
/// Pumptron on the NUCLEO-H755ZI-Q, Cortex-M7: LEDs and the console UART.
/// From the board sample (example/sample-projects/boards/stm32h755-nucleo,
/// cm7/bsp.c) without its test-suite parts. The LEDs are the M4's once it
/// runs (H755Board); this core sets their pins up before it releases the M4
/// (system.c), and lights the red one itself only when it halts.

#include "board.h"
#include "FreeRTOS.h"
#include "semphr.h"
#include "task.h"
#include <stdio.h>

// --------------------------------------------------------------------------
// LEDs
// --------------------------------------------------------------------------
#define LED_GREEN_PIN  GPIO_PIN_0     // LD1, PB0
#define LED_RED_PIN    GPIO_PIN_14    // LD3, PB14

static uint16_t LedPin(BoardLed led) { return led == LED_GREEN ? LED_GREEN_PIN : LED_RED_PIN; }

void BoardLedSet(BoardLed led, int on)
{
    HAL_GPIO_WritePin(GPIOB, LedPin(led), on ? GPIO_PIN_SET : GPIO_PIN_RESET);
}

void BoardLedToggle(BoardLed led) { HAL_GPIO_TogglePin(GPIOB, LedPin(led)); }

void BoardBusyWaitMs(uint32_t ms)
{
    // Works with interrupts off: about 400 cycles per inner loop pass at 400 MHz
    for (volatile uint32_t i = 0; i < ms * 100000u; i++) {}
}

void BoardFatal(void)
{
    __disable_irq();
    __HAL_RCC_GPIOB_CLK_ENABLE();
    GPIO_InitTypeDef g = {0};
    g.Pin = LED_RED_PIN;
    g.Mode = GPIO_MODE_OUTPUT_PP;
    HAL_GPIO_Init(GPIOB, &g);
    HAL_GPIO_WritePin(GPIOB, LED_RED_PIN, GPIO_PIN_SET);
    for (;;) {}
}

// --------------------------------------------------------------------------
// Console: USART3 on the ST-LINK virtual COM port
// --------------------------------------------------------------------------
static UART_HandleTypeDef s_console;
static volatile int s_consoleReady;
static SemaphoreHandle_t s_consoleMutex;
static StaticSemaphore_t s_consoleMutexBuf;

void BoardInit(void)
{
    __HAL_RCC_GPIOB_CLK_ENABLE();
    __HAL_RCC_GPIOD_CLK_ENABLE();
    __HAL_RCC_USART3_CLK_ENABLE();

    GPIO_InitTypeDef g = {0};
    g.Pin = LED_GREEN_PIN | LED_RED_PIN;
    g.Mode = GPIO_MODE_OUTPUT_PP;
    g.Speed = GPIO_SPEED_FREQ_LOW;
    HAL_GPIO_Init(GPIOB, &g);

    g.Pin = GPIO_PIN_8 | GPIO_PIN_9;    // USART3 TX, RX
    g.Mode = GPIO_MODE_AF_PP;
    g.Pull = GPIO_PULLUP;
    g.Speed = GPIO_SPEED_FREQ_HIGH;
    g.Alternate = GPIO_AF7_USART3;
    HAL_GPIO_Init(GPIOD, &g);

    s_console.Instance = USART3;
    s_console.Init.BaudRate = BOARD_CONSOLE_BAUD;
    s_console.Init.WordLength = UART_WORDLENGTH_8B;
    s_console.Init.StopBits = UART_STOPBITS_1;
    s_console.Init.Parity = UART_PARITY_NONE;
    s_console.Init.Mode = UART_MODE_TX_RX;
    s_console.Init.HwFlowCtl = UART_HWCONTROL_NONE;
    s_console.Init.OverSampling = UART_OVERSAMPLING_16;
    s_console.Init.ClockPrescaler = UART_PRESCALER_DIV1;
    if (HAL_UART_Init(&s_console) != HAL_OK)
        BoardFatal();
    s_consoleReady = 1;

    s_consoleMutex = xSemaphoreCreateMutexStatic(&s_consoleMutexBuf);
}

// Polled writes to the USART's registers, not HAL_UART_Transmit(): HAL's
// state and lock would drop the output of a fault that interrupts a print
// (HAL_BUSY). This works from any context, interrupts on or off.
static void ConsoleSend(const char* buf, int len)
{
    if (!s_consoleReady)
        return;     // before BoardInit(): nothing to send on
    for (int i = 0; i < len; i++) {
        while (!(USART3->ISR & USART_ISR_TXE_TXFNF)) {}
        USART3->TDR = (uint8_t)buf[i];
    }
}

/// Wait until the last byte has left the wire
void BoardConsoleFlush(void)
{
    if (s_consoleReady)
        while (!(USART3->ISR & USART_ISR_TC)) {}
}

/// An ordinary task, free to block: not an interrupt, and interrupts not
/// masked by PRIMASK or by BASEPRI (taskDISABLE_INTERRUPTS() and FreeRTOS
/// critical sections use BASEPRI on this port).
static int InBlockingTaskContext(void)
{
    return __get_IPSR() == 0 && __get_PRIMASK() == 0 && __get_BASEPRI() == 0 &&
           xTaskGetSchedulerState() == taskSCHEDULER_RUNNING;
}

int BoardWrite(const char* buf, int len)
{
    const int lock = s_consoleMutex && InBlockingTaskContext();
    if (lock)
        xSemaphoreTake(s_consoleMutex, portMAX_DELAY);

    // "\n" -> "\r\n" for terminals
    int start = 0;
    for (int i = 0; i < len; i++) {
        if (buf[i] == '\n') {
            if (i > start)
                ConsoleSend(buf + start, i - start);
            ConsoleSend("\r\n", 2);
            start = i + 1;
        }
    }
    if (len > start)
        ConsoleSend(buf + start, len - start);

    if (lock)
        xSemaphoreGive(s_consoleMutex);
    return len;
}

