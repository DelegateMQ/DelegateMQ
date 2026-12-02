set(STREAM_LOOPBACK_DIR "${CMAKE_CURRENT_LIST_DIR}/../../..")
set(DMQ_ROOT            "${STREAM_LOOPBACK_DIR}/../../../..")

idf_component_register(
    SRCS
        "${STREAM_LOOPBACK_DIR}/main.cpp"
        "${DMQ_ROOT}/src/DelegateMQ.cpp"
    INCLUDE_DIRS
        "${STREAM_LOOPBACK_DIR}"
        "${DMQ_ROOT}/src/delegate-mq"
    REQUIRES
        driver
        esp_driver_gpio
        esp_driver_uart
        esp_driver_spi
        esp_driver_usb_serial_jtag
        esp_timer
)

target_compile_definitions(${COMPONENT_LIB} PRIVATE
    STREAM_TARGET_ESP32S3
    DMQ_THREAD_FREERTOS
    DMQ_SERIALIZE_SERIALIZE
    DMQ_TRANSPORT_NONE
    DMQ_DATABUS
    DMQ_UTIL
    DMQ_ASSERTS
    DMQ_FREERTOS_STACK_WORDS=6144
)
target_compile_options(${COMPONENT_LIB} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-std=gnu++17>)
