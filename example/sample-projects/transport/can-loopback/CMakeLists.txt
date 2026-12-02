cmake_minimum_required(VERSION 3.20)

# Unified CAN / ISO-TP loopback sample project.
#
# One main.cpp + CanLoopbackApp.h conditionally compiles for four targets:
#
#   1. Host (default — Linux SocketCAN vcan0/can0 or Windows/Linux --mock):
#        cmake -S . -B build
#        cmake --build build --config Release
#
#   2. STM32F4 Discovery (STM32F407VG, FreeRTOS, bxCAN1 loopback):
#        cmake -S . -B build-stm32f4 -G Ninja -DCAN_TARGET=stm32f4
#        cmake --build build-stm32f4
#
#   3. NUCLEO-H755ZI-Q (Cortex-M7, FreeRTOS, FDCAN1 internal loopback, Classic + FD):
#        cmake -S . -B build-stm32h755 -G Ninja -DCAN_TARGET=stm32h755
#        cmake --build build-stm32h755
#
#   4. ESP32-S3 DevKitC (ESP-IDF / PlatformIO, TWAI NO_ACK + selfReception):
#        pio run -d targets/esp32s3

set(CAN_TARGET "host" CACHE STRING "Target platform: host | stm32f4 | stm32h755")
set_property(CACHE CAN_TARGET PROPERTY STRINGS host stm32f4 stm32h755)
string(TOLOWER "${CAN_TARGET}" CAN_TARGET_LOWER)

set(DMQ_REPO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../..")
set(F4_PLATFORM_DIR "${DMQ_REPO_DIR}/example/pumptron/controller/platform/f4")
set(H7_BOARD_DIR "${DMQ_REPO_DIR}/example/sample-projects/boards/stm32h755-nucleo")

# Select cross-compilation toolchain BEFORE project() for STM32 targets
if(CAN_TARGET_LOWER STREQUAL "stm32f4" AND NOT CMAKE_TOOLCHAIN_FILE)
    set(CMAKE_TOOLCHAIN_FILE "${F4_PLATFORM_DIR}/arm-none-eabi-gcc.cmake" CACHE FILEPATH "")
elseif(CAN_TARGET_LOWER STREQUAL "stm32h755" AND NOT CMAKE_TOOLCHAIN_FILE)
    set(CMAKE_TOOLCHAIN_FILE "${H7_BOARD_DIR}/cmake/arm-none-eabi.cmake" CACHE FILEPATH "")
endif()

project(can_loopback C CXX)
if(CAN_TARGET_LOWER STREQUAL "stm32f4" OR CAN_TARGET_LOWER STREQUAL "stm32h755")
    enable_language(ASM)
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Helper to find default STM32Cube repository folder
if(DEFINED ENV{USERPROFILE})
    set(_user_home "$ENV{USERPROFILE}")
else()
    set(_user_home "$ENV{HOME}")
endif()
file(TO_CMAKE_PATH "${_user_home}/STM32Cube/Repository" _stm32_repo_root)

# ===========================================================================
# TARGET: host (Linux SocketCAN / Windows & Linux --mock)
# ===========================================================================
if(CAN_TARGET_LOWER STREQUAL "host")

    set(DMQ_THREAD    "DMQ_THREAD_STDLIB")
    set(DMQ_SERIALIZE "DMQ_SERIALIZE_SERIALIZE")
    set(DMQ_TRANSPORT "DMQ_TRANSPORT_NONE")
    set(DMQ_DATABUS   "ON")
    set(DMQ_UTIL      "ON")
    set(DMQ_ASSERTS   "ON")
    include("${DMQ_REPO_DIR}/src/delegate-mq/DelegateMQ.cmake")

    add_executable(can_loopback
        main.cpp
        CanLoopbackApp.h
        ${DMQ_LIB_SOURCES}
        ${DMQ_PORT_SOURCES}
    )

    target_include_directories(can_loopback PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${DMQ_INCLUDE_DIR}
    )

    if(WIN32)
        target_link_libraries(can_loopback PRIVATE ws2_32)
    else()
        find_package(Threads REQUIRED)
        target_link_libraries(can_loopback PRIVATE Threads::Threads)
    endif()

# ===========================================================================
# TARGET: stm32f4 (STM32F4 Discovery, STM32F407VG, FreeRTOS, bxCAN1 loopback)
# ===========================================================================
elseif(CAN_TARGET_LOWER STREQUAL "stm32f4")

    if(NOT CMAKE_BUILD_TYPE)
        set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
    endif()

    set(_f4_default "${_stm32_repo_root}/STM32Cube_FW_F4_V1.28.3")
    if(NOT EXISTS "${_f4_default}")
        file(GLOB _f4_found LIST_DIRECTORIES true "${_stm32_repo_root}/STM32Cube_FW_F4_V*")
        if(_f4_found)
            list(SORT _f4_found COMPARE NATURAL ORDER DESCENDING)
            list(GET _f4_found 0 _f4_default)
        endif()
    endif()
    set(STM32CUBE_F4_DIR "${_f4_default}" CACHE PATH "STM32Cube FW_F4 firmware package")
    if(NOT EXISTS "${STM32CUBE_F4_DIR}/Drivers/STM32F4xx_HAL_Driver")
        message(FATAL_ERROR "STM32Cube FW_F4 not found at '${STM32CUBE_F4_DIR}'. Pass -DSTM32CUBE_F4_DIR=<path>.")
    endif()

    set(MCU_FLAGS -mcpu=cortex-m4 -mthumb -mfpu=fpv4-sp-d16 -mfloat-abi=hard)
    add_compile_options(
        ${MCU_FLAGS}
        -ffunction-sections -fdata-sections -Wall
        $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>
        $<$<COMPILE_LANGUAGE:CXX>:-fno-use-cxa-atexit>
        $<$<COMPILE_LANGUAGE:ASM>:-x$<SEMICOLON>assembler-with-cpp>
    )
    add_compile_definitions(
        CAN_TARGET_STM32F4
        STM32F407xx
        USE_HAL_DRIVER
        DMQ_FREERTOS_STACK_WORDS=768
        DMQ_SERVICE_MAX_PENDING=4
        DMQ_SERVICE_MAX_SERVICES=4
        DMQ_SERVICE_MAX_ROUTES=4
    )

    set(DMQ_THREAD        "DMQ_THREAD_FREERTOS")
    set(DMQ_SERIALIZE     "DMQ_SERIALIZE_SERIALIZE")
    set(DMQ_TRANSPORT     "DMQ_TRANSPORT_NONE")
    set(DMQ_DATABUS       "ON")
    set(DMQ_ALLOCATOR     "ON")
    set(DMQ_ASSERTS       "ON")
    set(DMQ_UTIL          "ON")
    set(FREERTOS_PORT_DIR "GCC/ARM_CM4F")
    set(FREERTOS_HEAP     "heap_4")
    include("${DMQ_REPO_DIR}/src/delegate-mq/DelegateMQ.cmake")
    dmq_enable_libstdcxx_atomics()

    set(HAL_DIR "${STM32CUBE_F4_DIR}/Drivers/STM32F4xx_HAL_Driver")
    set(HAL_SOURCES "")
    foreach(_m hal hal_cortex hal_rcc hal_rcc_ex hal_gpio hal_pwr hal_pwr_ex hal_flash hal_flash_ex hal_dma hal_uart hal_can)
        list(APPEND HAL_SOURCES "${HAL_DIR}/Src/stm32f4xx_${_m}.c")
    endforeach()

    set(DMQ_COMPILED_SOURCES ${DMQ_LIB_SOURCES} ${DMQ_PORT_SOURCES})
    list(FILTER DMQ_COMPILED_SOURCES INCLUDE REGEX ".*\\.(c|cpp)$")
    set(FREERTOS_COMPILED_SOURCES ${FREERTOS_SOURCES})
    list(FILTER FREERTOS_COMPILED_SOURCES INCLUDE REGEX ".*\\.c$")

    add_executable(can_loopback_stm32f4
        main.cpp
        targets/stm32f4/stm32f4xx_it.c
        targets/stm32f4/syscalls.c
        "${F4_PLATFORM_DIR}/system_stm32f4xx.c"
        "${F4_PLATFORM_DIR}/startup_stm32f407vgtx.s"
        ${DMQ_COMPILED_SOURCES}
        ${FREERTOS_COMPILED_SOURCES}
        ${HAL_SOURCES}
    )
    set_target_properties(can_loopback_stm32f4 PROPERTIES SUFFIX ".elf")

    # targets/stm32f4 BEFORE F4_PLATFORM_DIR so our stm32f4xx_hal_conf.h (with HAL_CAN_MODULE_ENABLED) wins
    target_include_directories(can_loopback_stm32f4 PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/targets/stm32f4"
        "${F4_PLATFORM_DIR}"
        "${CMAKE_CURRENT_SOURCE_DIR}"
        ${DMQ_INCLUDE_DIR}
        ${FREERTOS_ROOT_DIR}/include
        ${FREERTOS_ROOT_DIR}/portable/${FREERTOS_PORT_DIR}
        "${STM32CUBE_F4_DIR}/Drivers/CMSIS/Include"
        "${STM32CUBE_F4_DIR}/Drivers/CMSIS/Device/ST/STM32F4xx/Include"
        "${HAL_DIR}/Inc"
    )

    target_link_options(can_loopback_stm32f4 PRIVATE
        ${MCU_FLAGS}
        "-T${F4_PLATFORM_DIR}/STM32F407VGTX_FLASH.ld"
        --specs=nano.specs
        --specs=nosys.specs
        -Wl,--gc-sections
        "-Wl,-Map=${CMAKE_CURRENT_BINARY_DIR}/can_loopback_stm32f4.map"
        -Wl,--print-memory-usage
    )
    target_link_libraries(can_loopback_stm32f4 PRIVATE m)

    add_custom_command(TARGET can_loopback_stm32f4 POST_BUILD
        COMMAND ${CMAKE_OBJCOPY} -O binary $<TARGET_FILE:can_loopback_stm32f4> ${CMAKE_CURRENT_BINARY_DIR}/can_loopback_stm32f4.bin
        COMMAND ${CMAKE_SIZE} $<TARGET_FILE:can_loopback_stm32f4>
    )
    dmq_check_atomic_shared_ptr(can_loopback_stm32f4)

# ===========================================================================
# TARGET: stm32h755 (NUCLEO-H755ZI-Q CM7, FreeRTOS, FDCAN1 Classic + CAN-FD)
# ===========================================================================
elseif(CAN_TARGET_LOWER STREQUAL "stm32h755")

    if(NOT CMAKE_BUILD_TYPE)
        set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
    endif()

    set(_h7_default "${_stm32_repo_root}/STM32Cube_FW_H7_V1.12.1")
    if(NOT EXISTS "${_h7_default}")
        file(GLOB _h7_found LIST_DIRECTORIES true "${_stm32_repo_root}/STM32Cube_FW_H7_V*")
        if(_h7_found)
            list(SORT _h7_found COMPARE NATURAL ORDER DESCENDING)
            list(GET _h7_found 0 _h7_default)
        endif()
    endif()
    set(STM32CUBE_H7_DIR "${_h7_default}" CACHE PATH "STM32Cube FW_H7 firmware package")
    if(NOT EXISTS "${STM32CUBE_H7_DIR}/Drivers/STM32H7xx_HAL_Driver")
        message(FATAL_ERROR "STM32Cube FW_H7 not found at '${STM32CUBE_H7_DIR}'. Pass -DSTM32CUBE_H7_DIR=<path>.")
    endif()

    set(MCU_FLAGS -mcpu=cortex-m7 -mthumb -mfpu=fpv5-d16 -mfloat-abi=hard)
    add_compile_options(
        ${MCU_FLAGS}
        -ffunction-sections -fdata-sections -Wall
        $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>
        $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>
        $<$<COMPILE_LANGUAGE:CXX>:-fno-threadsafe-statics>
        $<$<COMPILE_LANGUAGE:ASM>:-x$<SEMICOLON>assembler-with-cpp>
    )
    # CRITICAL for NUCLEO-H755ZI-Q: USE_PWR_DIRECT_SMPS_SUPPLY matches hardware SMPS!
    add_compile_definitions(
        CAN_TARGET_STM32H755
        STM32H755xx
        CORE_CM7
        USE_HAL_DRIVER
        USE_PWR_DIRECT_SMPS_SUPPLY
        USER_VECT_TAB_ADDRESS
        BSP_TARGET
        DMQ_NO_RTTI
        DMQ_FREERTOS_STACK_WORDS=1536
    )

    set(DMQ_THREAD        "DMQ_THREAD_FREERTOS")
    set(DMQ_SERIALIZE     "DMQ_SERIALIZE_SERIALIZE")
    set(DMQ_TRANSPORT     "DMQ_TRANSPORT_NONE")
    set(DMQ_DATABUS       "ON")
    set(DMQ_ALLOCATOR     "ON")
    set(DMQ_ASSERTS       "ON")
    set(DMQ_UTIL          "ON")
    set(FREERTOS_PORT_DIR "GCC/ARM_CM4F")
    set(FREERTOS_HEAP     "heap_4")
    include("${DMQ_REPO_DIR}/src/delegate-mq/DelegateMQ.cmake")
    dmq_enable_libstdcxx_atomics()

    set(HAL_DIR       "${STM32CUBE_H7_DIR}/Drivers/STM32H7xx_HAL_Driver")
    set(CMSIS_DEV_DIR "${STM32CUBE_H7_DIR}/Drivers/CMSIS/Device/ST/STM32H7xx")
    set(HAL_SOURCES "")
    foreach(_m hal hal_cortex hal_rcc hal_rcc_ex hal_gpio hal_pwr hal_pwr_ex
               hal_uart hal_uart_ex hal_dma hal_dma_ex hal_mdma hal_exti
               hal_flash hal_flash_ex hal_fdcan)
        list(APPEND HAL_SOURCES "${HAL_DIR}/Src/stm32h7xx_${_m}.c")
    endforeach()

    set(DMQ_COMPILED_SOURCES ${DMQ_LIB_SOURCES} ${DMQ_PORT_SOURCES})
    list(FILTER DMQ_COMPILED_SOURCES INCLUDE REGEX ".*\\.(c|cpp)$")
    set(FREERTOS_COMPILED_SOURCES ${FREERTOS_SOURCES})
    list(FILTER FREERTOS_COMPILED_SOURCES INCLUDE REGEX ".*\\.c$")

    add_executable(can_loopback_stm32h755
        main.cpp
        targets/stm32h755/stm32h7xx_it.c
        "${H7_BOARD_DIR}/cm7/bsp.c"
        "${H7_BOARD_DIR}/cm7/hooks.c"
        "${H7_BOARD_DIR}/common/syscalls.c"
        "${CMSIS_DEV_DIR}/Source/Templates/system_stm32h7xx_dualcore_boot_cm4_cm7.c"
        "${CMSIS_DEV_DIR}/Source/Templates/gcc/startup_stm32h755xx.s"
        ${DMQ_COMPILED_SOURCES}
        ${FREERTOS_COMPILED_SOURCES}
        ${HAL_SOURCES}
    )
    set_target_properties(can_loopback_stm32h755 PROPERTIES SUFFIX ".elf")

    # targets/stm32h755 BEFORE H7_BOARD_DIR/common so our stm32h7xx_hal_conf.h (with HAL_FDCAN_MODULE_ENABLED) wins
    target_include_directories(can_loopback_stm32h755 PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/targets/stm32h755"
        "${H7_BOARD_DIR}/cm7"
        "${H7_BOARD_DIR}/common"
        "${DMQ_REPO_DIR}/example/sample-projects/os/freertos-bare-metal"
        "${CMAKE_CURRENT_SOURCE_DIR}"
        ${DMQ_INCLUDE_DIR}
        ${DMQ_EXTERNAL_INCLUDE_DIRS}
        "${HAL_DIR}/Inc"
        "${CMSIS_DEV_DIR}/Include"
        "${STM32CUBE_H7_DIR}/Drivers/CMSIS/Include"
    )

    target_link_options(can_loopback_stm32h755 PRIVATE
        ${MCU_FLAGS}
        "-T${H7_BOARD_DIR}/cm7/stm32h755_cm7.ld"
        --specs=nano.specs
        -Wl,--gc-sections
        "-Wl,--wrap=malloc" "-Wl,--wrap=calloc" "-Wl,--wrap=realloc"
        "-Wl,-Map=${CMAKE_CURRENT_BINARY_DIR}/can_loopback_stm32h755.map"
        -Wl,--print-memory-usage
    )
    target_link_libraries(can_loopback_stm32h755 PRIVATE c m)

    add_custom_command(TARGET can_loopback_stm32h755 POST_BUILD
        COMMAND ${CMAKE_OBJCOPY} -O binary $<TARGET_FILE:can_loopback_stm32h755> ${CMAKE_CURRENT_BINARY_DIR}/can_loopback_stm32h755.bin
        COMMAND ${CMAKE_SIZE} $<TARGET_FILE:can_loopback_stm32h755>
    )
    dmq_check_atomic_shared_ptr(can_loopback_stm32h755)

else()
    message(FATAL_ERROR "Unknown CAN_TARGET='${CAN_TARGET}'. Expected: host | stm32f4 | stm32h755 (for ESP32-S3 run: pio run -d targets/esp32s3)")
endif()
