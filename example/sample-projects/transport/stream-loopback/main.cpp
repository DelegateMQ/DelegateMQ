/// @file main.cpp
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Unified FramedStreamTransport adapter hardware & loopback sample
/// conditionally compiling across four targets:
///
///   -DSTREAM_TARGET_ESP32S3    ESP32-S3 DevKitC:
///                                1. Esp32UartTransport on real UART1 silicon loopback
///                                2. Rs485Transport on UART1 + real GPIO6 DE pin + uart_wait_tx_done
///                                3. SpiTransport on real SPI3 DMA (1 MHz, GPIO14 MOSI=MISO matrix)
///                                4. Live Esp32UsbSerialJtagTransport echo responder on native USB
///   -DSTREAM_TARGET_STM32H755  NUCLEO-H755ZI-Q (CM7): RS-485 (real PB1 DE pin) + Stm32UsbCdc + SpiTransport LinkNode
///   -DSTREAM_TARGET_STM32F4    STM32F4 Discovery (F407): RS-485 (real PD13 DE pin) + Stm32UsbCdc + SpiTransport LinkNode
///   (default / host)           Runs portable RS-485 / Stm32UsbCdc / SpiTransport LinkNode tests,
///                              or `--serial <COMx|/dev/ttyACMx>` to exchange live DelegateMQ frames
///                              over USB-CDC / UART with a connected MCU (e.g. ESP32-S3 Test 4).

#include "StreamLoopbackApp.h"

#include <cstdio>
#include <cstring>

// ===========================================================================
// TARGET 1: ESP32-S3 DevKitC (REAL UART1 + RS-485 GPIO6 + SPI3 DMA + USB-CDC)
// ===========================================================================
#if defined(STREAM_TARGET_ESP32S3)

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/timers.h"
#include "driver/gpio.h"
#include "driver/uart.h"
#include "driver/spi_master.h"
#include "driver/usb_serial_jtag.h"
#include "esp_rom_gpio.h"
#include "esp_rom_sys.h"
#include "soc/spi_periph.h"
#include "esp_err.h"

#include "delegate-mq/port/transport/esp32-uart/Esp32UartTransport.h"
#include "delegate-mq/port/transport/usb-cdc/Esp32UsbSerialJtagTransport.h"

static constexpr gpio_num_t RS485_DE_GPIO  = GPIO_NUM_6;
static constexpr gpio_num_t SPI_LOOP_GPIO  = GPIO_NUM_14;
static constexpr gpio_num_t SPI_SCLK_GPIO  = GPIO_NUM_13;

static void DmqTimerTick(TimerHandle_t)
{
    dmq::util::Timer::ProcessTimers();
}

/// Real ESP32-S3 SPI3 DMA master link with MOSI looped to MISO via GPIO14 matrix.
class Esp32SpiLoopLink : public dmq::transport::ISpiLink
{
public:
    bool Init()
    {
        spi_bus_config_t buscfg{};
        buscfg.mosi_io_num     = SPI_LOOP_GPIO;
        buscfg.miso_io_num     = -1;
        buscfg.sclk_io_num     = SPI_SCLK_GPIO;
        buscfg.quadwp_io_num   = -1;
        buscfg.quadhd_io_num   = -1;
        buscfg.max_transfer_sz = 256;

        if (spi_bus_initialize(SPI3_HOST, &buscfg, SPI_DMA_CH_AUTO) != ESP_OK) {
            return false;
        }

        // Route GPIO14 pad output straight back to SPI3 MISO input inside the GPIO matrix
        gpio_input_enable(SPI_LOOP_GPIO);
        esp_rom_gpio_connect_in_signal(SPI_LOOP_GPIO, spi_periph_signal[SPI3_HOST].spiq_in, false);

        spi_device_interface_config_t devcfg{};
        devcfg.clock_speed_hz = 1000000; // 1 MHz
        devcfg.mode           = 0;
        devcfg.spics_io_num   = -1;
        devcfg.queue_size     = 1;

        return spi_bus_add_device(SPI3_HOST, &devcfg, &m_dev) == ESP_OK;
    }

    void Deinit()
    {
        if (m_dev != nullptr) {
            spi_bus_remove_device(m_dev);
            m_dev = nullptr;
            spi_bus_free(SPI3_HOST);
        }
    }

    bool Transfer(const uint8_t* tx, uint8_t* rx, size_t len) override
    {
        if (m_dev == nullptr || len == 0u || len > sizeof(m_dmaTx)) {
            return false;
        }
        std::memcpy(m_dmaTx, tx, len);
        std::memset(m_dmaRx, 0xFFu, len);

        spi_transaction_t t{};
        t.length    = len * 8u;
        t.tx_buffer = m_dmaTx;
        t.rx_buffer = (rx != nullptr) ? m_dmaRx : nullptr;

        if (spi_device_transmit(m_dev, &t) != ESP_OK) {
            return false;
        }
        if (rx != nullptr) {
            std::memcpy(rx, m_dmaRx, len);
        }
        return true;
    }

private:
    spi_device_handle_t m_dev = nullptr;
    alignas(4) uint8_t m_dmaTx[256]{};
    alignas(4) uint8_t m_dmaRx[256]{};
};

extern "C" void app_main(void)
{
    TimerHandle_t tmr = xTimerCreate("DmqTmr", pdMS_TO_TICKS(5), pdTRUE, nullptr, DmqTimerTick);
    xTimerStart(tmr, portMAX_DELAY);

    std::printf("\n============================================================\n");
    std::printf("  DelegateMQ FramedStream Adapters Hardware Self-Test\n");
    std::printf("  Target : ESP32-S3 DevKitC (UART1 + RS-485 + SPI3 DMA + USB-CDC)\n");
    std::printf("============================================================\n");

    bool allOk = true;

    // -----------------------------------------------------------------------
    // 1. Esp32UartTransport on REAL UART_NUM_1 silicon loopback (115200 8N1)
    // -----------------------------------------------------------------------
    uart_config_t ucfg{};
    ucfg.baud_rate  = 115200;
    ucfg.data_bits  = UART_DATA_8_BITS;
    ucfg.parity     = UART_PARITY_DISABLE;
    ucfg.stop_bits  = UART_STOP_BITS_1;
    ucfg.flow_ctrl  = UART_HW_FLOWCTRL_DISABLE;
    ucfg.source_clk = UART_SCLK_DEFAULT;

    ESP_ERROR_CHECK(uart_driver_install(UART_NUM_1, 1024, 1024, 0, nullptr, 0));
    ESP_ERROR_CHECK(uart_param_config(UART_NUM_1, &ucfg));
    ESP_ERROR_CHECK(uart_set_pin(UART_NUM_1, GPIO_NUM_4, GPIO_NUM_5, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
    ESP_ERROR_CHECK(uart_set_loop_back(UART_NUM_1, true));

    {
        auto uartTr = std::make_unique<dmq::transport::Esp32UartTransport<128u>>();
        bool ok = (uartTr->Create(UART_NUM_1) == 0);
        uartTr->SetSendTransport(nullptr);
        uartTr->SetRecvTimeout(std::chrono::milliseconds(500));
        ok = ok && stream_loopback::VerifySelfLoopFrame(*uartTr, 0x101u, 1u, 16u);
        ok = ok && stream_loopback::VerifySelfLoopFrame(*uartTr, 0x102u, 2u, 110u);
        uartTr->Close();
        std::printf("  [%s] Esp32UartTransport (UART1 115200 silicon loopback, 16 B + 110 B)\n",
            ok ? "PASS" : "FAIL");
        allOk = allOk && ok;
    }

    // -----------------------------------------------------------------------
    // 2. Rs485Transport on REAL UART1 + REAL GPIO6 DE pin + uart_wait_tx_done
    // -----------------------------------------------------------------------
    {
        gpio_config_t gc{};
        gc.pin_bit_mask = (1ULL << RS485_DE_GPIO);
        gc.mode         = GPIO_MODE_INPUT_OUTPUT; // INPUT_OUTPUT lets us read back actual pin level
        gc.pull_up_en   = GPIO_PULLUP_DISABLE;
        gc.pull_down_en = GPIO_PULLDOWN_ENABLE;
        ESP_ERROR_CHECK(gpio_config(&gc));

        dmq::transport::Esp32UartByteStream uartStream;
        uartStream.Attach(UART_NUM_1);

        stream_loopback::Rs485GpioHooks gpioHooks{};
        gpioHooks.writePin = [](bool high) { gpio_set_level(RS485_DE_GPIO, high ? 1 : 0); };
        gpioHooks.readPin  = []() -> bool  { return gpio_get_level(RS485_DE_GPIO) != 0; };
        gpioHooks.delayUs  = [](uint32_t us) { esp_rom_delay_us(us); };

        auto flushFn = [](void* ctx) -> bool {
            return static_cast<dmq::transport::Esp32UartByteStream*>(ctx)->WaitTxDone();
        };

        const bool ok = stream_loopback::RunRs485Test(
            uartStream, flushFn, &uartStream, gpioHooks, "ESP32-S3 UART1 + GPIO6 DE");
        uartStream.Detach();
        allOk = allOk && ok;
    }

    uart_driver_delete(UART_NUM_1);

    // -----------------------------------------------------------------------
    // 3. SpiTransport on REAL SPI3 DMA @ 1 MHz (GPIO14 MOSI=MISO matrix)
    // -----------------------------------------------------------------------
    {
        auto spiLink = std::make_unique<Esp32SpiLoopLink>();
        auto spiTr   = std::make_unique<dmq::transport::SpiTransport<128u, 512u>>();
        dmq::transport::SpiTransportConfig scfg{};
        scfg.captureRxDuringTx = true;

        bool ok = spiLink->Init() && (spiTr->Create(*spiLink, scfg) == 0);
        spiTr->SetSendTransport(nullptr);
        spiTr->SetRecvTimeout(std::chrono::milliseconds(500));
        ok = ok && stream_loopback::VerifySelfLoopFrame(*spiTr, 0x201u, 10u, 32u);
        ok = ok && stream_loopback::VerifySelfLoopFrame(*spiTr, 0x202u, 11u, 100u);
        spiTr->Close();
        spiLink->Deinit();
        std::printf("  [%s] SpiTransport (SPI3 DMA 1 MHz GPIO14 matrix loopback, 32 B + 100 B)\n",
            ok ? "PASS" : "FAIL");
        allOk = allOk && ok;
    }

    // -----------------------------------------------------------------------
    // 4. SpiTransport + LinkNode + ServiceLink RPC on ESP32-S3 FreeRTOS SMP
    // -----------------------------------------------------------------------
    allOk = stream_loopback::RunSpiLinkNodeTest() && allOk;

    std::printf("------------------------------------------------------------\n");
    std::printf("  RESULT: %s\n", allOk ? "ALL STREAM LOOPBACK TESTS PASSED" : "FAILED");
    std::printf("  USB-CDC: Entering live Esp32UsbSerialJtagTransport echo mode...\n");
    std::printf("============================================================\n");
    std::fflush(stdout);
    vTaskDelay(pdMS_TO_TICKS(150)); // Let USB console flush final line to host

    // -----------------------------------------------------------------------
    // 5. Live PC <-> ESP32-S3 USB-CDC echo using Esp32UsbSerialJtagTransport
    // -----------------------------------------------------------------------
    usb_serial_jtag_driver_config_t jtagCfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    jtagCfg.rx_buffer_size = 1024;
    jtagCfg.tx_buffer_size = 1024;
    if (usb_serial_jtag_driver_install(&jtagCfg) == ESP_OK) {
        auto cdcTr = std::make_unique<dmq::transport::Esp32UsbSerialJtagTransport<256u>>();
        if (cdcTr->Create(200u) == 0) {
            cdcTr->SetSendTransport(nullptr);
            cdcTr->SetRecvTimeout(std::chrono::milliseconds(100));
            for (;;) {
                dmq::ByteReader br;
                dmq::transport::DmqHeader hdr;
                if (cdcTr->Receive(br, hdr) == 0) {
                    dmq::ByteWriter reply;
                    if (br.size() > 0u) {
                        reply.write(br.data(), br.size());
                    }
                    // Echo payload back with id + 1, same seqNum
                    (void)cdcTr->Send(reply, dmq::transport::DmqHeader(
                        static_cast<uint16_t>(hdr.GetId() + 1u), hdr.GetSeqNum()));
                }
            }
        }
    }

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

// ===========================================================================
// TARGET 2: NUCLEO-H755ZI-Q (CM7, FreeRTOS, RS-485 PB1 DE + CDC + SPI LinkNode)
// ===========================================================================
#elif defined(STREAM_TARGET_STM32H755)

#include "board.h"
#include "FreeRTOS.h"
#include "task.h"
#include "timers.h"

static void SystemClock_Config()
{
    RCC_OscInitTypeDef osc = {};
    RCC_ClkInitTypeDef clk = {};

    __HAL_PWR_VOLTAGESCALING_CONFIG(PWR_REGULATOR_VOLTAGE_SCALE1);
    while (!__HAL_PWR_GET_FLAG(PWR_FLAG_VOSRDY)) {}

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
    osc.PLL.PLLQ       = 4;
    osc.PLL.PLLR       = 2;
    osc.PLL.PLLVCOSEL  = RCC_PLL1VCOWIDE;
    osc.PLL.PLLRGE     = RCC_PLL1VCIRANGE_1;
    if (HAL_RCC_OscConfig(&osc) != HAL_OK) BoardFatal();

    clk.ClockType      = RCC_CLOCKTYPE_SYSCLK | RCC_CLOCKTYPE_HCLK | RCC_CLOCKTYPE_D1PCLK1 |
                         RCC_CLOCKTYPE_PCLK1  | RCC_CLOCKTYPE_PCLK2 | RCC_CLOCKTYPE_D3PCLK1;
    clk.SYSCLKSource   = RCC_SYSCLKSOURCE_PLLCLK;
    clk.SYSCLKDivider  = RCC_SYSCLK_DIV1;
    clk.AHBCLKDivider  = RCC_HCLK_DIV2;
    clk.APB3CLKDivider = RCC_APB3_DIV2;
    clk.APB1CLKDivider = RCC_APB1_DIV2;
    clk.APB2CLKDivider = RCC_APB2_DIV2;
    clk.APB4CLKDivider = RCC_APB4_DIV2;
    if (HAL_RCC_ClockConfig(&clk, FLASH_LATENCY_4) != HAL_OK) BoardFatal();
}

static void DmqTimerTick(TimerHandle_t) { dmq::util::Timer::ProcessTimers(); }

static void MainTask(void*)
{
    static StaticTimer_t s_timerBuf;
    TimerHandle_t tmr = xTimerCreateStatic("DmqTmr", pdMS_TO_TICKS(5), pdTRUE, nullptr, DmqTimerTick, &s_timerBuf);
    xTimerStart(tmr, portMAX_DELAY);

    // Configure PB1 (free GPIO on NUCLEO-H755) as real RS-485 DE output pin
    __HAL_RCC_GPIOB_CLK_ENABLE();
    GPIO_InitTypeDef g = {};
    g.Pin   = GPIO_PIN_1;
    g.Mode  = GPIO_MODE_OUTPUT_PP;
    g.Pull  = GPIO_NOPULL;
    g.Speed = GPIO_SPEED_FREQ_HIGH;
    HAL_GPIO_Init(GPIOB, &g);

    std::printf("\n============================================================\n");
    std::printf("  DelegateMQ FramedStream Adapters Self-Test\n");
    std::printf("  Target : NUCLEO-H755ZI-Q (CM7, FreeRTOS, -fno-rtti)\n");
    std::printf("============================================================\n");

    auto loopStream = std::make_unique<stream_loopback::LocalLoopStream>();
    stream_loopback::Rs485GpioHooks gpioHooks{};
    gpioHooks.writePin = [](bool high) { HAL_GPIO_WritePin(GPIOB, GPIO_PIN_1, high ? GPIO_PIN_SET : GPIO_PIN_RESET); };
    gpioHooks.readPin  = []() -> bool  { return HAL_GPIO_ReadPin(GPIOB, GPIO_PIN_1) == GPIO_PIN_SET; };

    bool allOk = true;
    allOk = stream_loopback::RunRs485Test(*loopStream, nullptr, nullptr, gpioHooks, "H755 PB1 DE pin") && allOk;
    allOk = stream_loopback::RunStm32UsbCdcTest() && allOk;
    allOk = stream_loopback::RunSpiLinkNodeTest() && allOk;

    std::printf("------------------------------------------------------------\n");
    std::printf("  RESULT: %s\n", allOk ? "ALL STREAM LOOPBACK TESTS PASSED" : "FAILED");
    std::printf("============================================================\n");
    std::fflush(stdout);
    BspExit(allOk ? 0 : 1);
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
    xTaskCreateStatic(MainTask, "StrMain", 2048, nullptr, tskIDLE_PRIORITY + 2, s_mainStack, &s_mainTcb);
    vTaskStartScheduler();
    for (;;) {}
}

// ===========================================================================
// TARGET 3: STM32F4 Discovery (F407VG, FreeRTOS, RS-485 PD13 DE + CDC + SPI)
// ===========================================================================
#elif defined(STREAM_TARGET_STM32F4)

#include "stm32f4xx_hal.h"
#include "FreeRTOS.h"
#include "task.h"
#include "timers.h"
#include <new>

extern "C" {
__attribute__((section(".ccmram"), aligned(8))) uint8_t ucHeap[configTOTAL_HEAP_SIZE];
}

void* operator new  (size_t n)                                 { void* p = pvPortMalloc(n); configASSERT(p); return p; }
void* operator new[](size_t n)                                 { void* p = pvPortMalloc(n); configASSERT(p); return p; }
void* operator new  (size_t n, const std::nothrow_t&) noexcept { return pvPortMalloc(n); }
void* operator new[](size_t n, const std::nothrow_t&) noexcept { return pvPortMalloc(n); }
void  operator delete  (void* p)                       noexcept { vPortFree(p); }
void  operator delete[](void* p)                       noexcept { vPortFree(p); }
void  operator delete  (void* p, size_t)               noexcept { vPortFree(p); }
void  operator delete[](void* p, size_t)               noexcept { vPortFree(p); }

static UART_HandleTypeDef s_huart6;
static volatile int s_uartReady = 0;

static void LedsInit()
{
    __HAL_RCC_GPIOD_CLK_ENABLE();
    GPIO_InitTypeDef g = {};
    g.Pin   = GPIO_PIN_12 | GPIO_PIN_13 | GPIO_PIN_14; // Green, Orange (RS485 DE), Red
    g.Mode  = GPIO_MODE_OUTPUT_PP;
    g.Pull  = GPIO_NOPULL;
    g.Speed = GPIO_SPEED_FREQ_LOW;
    HAL_GPIO_Init(GPIOD, &g);
}

static void ConsoleInit()
{
    __HAL_RCC_USART6_CLK_ENABLE();
    __HAL_RCC_GPIOC_CLK_ENABLE();
    GPIO_InitTypeDef g = {};
    g.Pin       = GPIO_PIN_6 | GPIO_PIN_7;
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
    if (HAL_UART_Init(&s_huart6) == HAL_OK) s_uartReady = 1;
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

static void Error_Handler()
{
    __disable_irq();
    LedsInit();
    HAL_GPIO_WritePin(GPIOD, GPIO_PIN_14, GPIO_PIN_SET);
    for (;;) {}
}

static void SystemClock_Config()
{
    RCC_OscInitTypeDef osc = {};
    RCC_ClkInitTypeDef clk = {};
    __HAL_RCC_PWR_CLK_ENABLE();
    __HAL_PWR_VOLTAGESCALING_CONFIG(PWR_REGULATOR_VOLTAGE_SCALE1);

    osc.OscillatorType = RCC_OSCILLATORTYPE_HSE;
    osc.HSEState       = RCC_HSE_ON;
    osc.PLL.PLLState   = RCC_PLL_ON;
    osc.PLL.PLLSource  = RCC_PLLSOURCE_HSE;
    osc.PLL.PLLM       = 8;
    osc.PLL.PLLN       = 336;
    osc.PLL.PLLP       = RCC_PLLP_DIV2;
    osc.PLL.PLLQ       = 7;
    if (HAL_RCC_OscConfig(&osc) != HAL_OK) Error_Handler();

    clk.ClockType      = RCC_CLOCKTYPE_SYSCLK | RCC_CLOCKTYPE_HCLK | RCC_CLOCKTYPE_PCLK1 | RCC_CLOCKTYPE_PCLK2;
    clk.SYSCLKSource   = RCC_SYSCLKSOURCE_PLLCLK;
    clk.AHBCLKDivider  = RCC_SYSCLK_DIV1;
    clk.APB1CLKDivider = RCC_HCLK_DIV4;
    clk.APB2CLKDivider = RCC_HCLK_DIV2;
    if (HAL_RCC_ClockConfig(&clk, FLASH_LATENCY_5) != HAL_OK) Error_Handler();
}

static void DmqTimerTick(TimerHandle_t) { dmq::util::Timer::ProcessTimers(); }

static void MainTask(void*)
{
    static StaticTimer_t s_timerBuf;
    TimerHandle_t tmr = xTimerCreateStatic("DmqTmr", pdMS_TO_TICKS(5), pdTRUE, nullptr, DmqTimerTick, &s_timerBuf);
    xTimerStart(tmr, portMAX_DELAY);

    std::printf("\n============================================================\n");
    std::printf("  DelegateMQ FramedStream Adapters Self-Test\n");
    std::printf("  Target : STM32F4 Discovery (F407VG, FreeRTOS)\n");
    std::printf("============================================================\n");

    auto loopStream = std::make_unique<stream_loopback::LocalLoopStream>();
    stream_loopback::Rs485GpioHooks gpioHooks{};
    gpioHooks.writePin = [](bool high) { HAL_GPIO_WritePin(GPIOD, GPIO_PIN_13, high ? GPIO_PIN_SET : GPIO_PIN_RESET); };
    gpioHooks.readPin  = []() -> bool  { return HAL_GPIO_ReadPin(GPIOD, GPIO_PIN_13) == GPIO_PIN_SET; };

    bool allOk = true;
    allOk = stream_loopback::RunRs485Test(*loopStream, nullptr, nullptr, gpioHooks, "STM32F4 PD13 DE pin") && allOk;
    allOk = stream_loopback::RunStm32UsbCdcTest() && allOk;
    allOk = stream_loopback::RunSpiLinkNodeTest() && allOk;

    std::printf("------------------------------------------------------------\n");
    std::printf("  RESULT: %s\n", allOk ? "ALL STREAM LOOPBACK TESTS PASSED" : "FAILED");
    std::printf("============================================================\n");
    std::fflush(stdout);

    HAL_GPIO_WritePin(GPIOD, GPIO_PIN_12, allOk ? GPIO_PIN_SET : GPIO_PIN_RESET);
    HAL_GPIO_WritePin(GPIOD, GPIO_PIN_14, allOk ? GPIO_PIN_RESET : GPIO_PIN_SET);
    for (;;) vTaskDelay(pdMS_TO_TICKS(500));
}

extern "C" void vAssertCalled(const char*, unsigned long) { Error_Handler(); }
extern "C" void vApplicationMallocFailedHook(void)        { Error_Handler(); }
extern "C" void vApplicationStackOverflowHook(TaskHandle_t, char*) { Error_Handler(); }
extern "C" void vApplicationGetIdleTaskMemory(StaticTask_t** tcb, StackType_t** stack, configSTACK_DEPTH_TYPE* size)
{ static StaticTask_t t; static StackType_t s[configMINIMAL_STACK_SIZE]; *tcb = &t; *stack = s; *size = configMINIMAL_STACK_SIZE; }
extern "C" void vApplicationGetTimerTaskMemory(StaticTask_t** tcb, StackType_t** stack, configSTACK_DEPTH_TYPE* size)
{ static StaticTask_t t; static StackType_t s[configTIMER_TASK_STACK_DEPTH]; *tcb = &t; *stack = s; *size = configTIMER_TASK_STACK_DEPTH; }

int main()
{
    HAL_Init();
    SystemClock_Config();
    LedsInit();
    ConsoleInit();

    static StackType_t  s_mainStack[1280];
    static StaticTask_t s_mainTcb;
    xTaskCreateStatic(MainTask, "StrMain", 1280, nullptr, tskIDLE_PRIORITY + 2, s_mainStack, &s_mainTcb);
    vTaskStartScheduler();
    for (;;) {}
}

// ===========================================================================
// TARGET 4: Host (zero-hardware self-test OR live `--serial COMx` MCU test)
// ===========================================================================
#else

#include <atomic>
#include <string>
#include <thread>

#if defined(_WIN32)
#include <windows.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <termios.h>
#include <unistd.h>
#endif

namespace {

/// Minimal zero-dependency native OS serial / USB-CDC IByteStream for live PC <-> MCU tests.
class NativeSerialStream : public dmq::transport::IByteStream
{
public:
    ~NativeSerialStream() { Close(); }

    bool Open(const char* portName, uint32_t baud = 115200u)
    {
        Close();
#if defined(_WIN32)
        std::string fullName = portName;
        if (fullName.rfind("\\\\.\\", 0) != 0) {
            fullName = "\\\\.\\" + fullName;
        }
        m_handle = CreateFileA(fullName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (m_handle == INVALID_HANDLE_VALUE) {
            return false;
        }
        DCB dcb{};
        dcb.DCBlength = sizeof(dcb);
        if (!GetCommState(m_handle, &dcb)) { Close(); return false; }
        dcb.BaudRate = baud;
        dcb.ByteSize = 8;
        dcb.Parity   = NOPARITY;
        dcb.StopBits = ONESTOPBIT;
        dcb.fDtrControl = DTR_CONTROL_DISABLE;
        dcb.fRtsControl = RTS_CONTROL_DISABLE;
        if (!SetCommState(m_handle, &dcb)) { Close(); return false; }

        COMMTIMEOUTS to{};
        to.ReadIntervalTimeout         = MAXDWORD;
        to.ReadTotalTimeoutMultiplier  = 0;
        to.ReadTotalTimeoutConstant    = 0;
        to.WriteTotalTimeoutMultiplier = 0;
        to.WriteTotalTimeoutConstant   = 500;
        SetCommTimeouts(m_handle, &to);
        PurgeComm(m_handle, PURGE_RXCLEAR | PURGE_TXCLEAR);
        return true;
#else
        (void)baud;
        m_fd = ::open(portName, O_RDWR | O_NOCTTY | O_NONBLOCK);
        if (m_fd < 0) return false;
        struct termios tty{};
        if (tcgetattr(m_fd, &tty) != 0) { Close(); return false; }
        cfmakeraw(&tty);
        cfsetispeed(&tty, B115200);
        cfsetospeed(&tty, B115200);
        tty.c_cflag |= (CLOCAL | CREAD);
        if (tcsetattr(m_fd, TCSANOW, &tty) != 0) { Close(); return false; }
        tcflush(m_fd, TCIOFLUSH);
        return true;
#endif
    }

    void Close()
    {
#if defined(_WIN32)
        if (m_handle != INVALID_HANDLE_VALUE) {
            CloseHandle(m_handle);
            m_handle = INVALID_HANDLE_VALUE;
        }
#else
        if (m_fd >= 0) {
            ::close(m_fd);
            m_fd = -1;
        }
#endif
    }

    bool Write(const uint8_t* data, size_t len) override
    {
#if defined(_WIN32)
        if (m_handle == INVALID_HANDLE_VALUE) return false;
        size_t off = 0u;
        while (off < len) {
            DWORD written = 0;
            if (!WriteFile(m_handle, data + off, static_cast<DWORD>(len - off), &written, nullptr) || written == 0) {
                return false;
            }
            off += written;
        }
        return true;
#else
        if (m_fd < 0) return false;
        size_t off = 0u;
        while (off < len) {
            ssize_t w = ::write(m_fd, data + off, len - off);
            if (w <= 0) return false;
            off += static_cast<size_t>(w);
        }
        return true;
#endif
    }

    int Read(uint8_t* buf, size_t len, dmq::Duration timeout) override
    {
        const auto deadline = dmq::Clock::now() + timeout;
        for (;;) {
#if defined(_WIN32)
            if (m_handle == INVALID_HANDLE_VALUE) return -1;
            DWORD got = 0;
            if (!ReadFile(m_handle, buf, static_cast<DWORD>(len), &got, nullptr)) return -1;
            if (got > 0) return static_cast<int>(got);
            if (dmq::Clock::now() >= deadline) return 0;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
#else
            if (m_fd < 0) return -1;
            ssize_t n = ::read(m_fd, buf, len);
            if (n > 0) return static_cast<int>(n);
            const auto now = dmq::Clock::now();
            if (now >= deadline) return 0;
            int remMs = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
            if (remMs < 1) remMs = 1;
            struct pollfd pfd{ m_fd, POLLIN, 0 };
            if (::poll(&pfd, 1, remMs) < 0) return -1;
#endif
        }
    }

private:
#if defined(_WIN32)
    HANDLE m_handle = INVALID_HANDLE_VALUE;
#else
    int m_fd = -1;
#endif
};

class HostSerialTransport : public dmq::transport::FramedStreamTransport<256u>
{
public:
    bool Open(const char* port)
    {
        if (!m_serial.Open(port, 115200u)) return false;
        SetStream(&m_serial);
        SetRecvTimeout(std::chrono::milliseconds(1000));
        SetFrameTimeout(std::chrono::milliseconds(1000));
        return true;
    }
    void Close() { SetStream(nullptr); m_serial.Close(); }

private:
    NativeSerialStream m_serial;
};

} // namespace

int main(int argc, char* argv[])
{
    const char* serialPort = nullptr;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--serial") == 0 && (i + 1) < argc) {
            serialPort = argv[++i];
        } else if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0) {
            std::printf("Usage: %s [--serial <COM7|/dev/ttyACM0>]\n", argv[0]);
            return 0;
        }
    }

    std::atomic<bool> stopTimer{ false };
    std::thread timerThread([&]() {
        while (!stopTimer.load(std::memory_order_acquire)) {
            dmq::util::Timer::ProcessTimers();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    });

    bool allOk = true;

    if (serialPort != nullptr) {
        std::printf("\n============================================================\n");
        std::printf("  DelegateMQ Live PC <-> MCU USB-CDC FramedStream Test\n");
        std::printf("  Port : %s\n", serialPort);
        std::printf("============================================================\n");

        HostSerialTransport tr;
        if (!tr.Open(serialPort)) {
            std::printf("  [FAIL] Could not open serial port '%s'\n", serialPort);
            allOk = false;
        } else {
            tr.SetSendTransport(nullptr);
            for (uint16_t seq = 1u; seq <= 5u; ++seq) {
                char msg[96];
                const int msgLen = std::snprintf(msg, sizeof(msg),
                    "DelegateMQ-USB-CDC-roundtrip-msg-%u-\xFF\xAA\x55-check", static_cast<unsigned>(seq));
                dmq::ByteWriter bw;
                bw.write(msg, static_cast<size_t>(msgLen));

                const uint16_t txId = static_cast<uint16_t>(0x600u + seq);
                bool stepOk = (tr.Send(bw, dmq::transport::DmqHeader(txId, seq)) == 0);
                dmq::ByteReader br;
                dmq::transport::DmqHeader rxHdr;
                stepOk = stepOk && (tr.Receive(br, rxHdr) == 0) &&
                         (rxHdr.GetId() == static_cast<uint16_t>(txId + 1u)) &&
                         (rxHdr.GetSeqNum() == seq) &&
                         (br.size() == static_cast<size_t>(msgLen)) &&
                         (std::memcmp(br.data(), msg, static_cast<size_t>(msgLen)) == 0);
                std::printf("  [%s] Live USB-CDC round-trip #%u (%d B)\n",
                    stepOk ? "PASS" : "FAIL", static_cast<unsigned>(seq), msgLen);
                allOk = allOk && stepOk;
            }
            tr.Close();
        }
    } else {
        std::printf("\n============================================================\n");
        std::printf("  DelegateMQ FramedStream Adapters Host Self-Test\n");
        std::printf("============================================================\n");
        stream_loopback::LocalLoopStream loopStream;
        stream_loopback::Rs485GpioHooks noGpio{};
        allOk = stream_loopback::RunRs485Test(loopStream, nullptr, nullptr, noGpio, "Host in-memory") && allOk;
        allOk = stream_loopback::RunStm32UsbCdcTest() && allOk;
        allOk = stream_loopback::RunSpiLinkNodeTest() && allOk;
    }

    std::printf("------------------------------------------------------------\n");
    std::printf("  RESULT: %s\n", allOk ? "ALL STREAM LOOPBACK TESTS PASSED" : "FAILED");
    std::printf("============================================================\n");
    std::fflush(stdout);

    stopTimer.store(true, std::memory_order_release);
    timerThread.join();
    return allOk ? 0 : 1;
}

#endif
