#ifndef _DELEGATEMQ_CONFIG_H
#define _DELEGATEMQ_CONFIG_H

// DelegateMQ options for this example. PlatformIO builds the library with this
// project's include/ folder on the path, so the library and the sketch see the
// same settings. Keep this file in include/, not src/.
//
// The thread port is chosen per board in platformio.ini (-DDMQ_THREAD_FREERTOS
// on ESP32). Boards with no thread port selected run bare metal
// (DMQ_THREAD_NONE): synchronous delegates and signals only. The desktop picks
// stdlib threads automatically.
//
// See src/delegate-mq/delegate/DelegateMQConfig_Template.h for every option.

// Messages per thread queue: half the library default (20), to save RAM. A
// full queue faults unless the thread's FullPolicy says otherwise.
#define DMQ_DEFAULT_QUEUE_SIZE      10

// Each worker's stack, in FreeRTOS's StackType_t units: bytes on ESP32
// (ESP-IDF), 4-byte words on STM32 (so 16 KB there). 4096 is the library
// default, written out here because a thread that logs or uses printf needs
// it: lower it only with headroom measured (uxTaskGetStackHighWaterMark).
#define DMQ_FREERTOS_STACK_WORDS    4096

#endif
