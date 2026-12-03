# transport/zephyr-udp — DelegateMQ remote delegate demo over Zephyr's
# native UDP (BSD Socket API), on the official native_sim simulation port.
#
# A single native_sim process, in-process loopback (127.0.0.1): a Sender
# and Receiver both run here, communicating over real Zephyr network-stack
# UDP sockets rather than calling each other directly -- the same pattern
# transport/serializer's udp builds use on Linux and Windows.
#
# Requires a west workspace with Zephyr checked out -- see ../../os/zephyr's
# README.md for setup (identical prerequisites). Manual-only: not wired
# into 01_fetch_repos.py/03_generate_samples.py/04_build_samples.py, since
# it needs `west build`, not a plain `cmake -B build`.
#
# Zephyr owns the executable target itself (created by find_package(Zephyr)
# below, named "app") -- unlike every other sample here, this CMakeLists.txt
# does not call add_executable(); it adds sources/includes to that target.
#
#   west build -b native_sim/native/64 . -d build
#   ./build/zephyr/zephyr.exe
#
# -DZEPHYR_TCP=ON builds the same app over ZephyrTcpTransport instead
# (the Receiver a TCP server, the Sender its client; prj.conf enables TCP).

cmake_minimum_required(VERSION 3.20.0)

if(NOT (UNIX AND NOT APPLE))
    message(FATAL_ERROR "transport/zephyr-udp only builds on Linux (Zephyr native_sim port).")
endif()

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(DelegateZephyrUdpSerializer)

# Set build options
set(DMQ_ALLOCATOR "OFF")
set(DMQ_UTIL "ON")
set(DMQ_THREAD "DMQ_THREAD_ZEPHYR")
set(DMQ_SERIALIZE "DMQ_SERIALIZE_SERIALIZE")
option(ZEPHYR_TCP "ZephyrTcpTransport instead of ZephyrUdpTransport" OFF)
if(ZEPHYR_TCP)
    set(DMQ_TRANSPORT "DMQ_TRANSPORT_ZEPHYR_TCP")
else()
    set(DMQ_TRANSPORT "DMQ_TRANSPORT_ZEPHYR_UDP")
endif()
include("${CMAKE_SOURCE_DIR}/../../../../src/delegate-mq/DelegateMQ.cmake")

# Organize delegate source files within IDE (Visual Studio)
source_group("DelegateMQ/Delegate Files" FILES ${DMQ_LIB_SOURCES})
source_group("DelegateMQ/Port Files" FILES ${DMQ_PORT_ONLY_SOURCES})
source_group("DelegateMQ/Extras Files" FILES ${DMQ_EXTRAS_SOURCES})

target_sources(app PRIVATE main_delegate.cpp data.cpp ${DMQ_LIB_SOURCES} ${DMQ_PORT_SOURCES})
target_include_directories(app PRIVATE ${DMQ_INCLUDE_DIR} .)
if(ZEPHYR_TCP)
    target_compile_definitions(app PRIVATE SAMPLE_ZEPHYR_TCP)
endif()
