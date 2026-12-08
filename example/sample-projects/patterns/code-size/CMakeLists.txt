# The same application written twice, with DelegateMQ and by hand, so the
# code each needs can be counted. Run run.py after building. See README.md.
cmake_minimum_required(VERSION 3.16)
project(CodeSize VERSION 1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(DMQ_DATABUS "ON")
include("${CMAKE_CURRENT_SOURCE_DIR}/../../../../src/delegate-mq/DelegateMQ.cmake")

# Both versions retry every second, three times (the library default is 2 s)
add_compile_definitions(DMQ_TRANSPORT_MONITOR_TIMEOUT_SEC=1)
if(MSVC)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
    add_compile_options(/utf-8)
endif()

find_package(Threads REQUIRED)

foreach(role sender receiver)
    add_executable(dmq_${role} dmq/${role}_main.cpp ${DMQ_PORT_SOURCES} ${DMQ_LIB_SOURCES})
    target_include_directories(dmq_${role} PRIVATE dmq common ${DMQ_INCLUDE_DIR})
    target_link_libraries(dmq_${role} PRIVATE Threads::Threads)

    add_executable(hand_${role} hand/${role}_main.cpp)
    target_include_directories(hand_${role} PRIVATE hand common)
    target_link_libraries(hand_${role} PRIVATE Threads::Threads)

    if(WIN32)
        target_link_libraries(dmq_${role} PRIVATE ws2_32)
        target_link_libraries(hand_${role} PRIVATE ws2_32)
    endif()
endforeach()
