# Function to copy .dll files from vcpkg bin directory to the build output directory
function(copy_files _src_files _dest_dir)
    # Copy each DLL file to the build output directory
    foreach(FILE ${_src_files})
        add_custom_command(TARGET ${DELEGATE_APP} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${FILE}      # Copy files
            ${_dest_dir}  # Destination directory
            COMMENT "Copying ${FILE} to build output"
        )
    endforeach()
endfunction()

# Record DelegateMQ compile definitions in DMQ_COMPILE_DEFINITIONS (used by
# dmq_add_library) and, unless DMQ_NO_GLOBAL_DEFINITIONS is set, also apply
# them directory-wide the way add_compile_definitions() always has.
macro(dmq_compile_definitions)
    list(APPEND DMQ_COMPILE_DEFINITIONS ${ARGN})
    if(NOT DMQ_NO_GLOBAL_DEFINITIONS)
        add_compile_definitions(${ARGN})
    endif()
endmacro()

# dmq_enable_libstdcxx_atomics()
#
# Probes the active C++ toolchain and, when its libstdc++ is built with
# gthr-single (_GLIBCXX_GCC_GTHR_SINGLE_H -- e.g. arm-none-eabi-g++ or
# arm-zephyr-eabi-g++), applies -D__GTHREADS=1 and DelegateMQ's
# <sys/single_threaded.h> shim to every C++ translation unit in the current
# directory and its subdirectories (or via Zephyr's global hooks when building
# under Zephyr). Does nothing on toolchains whose libstdc++ already has
# threading enabled (Linux/glibc, ESP-IDF) or non-libstdc++ toolchains (MSVC,
# libc++), so it can be called unconditionally without shadowing host headers.
#
# Required for multi-threaded RTOS builds using gthr-single libstdc++ (GCC >= 11,
# Cortex-M3/M4/M7/M33). Must be directory/project-wide (not target PRIVATE) so
# every C++ file in the image -- both DelegateMQ and application code -- uses
# atomic std::shared_ptr counts.
#
# IMPORTANT: Outside Zephyr, include_directories() and add_compile_options()
# only affect targets created AFTER this call in the current directory and its
# subdirectories. Call dmq_enable_libstdcxx_atomics() right after including
# DelegateMQ.cmake, BEFORE any add_executable(), add_library(), or
# add_subdirectory() that compiles C++ sources.
function(dmq_enable_libstdcxx_atomics)
    include(CheckCXXSourceCompiles)
    set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
    check_cxx_source_compiles("
        #include <memory>
        #if !defined(__GLIBCXX__) || !defined(_GLIBCXX_GCC_GTHR_SINGLE_H)
        #error \"libstdc++ is not built with gthr-single\"
        #endif
        int main() { return 0; }
    " DMQ_LIBSTDCXX_GTHR_SINGLE)

    if(NOT DMQ_LIBSTDCXX_GTHR_SINGLE)
        return()
    endif()

    set(_shim_dir "${DMQ_ROOT_DIR}/port/os/common/libstdcxx")
    if(COMMAND zephyr_compile_options)
        zephyr_include_directories("${_shim_dir}")
        zephyr_compile_options($<$<COMPILE_LANGUAGE:CXX>:-D__GTHREADS=1>)
    else()
        include_directories(BEFORE "${_shim_dir}")
        add_compile_options($<$<COMPILE_LANGUAGE:CXX>:-D__GTHREADS=1>)
    endif()
endfunction()

# dmq_check_atomic_shared_ptr(<target>)
#
# Adds a POST_BUILD whole-image check using nm -C that fails the build if the
# linked ELF contains any non-atomic std::shared_ptr (_Lock_policy)0) symbols
# (which happens if any C++ translation unit in the image was compiled without
# -D__GTHREADS=1). No-op when the active toolchain is not gthr-single.
function(dmq_check_atomic_shared_ptr _target)
    if(NOT DMQ_LIBSTDCXX_GTHR_SINGLE)
        return()
    endif()
    set(_nm "${CMAKE_NM}")
    if(NOT _nm OR NOT EXISTS "${_nm}")
        string(REGEX REPLACE "(g\\+\\+|c\\+\\+)(\\.exe)?$" "nm\\2" _nm "${CMAKE_CXX_COMPILER}")
    endif()
    if(EXISTS "${_nm}")
        add_custom_command(TARGET ${_target} POST_BUILD
            COMMAND "${CMAKE_COMMAND}"
                "-DNM=${_nm}"
                "-DELF=$<TARGET_FILE:${_target}>"
                -P "${DMQ_ROOT_DIR}/port/os/common/libstdcxx/check_atomic_elf.cmake"
            COMMENT "Checking ${_target} for non-atomic std::shared_ptr (_Lock_policy)0)"
        )
    endif()
endfunction()

# dmq_add_library(<name>)
#
# Creates a static library target from the port/extras sources selected by the
# current DMQ_* options. Compile definitions, include directories (DelegateMQ,
# DMQ_USER_CONFIG_DIR if set, and enabled third-party headers as SYSTEM) and
# link dependencies are PUBLIC, so a consumer only needs
# target_link_libraries(app PRIVATE <name>).
#
# Call in the same directory, after including DelegateMQ.cmake. Each call
# captures that include's options, so a build tree with several configurations
# (e.g. a FreeRTOS controller and a stdlib GUI) creates one target per config.
#
# RTOS ports (FreeRTOS, ThreadX, Zephyr, NuttX, CMSIS-RTOS2) compile against the
# application's own RTOS config headers; add those to the target, e.g.
#   target_include_directories(<name> PUBLIC path/to/FreeRTOSConfig_dir)
function(dmq_add_library _name)
    add_library(${_name} STATIC ${DMQ_PORT_SOURCES} ${DMQ_LIB_SOURCES})
    target_compile_features(${_name} PUBLIC cxx_std_17)
    target_compile_definitions(${_name} PUBLIC ${DMQ_COMPILE_DEFINITIONS})
    target_compile_options(${_name} PUBLIC ${DMQ_COMPILE_OPTIONS})
    target_include_directories(${_name} PUBLIC ${DMQ_INCLUDE_DIR} ${DMQ_USER_CONFIG_DIR})
    # SYSTEM: keep third-party header warnings out of DMQ_STRICT and the app's own warning level
    target_include_directories(${_name} SYSTEM PUBLIC ${DMQ_EXTERNAL_INCLUDE_DIRS})
    target_link_libraries(${_name} PUBLIC ${DMQ_LINK_LIBRARIES})

    source_group("DelegateMQ/Delegate Files" FILES ${DMQ_LIB_SOURCES})
    source_group("DelegateMQ/Port Files" FILES ${DMQ_PORT_ONLY_SOURCES})
    source_group("DelegateMQ/Extras Files" FILES ${DMQ_EXTRAS_SOURCES})
endfunction()
