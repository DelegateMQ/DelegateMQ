set(STRESS_DIR "${CMAKE_CURRENT_LIST_DIR}/../..")
set(DMQ_ROOT   "${STRESS_DIR}/../../..")

idf_component_register(
    SRCS
        "main.cpp"
        "Wifi.cpp"
        "${DMQ_ROOT}/src/DelegateMQ.cpp"
    INCLUDE_DIRS
        "."
        "${STRESS_DIR}/common"
        "${DMQ_ROOT}/src/delegate-mq"
    REQUIRES
        esp_wifi
        esp_netif
        esp_event
        nvs_flash
        lwip
        esp_timer
        esp_system
)

# DelegateMQ options: FreeRTOS SMP, built-in serializer, lwIP UDP, DataBus,
# fixed-block xallocator (DMQ_ALLOCATOR), assertions.
# On ESP-IDF StackType_t is 1 byte, so DMQ_FREERTOS_STACK_WORDS is in bytes.
target_compile_definitions(${COMPONENT_LIB} PRIVATE
    DMQ_THREAD_FREERTOS
    DMQ_SERIALIZE_SERIALIZE
    DMQ_TRANSPORT_ARM_LWIP_UDP
    DMQ_DATABUS
    DMQ_UTIL
    DMQ_ALLOCATOR
    DMQ_ASSERTS
    DMQ_USER_CONFIG="DelegateMQConfig.h"
    DMQ_FREERTOS_STACK_WORDS=8192
)
target_compile_options(${COMPONENT_LIB} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-std=gnu++17>)
