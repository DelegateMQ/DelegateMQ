# os/zephyr — DelegateMQ feature demo on Zephyr (native_sim simulation port)
#
# Requires a west workspace with Zephyr checked out (NOT the plain sibling
# clone that ThreadX/FreeRTOS use -- see README.md for setup). Manual-only:
# not wired into 01_fetch_repos.py/03_generate_samples.py/04_build_samples.py,
# since it needs `west build`, not a plain `cmake -B build`.
#
# Zephyr owns the executable target itself (created by find_package(Zephyr)
# below, named "app") -- unlike every other sample here, this CMakeLists.txt
# does not call add_executable(); it adds sources/includes to that target.
#
#   west build -b native_sim/native/64 . -d build
#   ./build/zephyr/zephyr.exe

cmake_minimum_required(VERSION 3.20.0)

if(NOT (UNIX AND NOT APPLE))
    message(FATAL_ERROR "os/zephyr only builds on Linux (Zephyr native_sim port).")
endif()

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(DelegateZephyrLinux)

# Set build options
set(DMQ_ALLOCATOR "OFF")
set(DMQ_UTIL "ON")
set(DMQ_THREAD "DMQ_THREAD_ZEPHYR")
set(DMQ_SERIALIZE "DMQ_SERIALIZE_NONE")
set(DMQ_TRANSPORT "DMQ_TRANSPORT_NONE")
include("${CMAKE_SOURCE_DIR}/../../../../src/delegate-mq/DelegateMQ.cmake")
dmq_enable_libstdcxx_atomics()

# Organize delegate source files within IDE (Visual Studio)
source_group("DelegateMQ/Delegate Files" FILES ${DMQ_LIB_SOURCES})
source_group("DelegateMQ/Port Files" FILES ${DMQ_PORT_ONLY_SOURCES})
source_group("DelegateMQ/Extras Files" FILES ${DMQ_EXTRAS_SOURCES})

# The portable tests every OS port sample runs (test/portable)
include("${CMAKE_SOURCE_DIR}/../../../../test/portable/PortableTests.cmake")
target_sources(app PRIVATE main_delegate.cpp ${PORTABLE_TESTS_SOURCES} ${DMQ_LIB_SOURCES} ${DMQ_PORT_SOURCES})
target_include_directories(app PRIVATE ${DMQ_INCLUDE_DIR} ${PORTABLE_TESTS_DIR})

if(NOT CONFIG_ARCH_POSIX)
    # A Cortex-M board under QEMU (e.g. mps2/an385, -DBOARD=mps2/an385
    # -DZEPHYR_TOOLCHAIN_VARIANT=zephyr): os/cmsis-rtos2's cortex_m_qemu.cpp
    # ends QEMU through semihosting with the test result, including on a
    # fault, which DMQ_CUSTOM_FAULT_HANDLER routes there. This build is what
    # shows ZephyrThread links and runs on a 32-bit Cortex-M.
    target_sources(app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../cmsis-rtos2/cortex_m_qemu.cpp)
    target_compile_definitions(app PRIVATE DMQ_CUSTOM_FAULT_HANDLER)
endif()
