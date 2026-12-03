# tcp-mcu firmware: main.cpp, the sensor node's Wi-Fi bring-up (Wifi.cpp,
# reused as is) and DelegateMQ (src/DelegateMQ.cpp, the single file that
# compiles whatever the DMQ_* options select).

set(TCP_MCU_DIR "${CMAKE_CURRENT_LIST_DIR}/../..")
set(DMQ_ROOT    "${TCP_MCU_DIR}/../../../..")
set(WIFI_DIR    "${DMQ_ROOT}/example/sensor-node/node/platform/esp32s3/main")

idf_component_register(
    SRCS
        "main.cpp"
        "${WIFI_DIR}/Wifi.cpp"
        "${DMQ_ROOT}/src/DelegateMQ.cpp"
    INCLUDE_DIRS
        "."
        "${TCP_MCU_DIR}"
        "${WIFI_DIR}"
        "${DMQ_ROOT}/src/delegate-mq"
    REQUIRES
        esp_wifi
        esp_netif
        esp_event
        nvs_flash
        lwip
)

# FreeRTOS threads, the built-in serializer, TCP over lwIP's sockets, DataBus.
# On ESP-IDF a stack is sized in bytes (StackType_t is one byte).
target_compile_definitions(${COMPONENT_LIB} PRIVATE
    DMQ_THREAD_FREERTOS
    DMQ_SERIALIZE_SERIALIZE
    DMQ_TRANSPORT_ARM_LWIP_TCP
    DMQ_DATABUS
    DMQ_UTIL
    DMQ_FREERTOS_STACK_WORDS=8192
)
target_compile_options(${COMPONENT_LIB} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-std=gnu++17>)
