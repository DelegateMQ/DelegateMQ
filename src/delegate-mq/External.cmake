include(CMakeFindDependencyMacro)

# Previously, this checked if "${_var}" (the variable name) existed as a file.
# Now it correctly checks "${_file}" (the actual path).
macro(set_and_check _var _file)
    set(${_var} "${_file}")
    if(NOT EXISTS "${_file}")
        message(FATAL_ERROR "File or directory ${_file} referenced by variable ${_var} does not exist!")
    endif()
endmacro()

# Outputs below are only set for the selected ports; clear what an earlier
# include in this scope (or a parent's) may have left.
foreach(_dmq_var FREERTOS_SOURCES FREERTOS_LIBRARIES THREADX_LIBRARIES LWIP_SOURCES NETX_SOURCES)
    set(${_dmq_var} "")
endforeach()

# ---------------------------------------------------------------------------
# ZeroMQ library package
# ---------------------------------------------------------------------------
if(DMQ_TRANSPORT STREQUAL "DMQ_TRANSPORT_ZEROMQ")
    set(ZMQ_ROOT "${DMQ_DEPS_DIR}/zeromq/install")
    list(APPEND CMAKE_PREFIX_PATH "${ZMQ_ROOT}")

    find_package(ZeroMQ CONFIG REQUIRED)

    if (ZeroMQ_FOUND)
        message(STATUS "ZeroMQ found: ${ZeroMQ_VERSION}")
        if(TARGET libzmq-static AND NOT TARGET libzmq)
            add_library(libzmq ALIAS libzmq-static)
        endif()
        dmq_compile_definitions(ZMQ_STATIC)
    else()
        message(FATAL_ERROR "ZeroMQ not found in ${ZMQ_ROOT}")
    endif()
endif()

# ---------------------------------------------------------------------------
# NNG library
# ---------------------------------------------------------------------------
if(DMQ_TRANSPORT STREQUAL "DMQ_TRANSPORT_NNG")
    if(CMAKE_SYSTEM_NAME STREQUAL "Windows")
        # Fixed: Point to the 'install' folder where headers actually live after build
        set_and_check(NNG_INCLUDE_DIR "${DMQ_DEPS_DIR}/nng/install/include")
        set_and_check(NNG_LIBRARY_DIR "${DMQ_DEPS_DIR}/nng/install/lib")
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        # The copy 02_build_libs.py installs under DMQ_DEPS_DIR, as on Windows.
        # Set -DDMQ_NNG_PREFIX=<path> to use another install (e.g. /usr/local).
        if(DMQ_NNG_PREFIX)
            set(_dmq_nng_prefix "${DMQ_NNG_PREFIX}")
        else()
            set(_dmq_nng_prefix "${DMQ_DEPS_DIR}/nng/install")
        endif()
        set_and_check(NNG_INCLUDE_DIR "${_dmq_nng_prefix}/include")
        if(EXISTS "${_dmq_nng_prefix}/lib64" AND NOT EXISTS "${_dmq_nng_prefix}/lib")
            set_and_check(NNG_LIBRARY_DIR "${_dmq_nng_prefix}/lib64")   # some distros' GNUInstallDirs
        else()
            set_and_check(NNG_LIBRARY_DIR "${_dmq_nng_prefix}/lib")
        endif()
    endif()
endif()

# ---------------------------------------------------------------------------
# MQTT C library
# ---------------------------------------------------------------------------
if(DMQ_TRANSPORT STREQUAL "DMQ_TRANSPORT_MQTT")
    # Define root relative to DelegateMQ source
    set(MQTT_ROOT "${DMQ_DEPS_DIR}/mqtt")

    if(CMAKE_SYSTEM_NAME STREQUAL "Windows")
        # 1. Headers
        # Note: If 'install' step wasn't run, headers might be in "${MQTT_ROOT}/src"
        set_and_check(MQTT_INCLUDE_DIR "${MQTT_ROOT}/install/include")
        
        # 2. Library (Lib) Directory (for linking)
        # Point to build/src where the .lib files are generated
        set(MQTT_LIBRARY_DIR "${MQTT_ROOT}/build/src")
        
        # 3. Binary (DLL) Directory (for runtime copy)
        # Point to build/src where the .dll files are generated
        set(MQTT_BINARY_DIR "${MQTT_ROOT}/build/src")

        # Fallback for manual definition if needed
        set(MQTT_LIBRARY 
            "${MQTT_LIBRARY_DIR}/paho-mqtt3c.lib"
            "ws2_32" "Rpcrt4" "Crypt32"
        )
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        # The copy 02_build_libs.py installs under DMQ_DEPS_DIR, as on Windows.
        # Set -DDMQ_MQTT_PREFIX=<path> to use another install (e.g. /usr/local).
        if(DMQ_MQTT_PREFIX)
            set(_dmq_mqtt_prefix "${DMQ_MQTT_PREFIX}")
        else()
            set(_dmq_mqtt_prefix "${MQTT_ROOT}/install")
        endif()
        set_and_check(MQTT_INCLUDE_DIR "${_dmq_mqtt_prefix}/include")
        if(EXISTS "${_dmq_mqtt_prefix}/lib64" AND NOT EXISTS "${_dmq_mqtt_prefix}/lib")
            set(MQTT_LIBRARY_DIR "${_dmq_mqtt_prefix}/lib64")   # some distros' GNUInstallDirs
        else()
            set(MQTT_LIBRARY_DIR "${_dmq_mqtt_prefix}/lib")
        endif()
        set_and_check(MQTT_LIBRARY "${MQTT_LIBRARY_DIR}/libpaho-mqtt3c.so")
        set(MQTT_BINARY_DIR "${_dmq_mqtt_prefix}/bin")   # used only for the Windows DLL copy
    endif()
endif()

# ---------------------------------------------------------------------------
# libserialport library
# ---------------------------------------------------------------------------
if(DMQ_TRANSPORT STREQUAL "DMQ_TRANSPORT_SERIAL_PORT")
    set(SERIALPORT_ROOT "${DMQ_DEPS_DIR}/libserialport")

    if(CMAKE_SYSTEM_NAME STREQUAL "Windows")
        # 1. Header: Found in the root of the source folder (libserialport.h)
        set_and_check(SERIALPORT_INCLUDE_DIR "${SERIALPORT_ROOT}") 
        
        # 2. Library: Found in the Visual Studio build output folder
        # Note: Change 'Debug' to 'Release' if building in Release mode
        set_and_check(SERIALPORT_LIBRARY_DIR "${SERIALPORT_ROOT}/x64/Debug")

    elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        # 1. Header: Found in the root of the source folder
        set_and_check(SERIALPORT_INCLUDE_DIR "${SERIALPORT_ROOT}") 
        
        # 2. Library: Found in the local build directory
        # Standard Autotools builds (./configure && make) place .so files in the hidden .libs/ directory
        if(EXISTS "${SERIALPORT_ROOT}/.libs")
            set_and_check(SERIALPORT_LIBRARY_DIR "${SERIALPORT_ROOT}/.libs")
        else()
            # Fallback: Check root if built differently
            set_and_check(SERIALPORT_LIBRARY_DIR "${SERIALPORT_ROOT}")
        endif()
    endif()
endif()

# ---------------------------------------------------------------------------
# lwIP library (For ARM/Embedded)
# ---------------------------------------------------------------------------
if(DMQ_TRANSPORT STREQUAL "DMQ_TRANSPORT_ARM_LWIP_UDP" OR
   DMQ_TRANSPORT STREQUAL "DMQ_TRANSPORT_ARM_LWIP_NETCONN_UDP" OR
   DMQ_TRANSPORT STREQUAL "DMQ_TRANSPORT_ARM_LWIP_TCP")
    
    # Adjust this path if your lwIP root is different
    set(LWIP_ROOT "${DMQ_DEPS_DIR}/lwip")

    # lwIP 2.x headers (lwIP 1.4's separate src/include/ipv4 is gone)
    set_and_check(LWIP_INCLUDE_DIR_1 "${LWIP_ROOT}/src/include")

    # arch/cc.h and sys_arch.h. This is lwIP's Unix (host) port, used by
    # example/sample-projects/transport/serializer's lwip build; a board build
    # uses its own port's include directory instead, and every build supplies
    # its own lwipopts.h.
    set(LWIP_INCLUDE_DIR_3 "${LWIP_ROOT}/contrib/ports/unix/port/include")

    set(LWIP_INCLUDE_DIRS
        "${LWIP_INCLUDE_DIR_1}"
        "${LWIP_INCLUDE_DIR_3}"
    )
    
    # Collect core lwIP sources
    file(GLOB_RECURSE LWIP_SOURCES 
        "${LWIP_ROOT}/src/core/*.c"
        "${LWIP_ROOT}/src/api/*.c"
        "${LWIP_ROOT}/src/netif/*.c"
    )
endif()

# ---------------------------------------------------------------------------
# NetX / NetX Duo library (For ThreadX)
# ---------------------------------------------------------------------------
if(DMQ_TRANSPORT STREQUAL "DMQ_TRANSPORT_THREADX_UDP" OR DMQ_TRANSPORT STREQUAL "DMQ_TRANSPORT_THREADX_TCP")
    # Adjust this path to your NetX / NetX Duo root
    set(NETX_ROOT "${DMQ_DEPS_DIR}/netxduo")
    
    # Verify root
    set_and_check(NETX_INCLUDE_DIR "${NETX_ROOT}/common/inc")
    
    # Collect common sources
    file(GLOB NETX_SOURCES 
        "${NETX_ROOT}/common/src/*.c"
        "${NETX_ROOT}/common/inc/*.h"
    )
    
    # Note: Architecture-specific ports usually handled by your main ThreadX build system
endif()
    
# ---------------------------------------------------------------------------
# MessagePack
# ---------------------------------------------------------------------------
if(DMQ_SERIALIZE STREQUAL "DMQ_SERIALIZE_MSGPACK")
    dmq_compile_definitions(MSGPACK_NO_BOOST)
    set_and_check(MSGPACK_INCLUDE_DIR "${DMQ_DEPS_DIR}/msgpack-c/include")
endif()

# ---------------------------------------------------------------------------
# Cereal
# ---------------------------------------------------------------------------
if(DMQ_SERIALIZE STREQUAL "DMQ_SERIALIZE_CEREAL")
    set_and_check(CEREAL_INCLUDE_DIR "${DMQ_DEPS_DIR}/cereal/include")
endif()

# ---------------------------------------------------------------------------
# Bitsery
# ---------------------------------------------------------------------------
if(DMQ_SERIALIZE STREQUAL "DMQ_SERIALIZE_BITSERY")
    set_and_check(BITSERY_INCLUDE_DIR "${DMQ_DEPS_DIR}/bitsery/include")
endif()

# ---------------------------------------------------------------------------
# RapidJSON
# ---------------------------------------------------------------------------
if(DMQ_SERIALIZE STREQUAL "DMQ_SERIALIZE_RAPIDJSON")
    set_and_check(RAPIDJSON_INCLUDE_DIR "${DMQ_DEPS_DIR}/rapidjson/include")

    # Globally silence C++17 std::iterator warnings on RapidJSON library
    if(MSVC)
        dmq_compile_definitions(_SILENCE_CXX17_ITERATOR_BASE_CLASS_DEPRECATION_WARNING)
    endif()

    # RapidJSON v1.1.0 assigns a const member in GenericStringRef::operator=
    # (document.h), which GCC 14+ rejects even uninstantiated (-Wtemplate-body)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 14)
        list(APPEND DMQ_COMPILE_OPTIONS "-Wno-template-body")
        if(NOT DMQ_NO_GLOBAL_DEFINITIONS)
            add_compile_options("-Wno-template-body")
        endif()
    endif()
endif()

# ---------------------------------------------------------------------------
# FreeRTOS
# ---------------------------------------------------------------------------
if(DMQ_THREAD STREQUAL "DMQ_THREAD_FREERTOS")
    set_and_check(FREERTOS_ROOT_DIR "${DMQ_DEPS_DIR}/FreeRTOS")
    
    file(GLOB FREERTOS_SOURCES 
        "${FREERTOS_ROOT_DIR}/*.c"
        "${FREERTOS_ROOT_DIR}/include/*.h"
    )
    
    # A cross-compiled hardware target selects its own port (e.g.
    # set(FREERTOS_PORT_DIR "GCC/ARM_CM4F")) before including DelegateMQ.cmake;
    # otherwise the host simulator port is chosen.
    if(DEFINED FREERTOS_PORT_DIR)
        # Caller-selected port
    elseif(WIN32)
        set(FREERTOS_PORT_DIR "MSVC-MingW")
    elseif(APPLE)
        set(FREERTOS_PORT_DIR "ThirdParty/GCC/Posix")
    elseif(UNIX)
        set(FREERTOS_PORT_DIR "ThirdParty/GCC/Posix")
    else()
        message(FATAL_ERROR "DelegateMQ: Unsupported OS for FreeRTOS simulation. "
                            "For a hardware target, set FREERTOS_PORT_DIR (e.g. GCC/ARM_CM4F).")
    endif()

    # FREERTOS_HEAP "none": no heap_x.c, for configSUPPORT_DYNAMIC_ALLOCATION 0
    if(NOT DEFINED FREERTOS_HEAP)
        set(FREERTOS_HEAP "heap_5")
    endif()

    list(APPEND FREERTOS_SOURCES
        "${FREERTOS_ROOT_DIR}/portable/${FREERTOS_PORT_DIR}/port.c"
    )
    if(NOT FREERTOS_HEAP STREQUAL "none")
        list(APPEND FREERTOS_SOURCES "${FREERTOS_ROOT_DIR}/portable/MemMang/${FREERTOS_HEAP}.c")
    endif()

    if(UNIX AND NOT APPLE AND FREERTOS_PORT_DIR STREQUAL "ThirdParty/GCC/Posix")
        file(GLOB POSIX_UTILS "${FREERTOS_ROOT_DIR}/portable/${FREERTOS_PORT_DIR}/utils/*.c")
        list(APPEND FREERTOS_SOURCES ${POSIX_UTILS})
        set(FREERTOS_LIBRARIES pthread rt)
    endif()
endif()

# ---------------------------------------------------------------------------
# ThreadX
# ---------------------------------------------------------------------------
if(DMQ_THREAD STREQUAL "DMQ_THREAD_THREADX")
    set_and_check(THREADX_ROOT_DIR "${DMQ_DEPS_DIR}/threadx")

    # ThreadX ships its own top-level CMakeLists.txt, which builds a real
    # "azrtos::threadx" target from THREADX_ARCH / THREADX_TOOLCHAIN. We link
    # against that instead of hand-globbing sources (unlike the FreeRTOS case
    # above, which has no such CMake integration).
    #
    # Deliberately NOT using ThreadX's own cmake/linux.cmake toolchain file:
    # it forces -fno-exceptions -fno-rtti build-wide, which would fight the
    # desktop exception-based error path (DelegateOpt.h auto-switches to
    # DMQ_ASSERTS only when the compiler itself lacks exception support).
    if(UNIX AND NOT APPLE)
        if(NOT DEFINED THREADX_ARCH)
            set(THREADX_ARCH "linux")
        endif()
        if(NOT DEFINED THREADX_TOOLCHAIN)
            set(THREADX_TOOLCHAIN "gnu")
        endif()

        # Guard against add_subdirectory() being reached more than once in the
        # same top-level CMake project -- e.g. two executables (Cellutron's
        # controller and safety nodes) each including DelegateMQ.cmake with
        # DMQ_THREAD_THREADX. The "threadx" target, once created, is visible
        # project-wide, so every caller after the first just reuses it; without
        # this guard the second add_subdirectory() call fails outright (CMake
        # refuses to bind the same source directory to a second binary
        # directory, and a plain unique-binary-dir fix would still collide on
        # the "threadx" target name itself).
        if(NOT TARGET threadx)
            add_subdirectory("${THREADX_ROOT_DIR}" "${CMAKE_BINARY_DIR}/threadx_build")
        endif()

        # ThreadX's own ports/linux/gnu/CMakeLists.txt unconditionally adds
        # -DTX_LINUX_DEBUG_ENABLE as a PUBLIC compile definition on the
        # "threadx" target. That macro wraps every TX_DISABLE/TX_RESTORE
        # kernel-wide (see tx_port.h) in a call to _tx_linux_debug_entry_insert(),
        # which serializes through one global mutex (_tx_linux_mutex) -- a real
        # risk under genuine multi-thread contention. Stripped here rather
        # than patching the vendored ThreadX source, so 01_fetch_repos.py can
        # still pull a clean, unmodified ThreadX tree.
        #
        # Not a fix for the os/threadx two-worker-thread deadlock (see
        # TestOptions() in example/sample-projects/os/threadx/main_delegate.cpp) --
        # that hang reproduces identically with this macro stripped, still
        # blocked on _tx_linux_mutex via plain _tx_thread_interrupt_control().
        # ThreadX's CMakeLists.txt passes both defines as one combined string
        # ("-D_GNU_SOURCE -DTX_LINUX_DEBUG_ENABLE"), not as separate list
        # items, so a targeted list(REMOVE_ITEM) on COMPILE_DEFINITIONS can't
        # match it. -U processes in command-line order after -D, so append it
        # as a compile option instead of trying to edit the define out.
        if(TARGET threadx)
            target_compile_options(threadx PUBLIC "-UTX_LINUX_DEBUG_ENABLE")
        endif()

        # The Linux/GNU port implements ThreadX scheduling on top of POSIX
        # threads (pthread_create per tx_thread_create, signals for suspend).
        find_package(Threads REQUIRED)
        set(THREADX_LIBRARIES azrtos::threadx Threads::Threads)
    else()
        message(WARNING "DelegateMQ: No ThreadX simulation port configured for this host platform.")
    endif()
endif()

# ---------------------------------------------------------------------------
# Zephyr
# ---------------------------------------------------------------------------
if(DMQ_THREAD STREQUAL "DMQ_THREAD_ZEPHYR")
    # Zephyr is a build system, not just a library.
    # We typically do NOT manually glob source files here.
    # The application's main CMakeLists.txt must call `find_package(Zephyr)`
    # (before including DelegateMQ.cmake), which sets up the include paths
    # and kernel linking automatically -- unlike ThreadX/FreeRTOS, Zephyr
    # isn't vendored as a plain sibling directory; its location is a west
    # workspace found via the ZEPHYR_BASE environment variable that
    # find_package(Zephyr) itself sets. Sanity-check against that instead
    # of assuming a "${DMQ_DEPS_DIR}/zephyr" clone that doesn't apply here.
    if(NOT DEFINED ENV{ZEPHYR_BASE})
        message(WARNING "DelegateMQ: DMQ_THREAD_ZEPHYR is set, but ZEPHYR_BASE "
                         "is not defined -- ensure find_package(Zephyr) ran "
                         "before including DelegateMQ.cmake.")
    endif()

    # Do NOT glob sources. Zephyr builds itself.
endif()

# ---------------------------------------------------------------------------
# CMSIS-RTOS2
# ---------------------------------------------------------------------------
if(DMQ_THREAD STREQUAL "DMQ_THREAD_CMSIS_RTOS2")
    # CMSIS is usually provided by the IDE (Keil/IAR) or a silicon vendor pack (STM32Cube).
    # We do NOT glob sources here by default.
    # Users must ensure the 'cmsis_os2.h' path is in their include path.
endif()

# ---------------------------------------------------------------------------
# NuttX
# ---------------------------------------------------------------------------
if(DMQ_THREAD STREQUAL "DMQ_THREAD_NUTTX")
    # Like Zephyr, NuttX is a build system, not just a library -- an
    # application is normally built as a NuttX "app" from inside a NuttX
    # source tree (nuttx + apps repos), using NuttX's own Make-based
    # (or, on recent versions, CMake-based) build, which already supplies
    # the cross-toolchain and POSIX-compatible include paths (pthread.h,
    # mqueue.h, semaphore.h, nuttx/irq.h, etc.) that this port's headers
    # need. DelegateMQ.cmake does not vendor or fetch NuttX itself; the
    # including project's build must already be running under a NuttX
    # toolchain (or the `sim` simulation target) before this file is hit.
    #
    # Do NOT glob NuttX kernel sources here -- only DelegateMQ's own
    # port/os/nuttx/*.cpp adapter files, already collected via
    # Port.cmake's THREAD_SOURCES glob.
endif()

# ---------------------------------------------------------------------------
# Qt Framework
# ---------------------------------------------------------------------------
if(DMQ_THREAD STREQUAL "DMQ_THREAD_QT")
    # DMQ_THREAD_QT and the port/os/qt sources come from Port.cmake.

    # Find the Qt packages (Core is usually sufficient for QThread)
    find_package(Qt6 COMPONENTS Core REQUIRED)
    # Or Qt5: find_package(Qt5 COMPONENTS Core REQUIRED)

    # Important: Enable CMAKE_AUTOMOC for the Qt Meta-Object system 
    # (needed for signals/slots in Thread.h)
    set(CMAKE_AUTOMOC ON)
    
    # Link Qt6::Core to your target (dmq_add_library() targets link it already):
    # target_link_libraries(YourApp PRIVATE Qt6::Core)
endif()

# ---------------------------------------------------------------------------
# spdlog
# ---------------------------------------------------------------------------
if (DMQ_LOG STREQUAL "ON")
    set_and_check(SPDLOG_INCLUDE_DIR "${DMQ_DEPS_DIR}/spdlog/include")
endif()

# ---------------------------------------------------------------------------
# Usage requirements for dmq_add_library(): third-party headers the selected
# ports include, and libraries resolvable here. Transports whose library is
# located by the application (NNG, MQTT, libserialport) are linked by the
# application itself; their include directories are still carried.
# ---------------------------------------------------------------------------
# Each entry is gated on its own option, not on whether the variable is set:
# an earlier include in this scope may have left another port's paths behind.
set(DMQ_EXTERNAL_INCLUDE_DIRS "")
if(DMQ_TRANSPORT STREQUAL "DMQ_TRANSPORT_ZEROMQ")
    list(APPEND DMQ_EXTERNAL_INCLUDE_DIRS ${ZeroMQ_INCLUDE_DIR})
elseif(DMQ_TRANSPORT STREQUAL "DMQ_TRANSPORT_NNG")
    list(APPEND DMQ_EXTERNAL_INCLUDE_DIRS ${NNG_INCLUDE_DIR})
elseif(DMQ_TRANSPORT STREQUAL "DMQ_TRANSPORT_MQTT")
    list(APPEND DMQ_EXTERNAL_INCLUDE_DIRS ${MQTT_INCLUDE_DIR})
elseif(DMQ_TRANSPORT STREQUAL "DMQ_TRANSPORT_SERIAL_PORT")
    list(APPEND DMQ_EXTERNAL_INCLUDE_DIRS ${SERIALPORT_INCLUDE_DIR})
elseif(DMQ_TRANSPORT STREQUAL "DMQ_TRANSPORT_ARM_LWIP_UDP" OR
   DMQ_TRANSPORT STREQUAL "DMQ_TRANSPORT_ARM_LWIP_NETCONN_UDP" OR
   DMQ_TRANSPORT STREQUAL "DMQ_TRANSPORT_ARM_LWIP_TCP")
    list(APPEND DMQ_EXTERNAL_INCLUDE_DIRS ${LWIP_INCLUDE_DIRS})
elseif(DMQ_TRANSPORT STREQUAL "DMQ_TRANSPORT_THREADX_UDP" OR DMQ_TRANSPORT STREQUAL "DMQ_TRANSPORT_THREADX_TCP")
    list(APPEND DMQ_EXTERNAL_INCLUDE_DIRS ${NETX_INCLUDE_DIR})
endif()
if(DMQ_SERIALIZE STREQUAL "DMQ_SERIALIZE_MSGPACK")
    list(APPEND DMQ_EXTERNAL_INCLUDE_DIRS ${MSGPACK_INCLUDE_DIR})
elseif(DMQ_SERIALIZE STREQUAL "DMQ_SERIALIZE_CEREAL")
    list(APPEND DMQ_EXTERNAL_INCLUDE_DIRS ${CEREAL_INCLUDE_DIR})
elseif(DMQ_SERIALIZE STREQUAL "DMQ_SERIALIZE_BITSERY")
    list(APPEND DMQ_EXTERNAL_INCLUDE_DIRS ${BITSERY_INCLUDE_DIR})
elseif(DMQ_SERIALIZE STREQUAL "DMQ_SERIALIZE_RAPIDJSON")
    list(APPEND DMQ_EXTERNAL_INCLUDE_DIRS ${RAPIDJSON_INCLUDE_DIR})
endif()
if(DMQ_LOG STREQUAL "ON")
    list(APPEND DMQ_EXTERNAL_INCLUDE_DIRS ${SPDLOG_INCLUDE_DIR})
endif()
# FreeRTOS kernel headers only. The kernel sources (FREERTOS_SOURCES) build
# against the application's FreeRTOSConfig.h and stay in the application.
if(DMQ_THREAD STREQUAL "DMQ_THREAD_FREERTOS")
    list(APPEND DMQ_EXTERNAL_INCLUDE_DIRS
        "${FREERTOS_ROOT_DIR}/include"
        "${FREERTOS_ROOT_DIR}/portable/${FREERTOS_PORT_DIR}")
endif()

set(DMQ_LINK_LIBRARIES "")
if(DMQ_TRANSPORT STREQUAL "DMQ_TRANSPORT_ZEROMQ" AND TARGET libzmq)
    list(APPEND DMQ_LINK_LIBRARIES libzmq)
endif()
if(DMQ_THREAD STREQUAL "DMQ_THREAD_FREERTOS")
    list(APPEND DMQ_LINK_LIBRARIES ${FREERTOS_LIBRARIES})
elseif(DMQ_THREAD STREQUAL "DMQ_THREAD_THREADX")
    list(APPEND DMQ_LINK_LIBRARIES ${THREADX_LIBRARIES})
elseif(DMQ_THREAD STREQUAL "DMQ_THREAD_QT" AND TARGET Qt6::Core)
    list(APPEND DMQ_LINK_LIBRARIES Qt6::Core)
elseif(UNIX AND (DMQ_THREAD STREQUAL "DMQ_THREAD_STDLIB" OR DMQ_THREAD STREQUAL "DMQ_THREAD_POSIX"))
    find_package(Threads REQUIRED)
    list(APPEND DMQ_LINK_LIBRARIES Threads::Threads)
endif()
