/// @file main.cpp
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief DelegateMQ on an ESP32 (dual-core Xtensa LX6) under ESP-IDF's FreeRTOS,
/// run under Espressif's QEMU. The tests are in EspTests.cpp, which
/// boards/esp32s3-devkitc also runs on a real ESP32-S3.

#include "delegate-mq/DelegateMQ.h"
#include "EspTests.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/timers.h"

// Timer::ProcessTimers() every 10 ms, from the FreeRTOS timer service task
static void TimerCallback(TimerHandle_t) { dmq::util::Timer::ProcessTimers(); }

static void TestTask(void*)
{
    RunEspTests();
    for (;;)
        vTaskDelay(portMAX_DELAY);
}

extern "C" void app_main(void)
{
    TimerHandle_t systemTimer = xTimerCreate("SysTimer", pdMS_TO_TICKS(10), pdTRUE, nullptr, TimerCallback);
    xTimerStart(systemTimer, 0);

    // Not pinned: ESP-IDF's scheduler runs it on either core
    xTaskCreate(TestTask, "TestTask", 16384, nullptr, ESP_TESTS_TASK_PRIORITY, nullptr);
}
