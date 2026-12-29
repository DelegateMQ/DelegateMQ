/// @file main.cpp
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Single unified CAN / ISO-TP loopback application that conditionally
/// compiles across four targets:
///
///   -DCAN_TARGET_STM32H755   NUCLEO-H755ZI-Q (CM7, FreeRTOS, FDCAN1 internal loopback, Classic + CAN-FD)
///   -DCAN_TARGET_STM32F4     STM32F4 Discovery (STM32F407VG, FreeRTOS, CAN1 loopback, Classic 8 B)
///   -DCAN_TARGET_ESP32S3     ESP32-S3 DevKitC (ESP-IDF FreeRTOS, TWAI NO_ACK + selfReception, Classic 8 B)
///   (default / host)         Linux SocketCAN (`vcan0`/`can0` Classic + FD) or `--mock` zero-hardware self-echo
///
/// All four targets execute the exact same `can_loopback::RunCanLoopbackApp()`
/// test suite in `CanLoopbackApp.h` (multi-frame ISO-TP + LinkNode + DataBus + ServiceLink RPC).

#include "CanLoopbackApp.h"

#include <cstdio>
#include <cstring>

// ===========================================================================
// TARGET 1: NUCLEO-H755ZI-Q (Cortex-M7, FreeRTOS, STM32 HAL FDCAN1)
// ===========================================================================
#if defined(CAN_TARGET_STM32H755)

#include "board.h"
#include "FreeRTOS.h"
#include "task.h"
#include "timers.h"
#include "delegate-mq/port/transport/can/Stm32FdcanBus.h"

extern "C" {
FDCAN_HandleTypeDef hfdcan1;
}

static dmq::transport::Stm32FdcanBus<32u>* s_fdcanBus = nullptr;

extern "C" void HAL_FDCAN_MspInit(FDCAN_HandleTypeDef* hfdcan)
{
    if (hfdcan->Instance != FDCAN1)
        return;

    __HAL_RCC_FDCAN_CLK_ENABLE();
    // Internal loopback needs no external GPIO pins; configure NVIC for RX FIFO0.
    // Priority 6 >= configLIBRARY_MAX_SYSCALL_INTERRUPT_PRIORITY (5).
    HAL_NVIC_SetPriority(FDCAN1_IT0_IRQn, 6, 0);
    HAL_NVIC_EnableIRQ(FDCAN1_IT0_IRQn);
}

extern "C" void HAL_FDCAN_RxFifo0Callback(FDCAN_HandleTypeDef* hfdcan, uint32_t RxFifo0ITs)
{
    if (s_fdcanBus && hfdcan->Instance == FDCAN1 && (RxFifo0ITs & FDCAN_IT_RX_FIFO0_NEW_MESSAGE) != 0u) {
        s_fdcanBus->OnRxFifoCallbackFromIsr();
    }
}

static void SystemClock_Config()
{
    RCC_OscInitTypeDef osc = {};
    RCC_ClkInitTypeDef clk = {};
    RCC_PeriphCLKInitTypeDef periph = {};

    __HAL_PWR_VOLTAGESCALING_CONFIG(PWR_REGULATOR_VOLTAGE_SCALE1);
    while (!__HAL_PWR_GET_FLAG(PWR_FLAG_VOSRDY)) {}

    // 8 MHz HSE bypass -> PLLM=4 (2 MHz) -> PLLN=400 (800 MHz VCO):
    //   PLL1P = 400 MHz (SYSCLK)
    //   PLL1Q =  80 MHz (FDCAN kernel clock, <= 100 MHz max)
    osc.OscillatorType = RCC_OSCILLATORTYPE_HSE;
    osc.HSEState       = RCC_HSE_BYPASS;
    osc.HSIState       = RCC_HSI_OFF;
    osc.CSIState       = RCC_CSI_OFF;
    osc.PLL.PLLState   = RCC_PLL_ON;
    osc.PLL.PLLSource  = RCC_PLLSOURCE_HSE;
    osc.PLL.PLLM       = 4;
    osc.PLL.PLLN       = 400;
    osc.PLL.PLLFRACN   = 0;
    osc.PLL.PLLP       = 2;
    osc.PLL.PLLQ       = 10;
    osc.PLL.PLLR       = 2;
    osc.PLL.PLLVCOSEL  = RCC_PLL1VCOWIDE;
    osc.PLL.PLLRGE     = RCC_PLL1VCIRANGE_1;
    if (HAL_RCC_OscConfig(&osc) != HAL_OK)
        BoardFatal();

    clk.ClockType      = RCC_CLOCKTYPE_SYSCLK | RCC_CLOCKTYPE_HCLK | RCC_CLOCKTYPE_D1PCLK1 |
                         RCC_CLOCKTYPE_PCLK1  | RCC_CLOCKTYPE_PCLK2 | RCC_CLOCKTYPE_D3PCLK1;
    clk.SYSCLKSource   = RCC_SYSCLKSOURCE_PLLCLK;
    clk.SYSCLKDivider  = RCC_SYSCLK_DIV1;
    clk.AHBCLKDivider  = RCC_HCLK_DIV2;
    clk.APB3CLKDivider = RCC_APB3_DIV2;
    clk.APB1CLKDivider = RCC_APB1_DIV2;
    clk.APB2CLKDivider = RCC_APB2_DIV2;
    clk.APB4CLKDivider = RCC_APB4_DIV2;
    if (HAL_RCC_ClockConfig(&clk, FLASH_LATENCY_4) != HAL_OK)
        BoardFatal();

    periph.PeriphClockSelection = RCC_PERIPHCLK_FDCAN;
    periph.FdcanClockSelection  = RCC_FDCANCLKSOURCE_PLL;
    if (HAL_RCCEx_PeriphCLKConfig(&periph) != HAL_OK)
        BoardFatal();

    __HAL_RCC_CSI_ENABLE();
    while (__HAL_RCC_GET_FLAG(RCC_FLAG_CSIRDY) == RESET) {}
    __HAL_RCC_SYSCFG_CLK_ENABLE();
    HAL_EnableCompensationCell();
}

static void MX_FDCAN1_Init()
{
    // 80 MHz kernel clock:
    //   Nominal 500 kbps: 80 MHz / (4 * (1 + 31 + 8)) = 500 kbps (80% SP)
    //   Data    2 Mbps:   80 MHz / (4 * (1 +  7 + 2)) = 2 Mbps   (80% SP)
    hfdcan1.Instance                  = FDCAN1;
    hfdcan1.Init.FrameFormat          = FDCAN_FRAME_FD_BRS;
    hfdcan1.Init.Mode                 = FDCAN_MODE_INTERNAL_LOOPBACK;
    hfdcan1.Init.AutoRetransmission   = ENABLE;
    hfdcan1.Init.TransmitPause        = DISABLE;
    hfdcan1.Init.ProtocolException    = DISABLE;
    hfdcan1.Init.NominalPrescaler     = 4;
    hfdcan1.Init.NominalSyncJumpWidth = 8;
    hfdcan1.Init.NominalTimeSeg1      = 31;
    hfdcan1.Init.NominalTimeSeg2      = 8;
    hfdcan1.Init.DataPrescaler        = 4;
    hfdcan1.Init.DataSyncJumpWidth    = 2;
    hfdcan1.Init.DataTimeSeg1         = 7;
    hfdcan1.Init.DataTimeSeg2         = 2;
    hfdcan1.Init.MessageRAMOffset     = 0;
    hfdcan1.Init.StdFiltersNbr        = 0;
    hfdcan1.Init.ExtFiltersNbr        = 0;
    hfdcan1.Init.RxFifo0ElmtsNbr      = 16;
    hfdcan1.Init.RxFifo0ElmtSize      = FDCAN_DATA_BYTES_64;
    hfdcan1.Init.RxFifo1ElmtsNbr      = 0;
    hfdcan1.Init.RxFifo1ElmtSize      = FDCAN_DATA_BYTES_8;
    hfdcan1.Init.RxBuffersNbr         = 0;
    hfdcan1.Init.RxBufferSize         = FDCAN_DATA_BYTES_8;
    hfdcan1.Init.TxEventsNbr          = 0;
    hfdcan1.Init.TxBuffersNbr         = 0;
    hfdcan1.Init.TxFifoQueueElmtsNbr  = 16;
    hfdcan1.Init.TxFifoQueueMode      = FDCAN_TX_FIFO_OPERATION;
    hfdcan1.Init.TxElmtSize           = FDCAN_DATA_BYTES_64;

    if (HAL_FDCAN_Init(&hfdcan1) != HAL_OK)
        BoardFatal();
    if (HAL_FDCAN_ConfigGlobalFilter(&hfdcan1,
            FDCAN_ACCEPT_IN_RX_FIFO0, FDCAN_ACCEPT_IN_RX_FIFO0,
            FDCAN_FILTER_REMOTE, FDCAN_FILTER_REMOTE) != HAL_OK)
        BoardFatal();
    if (HAL_FDCAN_ActivateNotification(&hfdcan1, FDCAN_IT_RX_FIFO0_NEW_MESSAGE, 0) != HAL_OK)
        BoardFatal();
    if (HAL_FDCAN_Start(&hfdcan1) != HAL_OK)
        BoardFatal();
}

static void DmqTimerTick(TimerHandle_t)
{
    dmq::util::Timer::ProcessTimers();
}

static void MainTask(void*)
{
    static StaticTimer_t s_timerBuf;
    TimerHandle_t tmr = xTimerCreateStatic("DmqTmr", pdMS_TO_TICKS(5), pdTRUE, nullptr, DmqTimerTick, &s_timerBuf);
    xTimerStart(tmr, portMAX_DELAY);

    auto bus = std::make_unique<dmq::transport::Stm32FdcanBus<32u>>();
    s_fdcanBus = bus.get();
    MX_FDCAN1_Init();
    bus->Attach(&hfdcan1, FDCAN_RX_FIFO0, /*enableFd=*/true, /*enableBrs=*/true, /*isrDriven=*/true);

    const bool ok = can_loopback::RunCanLoopbackApp(*bus, /*testFd=*/true, "NUCLEO-H755ZI-Q (CM7, FDCAN1 internal loopback)");
    bus->Detach();
    s_fdcanBus = nullptr;
    BspExit(ok ? 0 : 1);
}

int main()
{
    SCB->SHCSR |= SCB_SHCSR_MEMFAULTENA_Msk | SCB_SHCSR_BUSFAULTENA_Msk | SCB_SHCSR_USGFAULTENA_Msk;
    SCB_EnableICache();
    SCB_EnableDCache();

    HAL_Init();
    SystemClock_Config();
    BoardInit();

    static StackType_t  s_mainStack[2048];
    static StaticTask_t s_mainTcb;
    xTaskCreateStatic(MainTask, "CanMain", 2048, nullptr, tskIDLE_PRIORITY + 2, s_mainStack, &s_mainTcb);
    vTaskStartScheduler();
    for (;;) {}
}

// ===========================================================================
// TARGET 2: STM32F4 Discovery (STM32F407VG, FreeRTOS, STM32 HAL bxCAN1)
// ===========================================================================
#elif defined(CAN_TARGET_STM32F4)

#include "stm32f4xx_hal.h"
#include "FreeRTOS.h"
#include "task.h"
#include "timers.h"
#include "delegate-mq/port/transport/can/Stm32BxcanBus.h"
#include <new>

extern "C" {
CAN_HandleTypeDef hcan1;
__attribute__((section(".ccmram"), aligned(8))) uint8_t ucHeap[configTOTAL_HEAP_SIZE];
}

// Route C++ allocations through FreeRTOS heap_4 (thread-safe, in CCM RAM)
void* operator new  (size_t n)                                 { void* p = pvPortMalloc(n); configASSERT(p); return p; }
void* operator new[](size_t n)                                 { void* p = pvPortMalloc(n); configASSERT(p); return p; }
void* operator new  (size_t n, const std::nothrow_t&) noexcept { return pvPortMalloc(n); }
void* operator new[](size_t n, const std::nothrow_t&) noexcept { return pvPortMalloc(n); }
void  operator delete  (void* p)                       noexcept { vPortFree(p); }
void  operator delete[](void* p)                       noexcept { vPortFree(p); }
void  operator delete  (void* p, size_t)               noexcept { vPortFree(p); }
void  operator delete[](void* p, size_t)               noexcept { vPortFree(p); }

static dmq::transport::Stm32BxcanBus<32u>* s_bxcanBus = nullptr;
static UART_HandleTypeDef s_huart6;
static volatile int s_uartReady = 0;

static void ConsoleInit()
{
    __HAL_RCC_USART6_CLK_ENABLE();
    __HAL_RCC_GPIOC_CLK_ENABLE();

    GPIO_InitTypeDef g = {};
    g.Pin       = GPIO_PIN_6 | GPIO_PIN_7;  // USART6 TX (PC6), RX (PC7)
    g.Mode      = GPIO_MODE_AF_PP;
    g.Pull      = GPIO_PULLUP;
    g.Speed     = GPIO_SPEED_FREQ_VERY_HIGH;
    g.Alternate = GPIO_AF8_USART6;
    HAL_GPIO_Init(GPIOC, &g);

    s_huart6.Instance          = USART6;
    s_huart6.Init.BaudRate     = 115200;
    s_huart6.Init.WordLength   = UART_WORDLENGTH_8B;
    s_huart6.Init.StopBits     = UART_STOPBITS_1;
    s_huart6.Init.Parity       = UART_PARITY_NONE;
    s_huart6.Init.Mode         = UART_MODE_TX_RX;
    s_huart6.Init.HwFlowCtl    = UART_HWCONTROL_NONE;
    s_huart6.Init.OverSampling = UART_OVERSAMPLING_16;
    if (HAL_UART_Init(&s_huart6) == HAL_OK) {
        s_uartReady = 1;
    }
}

extern "C" void F4ConsoleWrite(const char* ptr, int len)
{
    for (int i = 0; i < len; ++i) {
        const uint8_t ch = static_cast<uint8_t>(ptr[i]);
        ITM_SendChar(ch);
        if (s_uartReady) {
            if (ch == '\n') {
                while ((USART6->SR & USART_SR_TXE) == 0u) {}
                USART6->DR = '\r';
            }
            while ((USART6->SR & USART_SR_TXE) == 0u) {}
            USART6->DR = ch;
        }
    }
}

// Discovery LEDs: PD12 green (pass), PD14 red (fail)
static constexpr uint16_t LED_GREEN_PIN = GPIO_PIN_12;
static constexpr uint16_t LED_RED_PIN   = GPIO_PIN_14;

static void LedsInit()
{
    __HAL_RCC_GPIOD_CLK_ENABLE();
    GPIO_InitTypeDef g = {};
    g.Pin   = LED_GREEN_PIN | LED_RED_PIN;
    g.Mode  = GPIO_MODE_OUTPUT_PP;
    g.Pull  = GPIO_NOPULL;
    g.Speed = GPIO_SPEED_FREQ_LOW;
    HAL_GPIO_Init(GPIOD, &g);
}

static void Error_Handler()
{
    __disable_irq();
    LedsInit();
    HAL_GPIO_WritePin(GPIOD, LED_RED_PIN, GPIO_PIN_SET);
    for (;;) {}
}

extern "C" void HAL_CAN_MspInit(CAN_HandleTypeDef* hcan)
{
    if (hcan->Instance != CAN1)
        return;

    __HAL_RCC_CAN1_CLK_ENABLE();
    __HAL_RCC_GPIOB_CLK_ENABLE();

    // Mux PB8 (free on STM32F4 Discovery) as CAN1_RX (AF9) with internal pull-up
    // so bxCAN sees recessive (1) and exits Initialization Mode with zero external wiring.
    GPIO_InitTypeDef g = {};
    g.Pin       = GPIO_PIN_8;
    g.Mode      = GPIO_MODE_AF_PP;
    g.Pull      = GPIO_PULLUP;
    g.Speed     = GPIO_SPEED_FREQ_VERY_HIGH;
    g.Alternate = GPIO_AF9_CAN1;
    HAL_GPIO_Init(GPIOB, &g);

    // Priority 6 >= configLIBRARY_MAX_SYSCALL_INTERRUPT_PRIORITY (5).
    HAL_NVIC_SetPriority(CAN1_RX0_IRQn, 6, 0);
    HAL_NVIC_EnableIRQ(CAN1_RX0_IRQn);
}

extern "C" void HAL_CAN_RxFifo0MsgPendingCallback(CAN_HandleTypeDef* hcan)
{
    if (s_bxcanBus && hcan->Instance == CAN1) {
        s_bxcanBus->OnRxFifoCallbackFromIsr(hcan);
    }
}

static void SystemClock_Config()
{
    RCC_OscInitTypeDef osc = {};
    RCC_ClkInitTypeDef clk = {};

    __HAL_RCC_PWR_CLK_ENABLE();
    __HAL_PWR_VOLTAGESCALING_CONFIG(PWR_REGULATOR_VOLTAGE_SCALE1);

    // 8 MHz HSE -> 168 MHz SYSCLK, APB1 = 42 MHz, APB2 = 84 MHz
    osc.OscillatorType = RCC_OSCILLATORTYPE_HSE;
    osc.HSEState       = RCC_HSE_ON;
    osc.PLL.PLLState   = RCC_PLL_ON;
    osc.PLL.PLLSource  = RCC_PLLSOURCE_HSE;
    osc.PLL.PLLM       = 8;
    osc.PLL.PLLN       = 336;
    osc.PLL.PLLP       = RCC_PLLP_DIV2;
    osc.PLL.PLLQ       = 7;
    if (HAL_RCC_OscConfig(&osc) != HAL_OK)
        Error_Handler();

    clk.ClockType      = RCC_CLOCKTYPE_SYSCLK | RCC_CLOCKTYPE_HCLK | RCC_CLOCKTYPE_PCLK1 | RCC_CLOCKTYPE_PCLK2;
    clk.SYSCLKSource   = RCC_SYSCLKSOURCE_PLLCLK;
    clk.AHBCLKDivider  = RCC_SYSCLK_DIV1;
    clk.APB1CLKDivider = RCC_HCLK_DIV4;
    clk.APB2CLKDivider = RCC_HCLK_DIV2;
    if (HAL_RCC_ClockConfig(&clk, FLASH_LATENCY_5) != HAL_OK)
        Error_Handler();
}

static void MX_CAN1_Init()
{
    // APB1 = 42 MHz -> 42 MHz / (6 * (1 + 11 + 2)) = 500 kbps.
    // CAN_MODE_SILENT_LOOPBACK disconnects CAN1_RX/CAN1_TX from external pins
    // so zero-wiring self-tests exit Initialization Mode without an external transceiver.
    hcan1.Instance                  = CAN1;
    hcan1.Init.Prescaler            = 6;
    hcan1.Init.Mode                 = CAN_MODE_SILENT_LOOPBACK;
    hcan1.Init.SyncJumpWidth        = CAN_SJW_1TQ;
    hcan1.Init.TimeSeg1             = CAN_BS1_11TQ;
    hcan1.Init.TimeSeg2             = CAN_BS2_2TQ;
    hcan1.Init.TimeTriggeredMode    = DISABLE;
    hcan1.Init.AutoBusOff           = DISABLE;
    hcan1.Init.AutoWakeUp           = DISABLE;
    hcan1.Init.AutoRetransmission   = ENABLE;
    hcan1.Init.ReceiveFifoLocked    = DISABLE;
    hcan1.Init.TransmitFifoPriority = ENABLE;   // Preserve FIFO TX order for ISO-TP CFs!

    if (HAL_CAN_Init(&hcan1) != HAL_OK)
        Error_Handler();

    // bxCAN drops all RX frames unless at least one acceptance filter bank is enabled
    CAN_FilterTypeDef filter = {};
    filter.FilterBank           = 0;
    filter.FilterMode           = CAN_FILTERMODE_IDMASK;
    filter.FilterScale          = CAN_FILTERSCALE_32BIT;
    filter.FilterIdHigh         = 0x0000;
    filter.FilterIdLow          = 0x0000;
    filter.FilterMaskIdHigh     = 0x0000;
    filter.FilterMaskIdLow      = 0x0000;
    filter.FilterFIFOAssignment = CAN_RX_FIFO0;
    filter.FilterActivation     = ENABLE;
    filter.SlaveStartFilterBank = 14;
    if (HAL_CAN_ConfigFilter(&hcan1, &filter) != HAL_OK)
        Error_Handler();

    if (HAL_CAN_ActivateNotification(&hcan1, CAN_IT_RX_FIFO0_MSG_PENDING) != HAL_OK)
        Error_Handler();
    if (HAL_CAN_Start(&hcan1) != HAL_OK)
        Error_Handler();
}

static void DmqTimerTick(TimerHandle_t)
{
    dmq::util::Timer::ProcessTimers();
}

static void MainTask(void*)
{
    static StaticTimer_t s_timerBuf;
    TimerHandle_t tmr = xTimerCreateStatic("DmqTmr", pdMS_TO_TICKS(5), pdTRUE, nullptr, DmqTimerTick, &s_timerBuf);
    xTimerStart(tmr, portMAX_DELAY);

    auto bus = std::make_unique<dmq::transport::Stm32BxcanBus<32u>>();
    s_bxcanBus = bus.get();
    MX_CAN1_Init();
    bus->Attach(&hcan1, CAN_RX_FIFO0, /*isrDriven=*/true);

    const bool ok = can_loopback::RunCanLoopbackApp(*bus, /*testFd=*/false, "STM32F4 Discovery (bxCAN1 loopback)");
    bus->Detach();
    s_bxcanBus = nullptr;

    HAL_GPIO_WritePin(GPIOD, LED_GREEN_PIN, ok ? GPIO_PIN_SET : GPIO_PIN_RESET);
    HAL_GPIO_WritePin(GPIOD, LED_RED_PIN,   ok ? GPIO_PIN_RESET : GPIO_PIN_SET);
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

extern "C" void vAssertCalled(const char*, unsigned long) { Error_Handler(); }
extern "C" void vApplicationMallocFailedHook(void)        { Error_Handler(); }
extern "C" void vApplicationStackOverflowHook(TaskHandle_t, char*) { Error_Handler(); }

extern "C" void vApplicationGetIdleTaskMemory(StaticTask_t** tcb, StackType_t** stack, configSTACK_DEPTH_TYPE* size)
{
    static StaticTask_t t;
    static StackType_t  s[configMINIMAL_STACK_SIZE];
    *tcb = &t; *stack = s; *size = configMINIMAL_STACK_SIZE;
}

extern "C" void vApplicationGetTimerTaskMemory(StaticTask_t** tcb, StackType_t** stack, configSTACK_DEPTH_TYPE* size)
{
    static StaticTask_t t;
    static StackType_t  s[configTIMER_TASK_STACK_DEPTH];
    *tcb = &t; *stack = s; *size = configTIMER_TASK_STACK_DEPTH;
}

int main()
{
    HAL_Init();
    SystemClock_Config();
    LedsInit();
    ConsoleInit();

    static StackType_t  s_mainStack[1536];
    static StaticTask_t s_mainTcb;
    xTaskCreateStatic(MainTask, "CanMain", 1536, nullptr, tskIDLE_PRIORITY + 2, s_mainStack, &s_mainTcb);
    vTaskStartScheduler();
    for (;;) {}
}

// ===========================================================================
// TARGET 3: ESP32-S3 DevKitC (ESP-IDF FreeRTOS, TWAI NO_ACK + selfReception)
// ===========================================================================
#elif defined(CAN_TARGET_ESP32S3)

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/timers.h"
#include "driver/gpio.h"
#include "driver/twai.h"
#include "esp_err.h"
#include "delegate-mq/port/transport/can/Esp32TwaiBus.h"

static void DmqTimerTick(TimerHandle_t)
{
    dmq::util::Timer::ProcessTimers();
}

extern "C" void app_main(void)
{
    TimerHandle_t tmr = xTimerCreate("DmqTmr", pdMS_TO_TICKS(5), pdTRUE, nullptr, DmqTimerTick);
    xTimerStart(tmr, portMAX_DELAY);

    // Route both TX and RX to GPIO 4 (free on ESP32-S3-DevKitC-1, avoiding USB 19/20 and
    // octal PSRAM 35-37). ESP-IDF's twai_configure_gpio enables input + output on the pin
    // via the GPIO matrix, so TX loops straight back into RX with zero external wiring.
    // TWAI_MODE_NO_ACK + selfReception=true completes self-reception without another node.
    twai_general_config_t g_config = TWAI_GENERAL_CONFIG_DEFAULT(GPIO_NUM_4, GPIO_NUM_4, TWAI_MODE_NO_ACK);
    g_config.tx_queue_len = 16;
    g_config.rx_queue_len = 32;
    twai_timing_config_t  t_config = TWAI_TIMING_CONFIG_500KBITS();
    twai_filter_config_t  f_config = TWAI_FILTER_CONFIG_ACCEPT_ALL();

    ESP_ERROR_CHECK(twai_driver_install(&g_config, &t_config, &f_config));
    ESP_ERROR_CHECK(twai_start());

    dmq::transport::Esp32TwaiBus bus;
    bus.Attach(/*selfReception=*/true, /*txTimeoutMs=*/50u);

    const bool ok = can_loopback::RunCanLoopbackApp(bus, /*testFd=*/false, "ESP32-S3 DevKitC (TWAI NO_ACK self-reception)");

    bus.Detach();
    twai_stop();
    twai_driver_uninstall();

    std::printf("ESP32-S3 CAN loopback %s. Halting.\n", ok ? "PASSED" : "FAILED");
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

// ===========================================================================
// TARGET 4: Host (Linux SocketCAN `vcan0`/`can0` OR `--mock` zero-hardware)
// ===========================================================================
#else

#include <atomic>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <thread>

#if defined(__linux__)
#include "delegate-mq/port/transport/can/SocketCanBus.h"
#endif

namespace {

/// @brief Zero-hardware self-echoing `ICanBus` mirroring hardware loopback
/// (every transmitted frame is echoed straight into its own RX queue).
class SelfEchoCanBus : public dmq::transport::ICanBus
{
public:
    explicit SelfEchoCanBus(bool supportFd) : m_supportFd(supportFd) {}

    int SendFrame(const dmq::transport::CanFrame& frame) override
    {
        {
            std::lock_guard<std::mutex> lock(m_mtx);
            m_rx.push_back(frame);
        }
        m_sem.Signal();
        return 0;
    }

    int RecvFrame(dmq::transport::CanFrame& frame, uint32_t timeoutMs) override
    {
        for (;;) {
            {
                std::lock_guard<std::mutex> lock(m_mtx);
                if (!m_rx.empty()) {
                    frame = m_rx.front();
                    m_rx.pop_front();
                    return 0;
                }
            }
            if (timeoutMs == 0u) {
                return dmq::transport::ITransport::RECEIVE_NO_DATA;
            }
            if (!m_sem.Wait(std::chrono::milliseconds(timeoutMs))) {
                return dmq::transport::ITransport::RECEIVE_NO_DATA;
            }
        }
    }

    uint8_t MaxFrameLen() const override
    {
        return m_supportFd ? dmq::transport::CanFrame::FD_MAX_LEN
                           : dmq::transport::CanFrame::CLASSIC_MAX_LEN;
    }

private:
    bool m_supportFd;
    std::mutex m_mtx;
    std::deque<dmq::transport::CanFrame> m_rx;
    dmq::Semaphore m_sem;
};

} // namespace

int main(int argc, char* argv[])
{
    bool forceMock = false;
    bool enableFd  = true;
    const char* iface = "vcan0";
    bool explicitIf = false;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--mock") == 0) {
            forceMock = true;
        } else if (std::strcmp(argv[i], "--classic-only") == 0) {
            enableFd = false;
        } else if (std::strcmp(argv[i], "--fd") == 0) {
            enableFd = true;
        } else if (std::strcmp(argv[i], "--if") == 0 && (i + 1) < argc) {
            iface = argv[++i];
            explicitIf = true;
        } else if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0) {
            std::printf("Usage: %s [--if <vcan0|can0>] [--fd | --classic-only] [--mock]\n", argv[0]);
            return 0;
        }
        // Bare numeric arguments (e.g. from scripts/05_run_samples.py) are ignored.
    }

    std::atomic<bool> stopTimer{ false };
    std::thread timerThread([&]() {
        while (!stopTimer.load(std::memory_order_acquire)) {
            dmq::util::Timer::ProcessTimers();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    });

    bool ok = false;

#if defined(__linux__)
    if (!forceMock) {
        dmq::transport::SocketCanBus sockBus;
        if (sockBus.Open(iface, enableFd, /*recvOwnMsgs=*/true) == 0) {
            const bool busFd = (sockBus.MaxFrameLen() >= dmq::transport::CanFrame::FD_MAX_LEN);
            char label[96];
            std::snprintf(label, sizeof(label), "Linux SocketCAN (%s)", iface);
            ok = can_loopback::RunCanLoopbackApp(sockBus, busFd, label);
            sockBus.Close();
        } else if (explicitIf) {
            std::printf("[FAIL] Could not open SocketCAN interface '%s'.\n"
                        "       Create vcan0 with:\n"
                        "         sudo modprobe vcan && sudo ip link add dev vcan0 type vcan && sudo ip link set up vcan0 mtu 72\n",
                iface);
            ok = false;
        } else {
            std::printf("[INFO] SocketCAN interface '%s' unavailable; falling back to --mock self-echo.\n", iface);
            SelfEchoCanBus mockBus(enableFd);
            ok = can_loopback::RunCanLoopbackApp(mockBus, enableFd, "Linux Host (--mock fallback)");
        }
    } else
#endif
    {
        (void)forceMock;
        (void)iface;
        (void)explicitIf;
        SelfEchoCanBus mockBus(enableFd);
        ok = can_loopback::RunCanLoopbackApp(mockBus, enableFd, "Host (--mock self-echo)");
    }

    stopTimer.store(true, std::memory_order_release);
    timerThread.join();
    return ok ? 0 : 1;
}

#endif
