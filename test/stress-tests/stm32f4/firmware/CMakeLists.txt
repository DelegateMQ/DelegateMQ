cmake_minimum_required(VERSION 3.20)

# STM32F4 Discovery (STM32F407VG) FreeRTOS + USART6 + 1 kHz HW Timer ISR
# + Static-Pool Zero-Heap DelegateMQ Stress Test Firmware.
#
# Build:
#   cmake -S test/stress-tests/stm32f4/firmware -B test/stress-tests/stm32f4/build-fw -G Ninja
#   cmake --build test/stress-tests/stm32f4/build-fw

set(F4_REF_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../../example/pumptron/controller/platform/f4")

if(NOT CMAKE_TOOLCHAIN_FILE)
    set(CMAKE_TOOLCHAIN_FILE "${F4_REF_DIR}/arm-none-eabi-gcc.cmake")
endif()

project(Stm32F4StressFirmware C CXX ASM)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(DMQ_REPO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../..")
set(COMMON_DIR   "${CMAKE_CURRENT_SOURCE_DIR}/../common")

if(NOT STM32_REPO)
    if(DEFINED ENV{STM32_REPO})
        set(_repo "$ENV{STM32_REPO}")
    else()
        if(DEFINED ENV{USERPROFILE})
            set(_home "$ENV{USERPROFILE}")
        else()
            set(_home "$ENV{HOME}")
        endif()
        file(GLOB _repos LIST_DIRECTORIES true "${_home}/STM32Cube/Repository/STM32Cube_FW_F4_V*")
        list(SORT _repos COMPARE NATURAL ORDER DESCENDING)
        foreach(_r ${_repos})
            if(IS_DIRECTORY "${_r}/Drivers/STM32F4xx_HAL_Driver")
                set(_repo "${_r}")
                break()
            endif()
        endforeach()
    endif()
    set(STM32_REPO "${_repo}" CACHE PATH "STM32Cube FW_F4 firmware package (contains Drivers/)")
endif()
if(NOT EXISTS "${STM32_REPO}/Drivers/STM32F4xx_HAL_Driver")
    message(FATAL_ERROR "STM32Cube FW_F4 package not found at '${STM32_REPO}'. "
                        "Install it via STM32CubeIDE/CubeMX or pass -DSTM32_REPO=<path>.")
endif()

# --- MCU flags ---
set(MCU_FLAGS -mcpu=cortex-m4 -mthumb -mfpu=fpv4-sp-d16 -mfloat-abi=hard)
add_compile_options(
    ${MCU_FLAGS}
    -ffunction-sections -fdata-sections
    -Wall
    $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>
    $<$<COMPILE_LANGUAGE:CXX>:-fno-use-cxa-atexit>
    $<$<COMPILE_LANGUAGE:ASM>:-x$<SEMICOLON>assembler-with-cpp>
)
set(CMAKE_C_FLAGS_DEBUG     "-Og -g3")
set(CMAKE_CXX_FLAGS_DEBUG   "-Og -g3")
set(CMAKE_C_FLAGS_RELEASE   "-Os -g")
set(CMAKE_CXX_FLAGS_RELEASE "-Os -g")
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)

add_compile_definitions(STM32F407xx USE_HAL_DRIVER USE_STM32F4_DISCO)

# --- DelegateMQ ---
set(DMQ_THREAD     "DMQ_THREAD_FREERTOS")
set(DMQ_SERIALIZE  "DMQ_SERIALIZE_SERIALIZE")
set(DMQ_TRANSPORT  "DMQ_TRANSPORT_STM32_UART")
set(DMQ_DATABUS    "ON")
set(DMQ_ALLOCATOR  "ON")
set(DMQ_ASSERTS    "ON")
set(DMQ_UTIL       "ON")
set(FREERTOS_PORT_DIR "GCC/ARM_CM4F")
set(FREERTOS_HEAP     "heap_4")
include("${DMQ_REPO_DIR}/src/delegate-mq/DelegateMQ.cmake")
dmq_enable_libstdcxx_atomics()

# --- STM32Cube HAL + Discovery BSP ---
set(HAL_DIR "${STM32_REPO}/Drivers/STM32F4xx_HAL_Driver")
set(HAL_SOURCES
    "${HAL_DIR}/Src/stm32f4xx_hal.c"
    "${HAL_DIR}/Src/stm32f4xx_hal_cortex.c"
    "${HAL_DIR}/Src/stm32f4xx_hal_dma.c"
    "${HAL_DIR}/Src/stm32f4xx_hal_gpio.c"
    "${HAL_DIR}/Src/stm32f4xx_hal_pwr.c"
    "${HAL_DIR}/Src/stm32f4xx_hal_pwr_ex.c"
    "${HAL_DIR}/Src/stm32f4xx_hal_rcc.c"
    "${HAL_DIR}/Src/stm32f4xx_hal_rcc_ex.c"
    "${HAL_DIR}/Src/stm32f4xx_hal_tim.c"
    "${HAL_DIR}/Src/stm32f4xx_hal_tim_ex.c"
    "${HAL_DIR}/Src/stm32f4xx_hal_uart.c"
)

set(BSP_DIR "${STM32_REPO}/Drivers/BSP")
set(BSP_SOURCES
    "${BSP_DIR}/STM32F4-Discovery/stm32f4_discovery.c"
)

set(DMQ_COMPILED_SOURCES ${DMQ_LIB_SOURCES} ${DMQ_PORT_SOURCES})
list(FILTER DMQ_COMPILED_SOURCES INCLUDE REGEX ".*\\.(c|cpp)$")
list(FILTER DMQ_COMPILED_SOURCES EXCLUDE REGEX ".*/port/fault/Fault\\.cpp$")
set(FREERTOS_COMPILED_SOURCES ${FREERTOS_SOURCES})
list(FILTER FREERTOS_COMPILED_SOURCES INCLUDE REGEX ".*\\.c$")

add_executable(stm32f4_stress
    main.cpp
    stm32f4xx_it.c
    syscalls.c
    "${F4_REF_DIR}/system_stm32f4xx.c"
    "${F4_REF_DIR}/startup_stm32f407vgtx.s"
    ${DMQ_COMPILED_SOURCES}
    ${FREERTOS_COMPILED_SOURCES}
    ${HAL_SOURCES}
    ${BSP_SOURCES}
)
set_target_properties(stm32f4_stress PROPERTIES SUFFIX ".elf")

target_compile_definitions(stm32f4_stress PRIVATE
    DMQ_USER_CONFIG="DelegateMQConfig.h"
)

# USART6 by DMA (Stm32UartTransport::CreateDma(): DMA2 stream 1 RX circular +
# idle line, stream 6 TX) instead of one interrupt per received byte
option(STRESS_UART_DMA "USART6 by DMA instead of per-byte interrupts" OFF)
if(STRESS_UART_DMA)
    target_compile_definitions(stm32f4_stress PRIVATE STRESS_UART_DMA)
endif()

target_include_directories(stm32f4_stress PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"      # FreeRTOSConfig.h, DelegateMQConfig.h
    "${COMMON_DIR}"                    # StressProtocol.h
    "${F4_REF_DIR}"                    # stm32f4xx_hal_conf.h
    ${DMQ_INCLUDE_DIR}
    ${FREERTOS_ROOT_DIR}/include
    ${FREERTOS_ROOT_DIR}/portable/${FREERTOS_PORT_DIR}
    "${STM32_REPO}/Drivers/CMSIS/Include"
    "${STM32_REPO}/Drivers/CMSIS/Device/ST/STM32F4xx/Include"
    "${HAL_DIR}/Inc"
    "${BSP_DIR}/STM32F4-Discovery"
)

# Wrap malloc/calloc/realloc and newlib reentrant _*_r variants so main.cpp
# counts any post-init heap calls
target_link_options(stm32f4_stress PRIVATE
    ${MCU_FLAGS}
    "-T${F4_REF_DIR}/STM32F407VGTX_FLASH.ld"
    --specs=nano.specs
    --specs=nosys.specs
    -Wl,--gc-sections
    -Wl,--wrap=malloc
    -Wl,--wrap=calloc
    -Wl,--wrap=realloc
    -Wl,--wrap=_malloc_r
    -Wl,--wrap=_calloc_r
    -Wl,--wrap=_realloc_r
    "-Wl,-Map=${CMAKE_CURRENT_BINARY_DIR}/stm32f4_stress.map"
    -Wl,--print-memory-usage
)
target_link_libraries(stm32f4_stress PRIVATE m)

add_custom_command(TARGET stm32f4_stress POST_BUILD
    COMMAND ${CMAKE_OBJCOPY} -O ihex   $<TARGET_FILE:stm32f4_stress> ${CMAKE_CURRENT_BINARY_DIR}/stm32f4_stress.hex
    COMMAND ${CMAKE_OBJCOPY} -O binary $<TARGET_FILE:stm32f4_stress> ${CMAKE_CURRENT_BINARY_DIR}/stm32f4_stress.bin
    COMMAND ${CMAKE_SIZE} $<TARGET_FILE:stm32f4_stress>
    COMMENT "Creating stm32f4_stress.hex / .bin"
)
dmq_check_atomic_shared_ptr(stm32f4_stress)
