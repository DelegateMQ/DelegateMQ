cmake_minimum_required(VERSION 3.16)
project(Stm32F4StressHost VERSION 1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# DelegateMQ options (Desktop std::thread + SerialTransport + DataBus)
set(DMQ_THREAD     "DMQ_THREAD_STDLIB")
set(DMQ_SERIALIZE  "DMQ_SERIALIZE_SERIALIZE")
set(DMQ_TRANSPORT  "DMQ_TRANSPORT_SERIAL_PORT")
set(DMQ_DATABUS    "ON")
set(DMQ_ALLOCATOR  "OFF")
set(DMQ_ASSERTS    "OFF")
set(DMQ_LOG        "OFF")
set(DMQ_UTIL       "ON")

set(DMQ_REPO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../..")
include("${DMQ_REPO_DIR}/src/delegate-mq/DelegateMQ.cmake")

# --- libserialport ---
set(SERIALPORT_ROOT "${DMQ_DEPS_DIR}/libserialport")
if(WIN32)
    if(NOT EXISTS "${SERIALPORT_ROOT}/libserialport.h")
        message(FATAL_ERROR "libserialport not found at ${SERIALPORT_ROOT}. Run scripts/01_fetch_repos.py first.")
    endif()
    add_library(stm32f4_serialport SHARED
        "${SERIALPORT_ROOT}/serialport.c"
        "${SERIALPORT_ROOT}/timing.c"
        "${SERIALPORT_ROOT}/windows.c"
    )
    target_compile_definitions(stm32f4_serialport PRIVATE LIBSERIALPORT_MSBUILD)
    target_link_libraries(stm32f4_serialport PRIVATE setupapi)
    target_include_directories(stm32f4_serialport PUBLIC "${SERIALPORT_ROOT}")
    set_target_properties(stm32f4_serialport PROPERTIES OUTPUT_NAME libserialport)
else()
    find_library(SERIALPORT_LIB NAMES serialport
        PATHS "${SERIALPORT_ROOT}/.libs" "${SERIALPORT_ROOT}" NO_DEFAULT_PATH)
    if(NOT SERIALPORT_LIB)
        find_library(SERIALPORT_LIB NAMES serialport)
    endif()
    find_path(SERIALPORT_INCLUDE libserialport.h PATHS "${SERIALPORT_ROOT}")
    if(NOT SERIALPORT_LIB OR NOT SERIALPORT_INCLUDE)
        message(FATAL_ERROR "libserialport not found. Install libserialport-dev or build ${SERIALPORT_ROOT}.")
    endif()
    add_library(stm32f4_serialport UNKNOWN IMPORTED)
    set_target_properties(stm32f4_serialport PROPERTIES
        IMPORTED_LOCATION "${SERIALPORT_LIB}"
        INTERFACE_INCLUDE_DIRECTORIES "${SERIALPORT_INCLUDE}")
endif()

if(MSVC)
    add_compile_options(/EHsc /W3 /utf-8)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS _SILENCE_STDEXT_ARR_ITERS_DEPRECATION_WARNING)
else()
    add_compile_options(-Wall -Wextra)
endif()

add_executable(stm32f4_stress_host
    main.cpp
    ${DMQ_LIB_SOURCES}
    ${DMQ_PORT_SOURCES}
)

target_include_directories(stm32f4_stress_host PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../common"
    ${DMQ_INCLUDE_DIR}
)

target_link_libraries(stm32f4_stress_host PRIVATE stm32f4_serialport)
if(NOT WIN32)
    target_link_libraries(stm32f4_stress_host PRIVATE pthread)
endif()

if(WIN32)
    add_custom_command(TARGET stm32f4_stress_host POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_FILE:stm32f4_serialport>
            $<TARGET_FILE_DIR:stm32f4_stress_host>
    )
endif()
