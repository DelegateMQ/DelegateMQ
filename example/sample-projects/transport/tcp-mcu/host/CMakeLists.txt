# PC side of the tcp-mcu sample: drives the board's ArmLwipTcpTransport with
# Win32TcpTransport (Windows) or LinuxTcpTransport (Linux).
#
#   cmake -S . -B build
#   cmake --build build --config Release
#   build/Release/tcp_mcu_host <board-ip>        (Windows)
#   build/tcp_mcu_host <board-ip>                (Linux)

cmake_minimum_required(VERSION 3.16)
project(tcp_mcu_host LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(DMQ_REPO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../../..")

if(WIN32)
    set(DMQ_TRANSPORT "DMQ_TRANSPORT_WIN32_TCP")
else()
    set(DMQ_TRANSPORT "DMQ_TRANSPORT_LINUX_TCP")
endif()
set(DMQ_SERIALIZE "DMQ_SERIALIZE_SERIALIZE")
set(DMQ_DATABUS   "ON")
set(DMQ_UTIL      "ON")
include("${DMQ_REPO_DIR}/src/delegate-mq/DelegateMQ.cmake")

add_executable(tcp_mcu_host
    main.cpp
    ../TcpMcuProtocol.h
    ${DMQ_LIB_SOURCES}
    ${DMQ_PORT_SOURCES}
)
target_include_directories(tcp_mcu_host PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/.."
    ${DMQ_INCLUDE_DIR}
)
if(MSVC)
    target_compile_options(tcp_mcu_host PRIVATE /bigobj)
endif()
if(WIN32)
    target_link_libraries(tcp_mcu_host PRIVATE ws2_32)
else()
    find_package(Threads REQUIRED)
    target_link_libraries(tcp_mcu_host PRIVATE Threads::Threads)
endif()
