# NUCLEO-H755ZI-Q Comms Stress Test Firmware (Cortex-M7 + Cortex-M4).
# Standalone CMake project (not hooked into the main repo build yet).
#
# Build:
#   cmake -S test/stress-tests/h755/firmware -B test/stress-tests/h755/build-fw -G Ninja
#   cmake --build test/stress-tests/h755/build-fw
#
# Outputs:
#   build-fw/h755_stress_cm7.elf  (flash bank 1: Ethernet UDP <-> SRAM4 SHM gateway)
#   build-fw/h755_stress_cm4.elf  (flash bank 2: SRAM4 SHM <-> M4 worker)

cmake_minimum_required(VERSION 3.20)

set(CMAKE_TOOLCHAIN_FILE "${CMAKE_CURRENT_SOURCE_DIR}/arm-none-eabi.cmake" CACHE FILEPATH "")
project(H755StressFirmware LANGUAGES C CXX ASM)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()
set(CMAKE_C_FLAGS_DEBUG     "-Og -g3")
set(CMAKE_CXX_FLAGS_DEBUG   "-Og -g3")
set(CMAKE_C_FLAGS_RELEASE   "-O2 -g")
set(CMAKE_CXX_FLAGS_RELEASE "-O2 -g")

# --- Paths ---
set(STRESS_COMMON_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../common")
set(DMQ_REPO_DIR      "${CMAKE_CURRENT_SOURCE_DIR}/../../../..")

# STM32Cube FW_H7: V1.12.1 or newest installed
if(DEFINED ENV{USERPROFILE})
    set(_home "$ENV{USERPROFILE}")
else()
    set(_home "$ENV{HOME}")
endif()
file(TO_CMAKE_PATH "${_home}/STM32Cube/Repository" _cube_repo)
if(DEFINED ENV{STM32CUBE_H7_DIR})
    set(_cube_default "$ENV{STM32CUBE_H7_DIR}")
else()
    set(_cube_default "${_cube_repo}/STM32Cube_FW_H7_V1.12.1")
    if(NOT EXISTS "${_cube_default}")
        file(GLOB _cube_found LIST_DIRECTORIES true "${_cube_repo}/STM32Cube_FW_H7_V*")
        if(_cube_found)
            list(SORT _cube_found COMPARE NATURAL ORDER DESCENDING)
            list(GET _cube_found 0 _cube_default)
        endif()
    endif()
endif()
set(STM32CUBE_H7_DIR "${_cube_default}" CACHE PATH "STM32Cube FW_H7 package (HAL, CMSIS)")
if(NOT EXISTS "${STM32CUBE_H7_DIR}/Drivers/STM32H7xx_HAL_Driver")
    message(FATAL_ERROR "STM32Cube FW_H7 not found at '${STM32CUBE_H7_DIR}'. Set STM32CUBE_H7_DIR.")
endif()

# --- DelegateMQ options ---
set(DMQ_THREAD     "DMQ_THREAD_FREERTOS")
set(DMQ_SERIALIZE  "DMQ_SERIALIZE_SERIALIZE")
set(DMQ_TRANSPORT  "DMQ_TRANSPORT_ARM_LWIP_UDP")
set(DMQ_DATABUS    "ON")
set(DMQ_ALLOCATOR  "ON")
set(DMQ_ASSERTS    "ON")
set(DMQ_UTIL       "ON")
set(FREERTOS_PORT_DIR "GCC/ARM_CM4F")
set(FREERTOS_HEAP     "heap_4")
set(DMQ_NO_GLOBAL_DEFINITIONS ON)
include("${DMQ_REPO_DIR}/src/delegate-mq/DelegateMQ.cmake")
dmq_enable_libstdcxx_atomics()
set(DMQ_DEFINES_CM7 ${DMQ_COMPILE_DEFINITIONS})
set(DMQ_DEFINES_CM4 ${DMQ_COMPILE_DEFINITIONS})
list(TRANSFORM DMQ_DEFINES_CM4 REPLACE "^DMQ_TRANSPORT_ARM_LWIP_UDP$" "DMQ_TRANSPORT_NONE")

# --- STM32H7 HAL and CMSIS ---
set(HAL_DIR "${STM32CUBE_H7_DIR}/Drivers/STM32H7xx_HAL_Driver")
set(CMSIS_DEV_DIR "${STM32CUBE_H7_DIR}/Drivers/CMSIS/Device/ST/STM32H7xx")
set(LAN8742_DIR "${STM32CUBE_H7_DIR}/Drivers/BSP/Components/lan8742")
set(HAL_SOURCES "")
foreach(_m hal hal_cortex hal_rcc hal_rcc_ex hal_gpio hal_pwr hal_pwr_ex hal_hsem
           hal_uart hal_uart_ex hal_dma hal_dma_ex hal_mdma hal_exti hal_flash hal_flash_ex)
    list(APPEND HAL_SOURCES "${HAL_DIR}/Src/stm32h7xx_${_m}.c")
endforeach()

set(BOARD_INCLUDES
    "${STRESS_COMMON_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/common"
    "${HAL_DIR}/Inc"
    "${CMSIS_DEV_DIR}/Include"
    "${STM32CUBE_H7_DIR}/Drivers/CMSIS/Include"
    ${DMQ_INCLUDE_DIR}
    ${DMQ_EXTERNAL_INCLUDE_DIRS}
)

# Keep USE_PWR_DIRECT_SMPS_SUPPLY! (NUCLEO-H755ZI-Q is wired for SMPS, not LDO)
set(BOARD_DEFINES STM32H755xx USE_HAL_DRIVER USE_PWR_DIRECT_SMPS_SUPPLY USER_VECT_TAB_ADDRESS
    DMQ_USER_CONFIG="DelegateMQConfig.h" DMQ_CUSTOM_FAULT_HANDLER)
set(COMMON_FLAGS -mthumb -mfloat-abi=hard -ffunction-sections -fdata-sections -Wall)
set(CXX_FLAGS -fno-exceptions -fno-rtti -fno-threadsafe-statics -fno-use-cxa-atexit)

function(h755_image target core ld)
    if(core STREQUAL "CM7")
        set(cpu -mcpu=cortex-m7 -mfpu=fpv5-d16)
    else()
        set(cpu -mcpu=cortex-m4 -mfpu=fpv4-sp-d16)
    endif()
    target_sources(${target} PRIVATE
        ${HAL_SOURCES}
        "${CMSIS_DEV_DIR}/Source/Templates/system_stm32h7xx_dualcore_boot_cm4_cm7.c"
        "${CMSIS_DEV_DIR}/Source/Templates/gcc/startup_stm32h755xx.s"
        "${CMAKE_CURRENT_SOURCE_DIR}/common/syscalls.c"
    )
    target_include_directories(${target} PRIVATE ${BOARD_INCLUDES})
    target_compile_definitions(${target} PRIVATE ${BOARD_DEFINES} CORE_${core})
    target_compile_options(${target} PRIVATE ${cpu} ${COMMON_FLAGS}
        $<$<COMPILE_LANGUAGE:CXX>:${CXX_FLAGS}>
        $<$<COMPILE_LANGUAGE:ASM>:-x assembler-with-cpp>)
    target_compile_features(${target} PRIVATE cxx_std_17)
    target_link_options(${target} PRIVATE ${cpu} -mthumb -mfloat-abi=hard
        "-T${ld}" --specs=nano.specs
        -Wl,--gc-sections "-Wl,-Map=${CMAKE_CURRENT_BINARY_DIR}/${target}.map"
        -Wl,--print-memory-usage)
    target_link_libraries(${target} PRIVATE c m)
    set_target_properties(${target} PROPERTIES SUFFIX ".elf" LINK_DEPENDS "${ld}")
    dmq_check_atomic_shared_ptr(${target})
endfunction()

set(FREERTOS_COMPILED_SOURCES ${FREERTOS_SOURCES})
list(FILTER FREERTOS_COMPILED_SOURCES INCLUDE REGEX ".*\\.c$")
set(DMQ_COMPILED_SOURCES ${DMQ_LIB_SOURCES} ${DMQ_PORT_SOURCES})
list(FILTER DMQ_COMPILED_SOURCES INCLUDE REGEX ".*\\.(c|cpp)$")

set(STRESS_SHARED_SOURCES
    common/Shared.cpp
    common/HsemSignal.cpp
    ${DMQ_COMPILED_SOURCES}
    ${FREERTOS_COMPILED_SOURCES}
)

# --- lwIP 2.2 (external/lwip) ---
set(LWIP_DIR "${DMQ_DEPS_DIR}/lwip")
file(GLOB LWIP_CM7_SOURCES
    "${LWIP_DIR}/src/core/*.c"
    "${LWIP_DIR}/src/core/ipv4/*.c"
    "${LWIP_DIR}/src/api/*.c")
list(APPEND LWIP_CM7_SOURCES
    "${LWIP_DIR}/src/netif/ethernet.c"
    "${LWIP_DIR}/contrib/ports/freertos/sys_arch.c")

# --------------------------------------------------------------------------
# Cortex-M7: Ethernet UDP <-> DataBus <-> SRAM4 SHM Gateway
# --------------------------------------------------------------------------
add_executable(h755_stress_cm7
    ${STRESS_SHARED_SOURCES}
    cm7/main.cpp
    cm7/system.c
    cm7/board.c
    cm7/hooks.c
    cm7/net.c
    cm7/ethernetif.c
    "${LAN8742_DIR}/lan8742.c"
    "${HAL_DIR}/Src/stm32h7xx_hal_eth.c"
    "${HAL_DIR}/Src/stm32h7xx_hal_eth_ex.c"
    ${LWIP_CM7_SOURCES}
)
h755_image(h755_stress_cm7 CM7 "${CMAKE_CURRENT_SOURCE_DIR}/cm7/stm32h755_cm7.ld")
target_include_directories(h755_stress_cm7 BEFORE PRIVATE
    cm7
    cm7/lwip
    "${LWIP_DIR}/contrib/ports/freertos/include"
    "${LWIP_DIR}/src/include"
    "${LAN8742_DIR}"
    "${FREERTOS_ROOT_DIR}/include"
    "${FREERTOS_ROOT_DIR}/portable/${FREERTOS_PORT_DIR}"
)
target_compile_definitions(h755_stress_cm7 PRIVATE ${DMQ_DEFINES_CM7})

# --------------------------------------------------------------------------
# Cortex-M4: SRAM4 SHM <-> DataBus <-> M4 Worker
# --------------------------------------------------------------------------
add_executable(h755_stress_cm4
    ${STRESS_SHARED_SOURCES}
    cm4/main.c
    cm4/stress_cm4.cpp
    cm4/hooks.c
    cm4/stm32h7xx_it.c
)
h755_image(h755_stress_cm4 CM4 "${CMAKE_CURRENT_SOURCE_DIR}/cm4/stm32h755_cm4.ld")
target_include_directories(h755_stress_cm4 BEFORE PRIVATE
    cm4
    "${FREERTOS_ROOT_DIR}/include"
    "${FREERTOS_ROOT_DIR}/portable/${FREERTOS_PORT_DIR}"
)
target_compile_definitions(h755_stress_cm4 PRIVATE ${DMQ_DEFINES_CM4})
