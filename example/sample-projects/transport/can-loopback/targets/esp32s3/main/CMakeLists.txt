# Builds the shared ../../main.cpp + CanLoopbackApp.h for ESP32-S3 TWAI loopback.

set(CAN_LOOPBACK_DIR "${CMAKE_CURRENT_LIST_DIR}/../../..")
set(DMQ_ROOT         "${CAN_LOOPBACK_DIR}/../../../..")

idf_component_register(
    SRCS
        "${CAN_LOOPBACK_DIR}/main.cpp"
        "${DMQ_ROOT}/src/DelegateMQ.cpp"
    INCLUDE_DIRS
        "${CAN_LOOPBACK_DIR}"
        "${DMQ_ROOT}/src/delegate-mq"
    REQUIRES
        driver
        esp_driver_gpio
        esp_timer
)

target_compile_definitions(${COMPONENT_LIB} PRIVATE
    CAN_TARGET_ESP32S3
    DMQ_THREAD_FREERTOS
    DMQ_SERIALIZE_SERIALIZE
    DMQ_TRANSPORT_NONE
    DMQ_DATABUS
    DMQ_UTIL
    DMQ_ASSERTS
    # ESP-IDF xTaskCreate takes stack depth in BYTES (not 4-byte words)
    DMQ_FREERTOS_STACK_WORDS=6144
)
target_compile_options(${COMPONENT_LIB} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-std=gnu++17>)
