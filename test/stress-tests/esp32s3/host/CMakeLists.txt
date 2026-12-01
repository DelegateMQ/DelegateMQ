# Host application for the ESP32-S3 Comms + Dual-Core SMP + ISR stress test.
# Standalone CMake project (not hooked into the main repo CMakeLists yet).
#
# Build on Windows:
#   cmake -S test/stress-tests/esp32s3/host -B test/stress-tests/esp32s3/build-host
#   cmake --build test/stress-tests/esp32s3/build-host --config Release
#
# Run:
#   .\test\stress-tests\esp32s3\build-host\Release\esp32s3_stress_host.exe --board 192.168.0.241

cmake_minimum_required(VERSION 3.16)
project(Esp32S3StressHost VERSION 1.0 LANGUAGES CXX)

set(DMQ_REPO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../..")

set(DMQ_THREAD    "DMQ_THREAD_STDLIB")
set(DMQ_SERIALIZE "DMQ_SERIALIZE_SERIALIZE")
set(DMQ_DATABUS   "ON")
set(DMQ_UTIL      "ON")
if(WIN32)
    set(DMQ_TRANSPORT "DMQ_TRANSPORT_WIN32_UDP")
else()
    set(DMQ_TRANSPORT "DMQ_TRANSPORT_LINUX_UDP")
endif()

include("${DMQ_REPO_DIR}/src/delegate-mq/DelegateMQ.cmake")

add_executable(esp32s3_stress_host
    main.cpp
    ${DMQ_LIB_SOURCES}
    ${DMQ_PORT_SOURCES}
)

target_include_directories(esp32s3_stress_host PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../common"
    ${DMQ_INCLUDE_DIR}
)

target_compile_features(esp32s3_stress_host PRIVATE cxx_std_17)

if(WIN32)
    target_link_libraries(esp32s3_stress_host PRIVATE ws2_32)
else()
    find_package(Threads REQUIRED)
    target_link_libraries(esp32s3_stress_host PRIVATE Threads::Threads)
endif()
