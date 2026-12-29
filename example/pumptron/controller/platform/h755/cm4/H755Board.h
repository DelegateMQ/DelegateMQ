#ifndef PUMPTRON_H755_BOARD_H
#define PUMPTRON_H755_BOARD_H

/// @file H755Board.h
/// @brief IBoard on the NUCLEO-H755ZI-Q, from the Cortex-M4.
///
/// - Ambient temperature: the chip's temperature sensor on ADC3 (the die, a
///   few degrees above the room, like the F4's and the ESP32-S3's), low-pass
///   filtered.
/// - Vibration: none; the board has no accelerometer, so only the pump
///   model's vibration shows.
/// - Local stop: the blue user button B1 (PC13, high when pressed), polled.
/// - Indicators: the board's three user LEDs. RUNNING is LD1 (green), FAULT
///   LD3 (red), POWER LD2 (yellow; it blinks while the link is degraded).
///   ACTIVITY isn't shown. The Cortex-M7 leaves the LEDs to this core.
///
/// All methods run on the pump controller thread (IBoard's contract), so the
/// drivers need no locking.

#include "board/IBoard.h"
#include "Shared.h"
#include "stm32h7xx_hal.h"
#include <cmath>
#include <cstdio>

namespace pumptron {
namespace board {

class H755Board : public IBoard {
public:
    void Init() override
    {
        // The pins are the M7's to set up (cm7/system.c), before this core
        // runs: their ports are shared with its Ethernet pins, and a port's
        // setup is a read-modify-write with no lock between the cores. This
        // core only writes BSRR and reads IDR. Its own clock enables are its
        // own registers (RCC_C2_*).
        __HAL_RCC_GPIOB_CLK_ENABLE();
        __HAL_RCC_GPIOC_CLK_ENABLE();
        __HAL_RCC_GPIOE_CLK_ENABLE();

        m_tempOk = InitTempSensor();
        if (!m_tempOk)
            printf("H755Board: WARNING - temperature sensor (ADC3) init failed, ambient fixed at 25 C\n");
    }

    void Sample(float dtSec) override
    {
        float c = 0.0f;
        if (m_tempOk && ReadTempC(&c)) {
            if (!m_ambientSeeded) {
                m_ambientC = c;
                m_ambientSeeded = true;
            } else if (dtSec > 0.0f) {
                m_ambientC += (1.0f - std::exp(-dtSec / TEMP_TAU_S)) * (c - m_ambientC);
            }
        }
    }

    float ReadAmbientTempC() override { return m_ambientC; }
    float ReadVibrationG() override { return 0.0f; }

    bool IsLocalStopPressed() override
    {
        return HAL_GPIO_ReadPin(GPIOC, B1_PIN) == GPIO_PIN_SET;
    }

    void SetIndicator(Indicator indicator, bool on) override
    {
        GPIO_TypeDef* port = nullptr;
        uint16_t pin = 0;
        if (Led(indicator, &port, &pin))
            HAL_GPIO_WritePin(port, pin, on ? GPIO_PIN_SET : GPIO_PIN_RESET);
    }

    void ToggleIndicator(Indicator indicator) override
    {
        GPIO_TypeDef* port = nullptr;
        uint16_t pin = 0;
        if (Led(indicator, &port, &pin))
            HAL_GPIO_TogglePin(port, pin);
    }

    const char* Name() const override { return "NUCLEO-H755ZI-Q (Cortex-M4)"; }

private:
    static constexpr uint16_t LD1_PIN = GPIO_PIN_0;     // PB0, green
    static constexpr uint16_t LD2_PIN = GPIO_PIN_1;     // PE1, yellow
    static constexpr uint16_t LD3_PIN = GPIO_PIN_14;    // PB14, red
    static constexpr uint16_t B1_PIN = GPIO_PIN_13;     // PC13
    static constexpr float TEMP_TAU_S = 1.0f;           // die temperature smoothing

    static bool Led(Indicator indicator, GPIO_TypeDef** port, uint16_t* pin)
    {
        switch (indicator) {
        case Indicator::RUNNING: *port = GPIOB; *pin = LD1_PIN; return true;
        case Indicator::FAULT:   *port = GPIOB; *pin = LD3_PIN; return true;
        case Indicator::POWER:   *port = GPIOE; *pin = LD2_PIN; return true;
        default:                 return false;     // ACTIVITY: no LED left
        }
    }

    /// ADC3, which has the temperature sensor channel, clocked synchronously
    /// from this domain's bus clock (no kernel clock to set up)
    bool InitTempSensor()
    {
        __HAL_RCC_ADC3_CLK_ENABLE();
        m_adc.Instance = ADC3;
        m_adc.Init.ClockPrescaler = ADC_CLOCK_SYNC_PCLK_DIV4;
        m_adc.Init.Resolution = ADC_RESOLUTION_16B;
        m_adc.Init.ScanConvMode = ADC_SCAN_DISABLE;
        m_adc.Init.EOCSelection = ADC_EOC_SINGLE_CONV;
        m_adc.Init.LowPowerAutoWait = DISABLE;
        m_adc.Init.ContinuousConvMode = DISABLE;
        m_adc.Init.NbrOfConversion = 1;
        m_adc.Init.DiscontinuousConvMode = DISABLE;
        m_adc.Init.ExternalTrigConv = ADC_SOFTWARE_START;
        m_adc.Init.ExternalTrigConvEdge = ADC_EXTERNALTRIGCONVEDGE_NONE;
        m_adc.Init.ConversionDataManagement = ADC_CONVERSIONDATA_DR;
        m_adc.Init.Overrun = ADC_OVR_DATA_OVERWRITTEN;
        m_adc.Init.LeftBitShift = ADC_LEFTBITSHIFT_NONE;
        m_adc.Init.OversamplingMode = DISABLE;
        if (HAL_ADC_Init(&m_adc) != HAL_OK)
            return false;
        if (HAL_ADCEx_Calibration_Start(&m_adc, ADC_CALIB_OFFSET, ADC_SINGLE_ENDED) != HAL_OK)
            return false;

        ADC_ChannelConfTypeDef ch = {};
        ch.Channel = ADC_CHANNEL_TEMPSENSOR;
        ch.Rank = ADC_REGULAR_RANK_1;
        ch.SamplingTime = ADC_SAMPLETIME_810CYCLES_5;   // the sensor needs at least 9 us
        ch.SingleDiff = ADC_SINGLE_ENDED;
        ch.OffsetNumber = ADC_OFFSET_NONE;
        return HAL_ADC_ConfigChannel(&m_adc, &ch) == HAL_OK;
    }

    bool ReadTempC(float* c)
    {
        if (HAL_ADC_Start(&m_adc) != HAL_OK)
            return false;
        if (HAL_ADC_PollForConversion(&m_adc, 5) != HAL_OK)
            return false;
        const uint32_t raw = HAL_ADC_GetValue(&m_adc);
        // Between the two factory calibration points, taken at Vref+ 3.3 V (the
        // board's). The M7 copied them: they're in system memory, which this
        // core can't read (__HAL_ADC_CALC_TEMPERATURE() would bus fault here).
        const h755::TempCalibration& cal = h755::GetShared().tempCal;
        if (!cal.valid || cal.cal2 == cal.cal1) {
            if (!m_calWarned) {
                m_calWarned = true;
                printf("H755Board: WARNING - no temperature calibration from the M7, ambient not measured\n");
            }
            return false;
        }
        *c = static_cast<float>(cal.cal2TempC - cal.cal1TempC) *
                 (static_cast<float>(raw) - static_cast<float>(cal.cal1)) /
                 static_cast<float>(cal.cal2 - cal.cal1) +
             static_cast<float>(cal.cal1TempC);
        return true;
    }

    ADC_HandleTypeDef m_adc = {};
    bool m_tempOk = false;
    bool m_calWarned = false;
    bool m_ambientSeeded = false;
    float m_ambientC = 25.0f;
};

} // namespace board
} // namespace pumptron

#endif
