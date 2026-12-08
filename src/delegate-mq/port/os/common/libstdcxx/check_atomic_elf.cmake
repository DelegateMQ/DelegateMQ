# check_atomic_elf.cmake
#
# Whole-image verification for gthr-single libstdc++ RTOS builds.
# Fails the build if any translation unit in the linked ELF was compiled
# without -D__GTHREADS=1 (leaving non-atomic _Lock_policy)0 symbols behind).
#
# Usage:
#   cmake -DNM=/path/to/arm-none-eabi-nm -DELF=/path/to/firmware.elf -P check_atomic_elf.cmake

if(NOT NM OR NOT EXISTS "${NM}")
    message(FATAL_ERROR "check_atomic_elf.cmake: nm executable not found ('${NM}')")
endif()
if(NOT ELF OR NOT EXISTS "${ELF}")
    message(FATAL_ERROR "check_atomic_elf.cmake: ELF file not found ('${ELF}')")
endif()

execute_process(
    COMMAND "${NM}" -C "${ELF}"
    RESULT_VARIABLE _rc
    OUTPUT_VARIABLE _out
    ERROR_VARIABLE _err
)
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "check_atomic_elf.cmake: '${NM} -C ${ELF}' failed (${_rc}): ${_err}")
endif()

string(REGEX MATCHALL "[^\r\n]*_Lock_policy\\)0[^\r\n]*" _bad "${_out}")
if(_bad)
    list(LENGTH _bad _count)
    set(_shown "")
    set(_i 0)
    foreach(_line IN LISTS _bad)
        if(_i LESS 5)
            string(APPEND _shown "  ${_line}\n")
        endif()
        math(EXPR _i "${_i} + 1")
    endforeach()
    message(FATAL_ERROR
        "Found ${_count} non-atomic std::shared_ptr (_Lock_policy)0) symbol(s) in ${ELF}.\n"
        "At least one C++ translation unit was compiled without -D__GTHREADS=1 and the "
        "DelegateMQ <sys/single_threaded.h> shim (ensure dmq_enable_libstdcxx_atomics() is "
        "called before all targets).\n"
        "First matches:\n${_shown}")
endif()
