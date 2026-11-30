# DataBus in a bare-metal super loop (local topics only, no threads, no
# transport). Uses the bare-metal/qemu sample's targets (startup code, linker
# script, 1 ms timer interrupt): -DBM_TARGET=<name>, a folder in ../qemu/targets/.
#
#   cmake -B build-arm-m4 -G Ninja -DBM_TARGET=arm-m4
#   cmake --build build-arm-m4
#   qemu-system-arm -M mps2-an386 -cpu cortex-m4 -kernel build-arm-m4/delegate_app \
#       -nographic -semihosting-config enable=on,target=native

cmake_minimum_required(VERSION 3.16)

set(BM_TARGET "arm-m4" CACHE STRING "Target: a folder in ../qemu/targets/ (arm-m4, arm-m0, ...)")
set(BM_QEMU_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../qemu")
set(BM_TARGET_DIR "${BM_QEMU_DIR}/targets/${BM_TARGET}")
if(NOT EXISTS "${BM_TARGET_DIR}/toolchain.cmake")
    message(FATAL_ERROR "Unknown BM_TARGET '${BM_TARGET}': no ../qemu/targets/${BM_TARGET}/toolchain.cmake")
endif()

# Cross compiler and flags: must be set before project()
include("${BM_TARGET_DIR}/toolchain.cmake")

set(DELEGATE_APP "delegate_app")
project(DataBusLocal VERSION 1.0 LANGUAGES C CXX ASM)

# Bare metal, with DataBus on (it's off by default there) and its desktop
# tools off
set(DMQ_ALLOCATOR "OFF")
set(DMQ_UTIL "ON")
set(DMQ_DATABUS "ON")
set(DMQ_DATABUS_TOOLS "OFF")
set(DMQ_THREAD "DMQ_THREAD_NONE")
set(DMQ_SERIALIZE "DMQ_SERIALIZE_NONE")
set(DMQ_TRANSPORT "DMQ_TRANSPORT_NONE")

include("${CMAKE_CURRENT_SOURCE_DIR}/../../../../src/delegate-mq/DelegateMQ.cmake")

# DMQ_EXTRAS_SOURCES, not DMQ_PORT_SOURCES: the latter has port/fault/Fault.cpp,
# which would collide with main.cpp's own FaultHandler()/WatchdogHandler()
add_executable(${DELEGATE_APP} main.cpp ${DMQ_LIB_SOURCES} ${DMQ_EXTRAS_SOURCES})
# ../qemu for bsp.h
target_include_directories(${DELEGATE_APP} PRIVATE ${DMQ_INCLUDE_DIR} ${BM_QEMU_DIR})
target_compile_features(${DELEGATE_APP} PRIVATE cxx_std_17)

# Startup code, linker script, bsp.cpp and link options of the target
include("${BM_TARGET_DIR}/target.cmake")
