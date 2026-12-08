cmake_minimum_required(VERSION 3.16)
project(CellutronController VERSION 1.0 LANGUAGES CXX C)
set_property(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} PROPERTY VS_STARTUP_PROJECT cellutron_controller)

# Force compiler optimizations on DelegateMQ templates even in Debug builds
# (GCC/Clang only, no-op on MSVC). See DMQ_FORCE_OPTIMIZE_DEBUG in
# DelegateOpt.h. Enable with: cmake -DDMQ_FORCE_OPTIMIZE_DEBUG=ON ...
option(DMQ_FORCE_OPTIMIZE_DEBUG "Force compiler optimizations on DelegateMQ templates even in Debug builds" OFF)
if(DMQ_FORCE_OPTIMIZE_DEBUG)
    add_compile_definitions(DMQ_FORCE_OPTIMIZE_DEBUG)
endif()

# If not building from the top-level Cellutron project, define variables
if (NOT CELLUTRON_COMMON_DIR)
    set(CELLUTRON_COMMON_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../common)
endif()
if (NOT CELLUTRON_RTOS)
    set(CELLUTRON_RTOS "FREERTOS")
endif()

# Set thread port for this processor — flip with -DCELLUTRON_RTOS=THREADX
if (CELLUTRON_RTOS STREQUAL "THREADX")
    set(DMQ_THREAD "DMQ_THREAD_THREADX")
else()
    set(DMQ_THREAD "DMQ_THREAD_FREERTOS")
endif()
set(DMQ_SERIALIZE "DMQ_SERIALIZE_SERIALIZE")
set(DMQ_DATABUS "ON")
set(DMQ_ALLOCATOR "ON")

# Include DelegateMQ setup
include("${CMAKE_CURRENT_SOURCE_DIR}/../../../src/delegate-mq/DelegateMQ.cmake")

# State machines: active-fsm, fetched by scripts/01_fetch_repos.py into
# ${DMQ_DEPS_DIR}/active-fsm. Only its state-machine/ folder is used. Point
# -DACTIVE_FSM_DIR=<path> at another checkout to use that instead.
set(ACTIVE_FSM_DIR "${DMQ_DEPS_DIR}/active-fsm" CACHE PATH "active-fsm checkout")
if(NOT EXISTS "${ACTIVE_FSM_DIR}/state-machine/StateMachine.h")
    message(FATAL_ERROR "active-fsm not found at ${ACTIVE_FSM_DIR}. "
        "Run scripts/01_fetch_repos.py, or set -DACTIVE_FSM_DIR=<path>.")
endif()
file(GLOB FSM_SOURCES "${ACTIVE_FSM_DIR}/state-machine/*.cpp" "${ACTIVE_FSM_DIR}/state-machine/*.h")

set(TOOLS_BRIDGE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../tools/bridge")
set(TOOLS_SRC_DIR    "${CMAKE_CURRENT_SOURCE_DIR}/../../../tools/net")

# Glob common sources but exclude SQLite
file(GLOB_RECURSE ALL_COMMON_SOURCES CONFIGURE_DEPENDS "${CELLUTRON_COMMON_DIR}/*.h" "${CELLUTRON_COMMON_DIR}/*.cpp" "${CELLUTRON_COMMON_DIR}/*.c")
set(COMMON_SOURCES ${ALL_COMMON_SOURCES})

# NetworkNode is header-only; only RemoteConfig.cpp needs explicit inclusion
list(APPEND COMMON_SOURCES "${CELLUTRON_COMMON_DIR}/util/RemoteConfig.cpp")
list(APPEND COMMON_SOURCES "${TOOLS_BRIDGE_DIR}/spy/SpyBridge.cpp")
list(APPEND COMMON_SOURCES "${TOOLS_BRIDGE_DIR}/node/NodeBridge.cpp")
list(REMOVE_DUPLICATES COMMON_SOURCES)

foreach(FILE_PATH ${COMMON_SOURCES})
    if(FILE_PATH MATCHES "sqlite")
        list(REMOVE_ITEM COMMON_SOURCES ${FILE_PATH})
    endif()
endforeach()

# Controller application sources
set(PROCESS_FILES 
    process/Process.cpp
    process/Process.h
    process/CellProcess.cpp
    process/CellProcess.h
    process/PumpProcess.cpp
    process/PumpProcess.h
)

set(ACTUATOR_FILES 
    actuators/Actuators.cpp
    actuators/Actuators.h
    actuators/Centrifuge.cpp
    actuators/Centrifuge.h
    actuators/Pump.h
    actuators/Valve.h
)

set(SENSOR_FILES 
    sensors/Sensors.cpp
    sensors/Sensors.h
    sensors/AirSensor.h
    sensors/PressureSensor.h
    sensors/RpmSensor.h
)

set(SYSTEM_FILES
    system/System.cpp
    system/System.h
)

if (CELLUTRON_RTOS STREQUAL "THREADX")
    set(CONTROLLER_MAIN_FILE main_threadx.cpp)
else()
    set(CONTROLLER_MAIN_FILE main.cpp)
endif()

add_executable(cellutron_controller
    ${CONTROLLER_MAIN_FILE}
    ${PROCESS_FILES}
    ${ACTUATOR_FILES}
    ${SENSOR_FILES}
    ${SYSTEM_FILES}
    ${COMMON_SOURCES}
    ${FSM_SOURCES}
    ${DMQ_LIB_SOURCES}
    ${DMQ_PORT_SOURCES}
    ${FREERTOS_SOURCES}
)

target_compile_definitions(cellutron_controller PRIVATE
    ${DMQ_COMPILE_DEFINITIONS}
    DMQ_USER_CONFIG="DelegateMQConfig.h"
    # Disable MSVC debug iterator orphan tracking (_Lockit). The FreeRTOS-Windows
    # port uses SuspendThread for context switches, which can preempt a task while
    # it holds _Lockit, blocking any other task that needs it at the OS level.
    # Must be a compile-definition (not a header define) so it precedes all STL includes.
    $<$<CXX_COMPILER_ID:MSVC>:_ITERATOR_DEBUG_LEVEL=0>
)

if (CELLUTRON_RTOS STREQUAL "THREADX")
    target_link_libraries(cellutron_controller PRIVATE ${THREADX_LIBRARIES})
else()
    target_link_libraries(cellutron_controller PRIVATE ${FREERTOS_LIBRARIES})
endif()

# Organize delegate source files within IDE (Visual Studio)
source_group("Source Files" FILES main.cpp)
source_group("Process Files" FILES ${PROCESS_FILES})
source_group("Actuator Files" FILES ${ACTUATOR_FILES})
source_group("Sensor Files" FILES ${SENSOR_FILES})
source_group("System Files" FILES ${SYSTEM_FILES})
source_group("Common Files" FILES ${COMMON_SOURCES})
source_group("active-fsm" FILES ${FSM_SOURCES})
source_group("DelegateMQ/Delegate Files" FILES ${DMQ_LIB_SOURCES})
source_group("DelegateMQ/Port Files" FILES ${DMQ_PORT_ONLY_SOURCES})
source_group("DelegateMQ/Extras Files" FILES ${DMQ_EXTRAS_SOURCES})
source_group("FreeRTOS Files" FILES ${FREERTOS_SOURCES})

target_include_directories(cellutron_controller PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CELLUTRON_COMMON_DIR}
    ${CELLUTRON_COMMON_DIR}/util
    ${CELLUTRON_COMMON_DIR}/messages
    ${ACTIVE_FSM_DIR}/state-machine
    ${DMQ_INCLUDE_DIR}
    ${DMQ_ROOT_DIR}      # active-fsm still includes the pre-4.0.0 form ("DelegateMQ.h")
    ${SPDLOG_INCLUDE_DIR}
    ${TOOLS_BRIDGE_DIR}/spy
    ${TOOLS_BRIDGE_DIR}/node
    ${TOOLS_SRC_DIR}
)

if (NOT CELLUTRON_RTOS STREQUAL "THREADX")
    # ThreadX's azrtos::threadx target exports its own include dirs PUBLIC via
    # target_link_libraries above; FreeRTOS has no such CMake integration.
    target_include_directories(cellutron_controller PRIVATE
        ${FREERTOS_ROOT_DIR}/include
        ${FREERTOS_ROOT_DIR}/portable/${FREERTOS_PORT_DIR}
    )
endif()
