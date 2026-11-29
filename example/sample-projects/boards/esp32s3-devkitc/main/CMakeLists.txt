# The app component: main.cpp (the demo), the DelegateMQ tests it runs first
# (os/freertos-esp32's EspTests.cpp and the portable tests, the same tests the
# ESP32 runs under QEMU) and DelegateMQ (src/DelegateMQ.cpp, the single file
# that compiles whatever the DMQ_* options select).

set(DMQ_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../../../..")
set(ESP_TESTS_DIR "${DMQ_ROOT}/example/sample-projects/os/freertos-esp32/main")

idf_component_register(
    SRCS
        "main.cpp"
        "${ESP_TESTS_DIR}/EspTests.cpp"
        "${DMQ_ROOT}/src/DelegateMQ.cpp"
        "${DMQ_ROOT}/test/portable/DelegateThreadsPortableTests.cpp"
        "${DMQ_ROOT}/test/portable/TimerDelegatePortableTests.cpp"
    INCLUDE_DIRS
        "."
        "${DMQ_ROOT}/src/delegate-mq"
        "${DMQ_ROOT}/test/portable"
        "${ESP_TESTS_DIR}"
    REQUIRES
        esp_driver_gpio
        esp_psram
        esp_timer
        led_strip
)

target_compile_definitions(${COMPONENT_LIB} PRIVATE
    DMQ_THREAD_FREERTOS
    DMQ_SERIALIZE_NONE
    DMQ_TRANSPORT_NONE
)
target_compile_options(${COMPONENT_LIB} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-std=gnu++17>)
