#ifndef ESP_TESTS_H
#define ESP_TESTS_H

/// @file EspTests.h
/// @brief DelegateMQ tests on ESP-IDF's FreeRTOS, shared by os/freertos-esp32
/// (QEMU) and boards/esp32s3-devkitc (the board, before its demo).
///
/// The caller must:
/// - call RunEspTests() from a task at ESP_TESTS_TASK_PRIORITY, with a 16 KB
///   stack: the tests' consumer threads run below it, so a post never
///   preempts the poster (see PortableTests::Options);
/// - have Timer::ProcessTimers() running, e.g. from a 10 ms FreeRTOS timer;
/// - build with CONFIG_ESP_TIMER_SUPPORTS_ISR_DISPATCH_METHOD (the interrupt
///   tests) and, to stop at a failure, CONFIG_ESP_SYSTEM_PANIC_PRINT_HALT;
/// - add EspTests.cpp and test/portable's DelegateThreadsPortableTests.cpp and
///   TimerDelegatePortableTests.cpp to its component, with test/portable on
///   the include path.

#include "freertos/FreeRTOS.h"

inline constexpr UBaseType_t ESP_TESTS_TASK_PRIORITY = 5;

/// Run every test; prints ALL TESTS PASSED, or faults at the first failure.
void RunEspTests();

#endif // ESP_TESTS_H
