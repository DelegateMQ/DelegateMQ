# hang_tests (#11): the waits the library can't abandon fault after
# DMQ_HANG_TIMEOUT_MS without progress, naming the wait. A separate executable
# with a 1 s limit, so delegate_app keeps the 30 s default and these cases are
# quick. Run each on its own: hang_tests, hang_tests_off (exit 0 if every case passes).
add_executable(hang_tests HangTests.cpp ${DMQ_LIB_SOURCES} ${DMQ_PORT_SOURCES})
target_compile_definitions(hang_tests PRIVATE DMQ_HANG_TIMEOUT_MS=1000)
# The same cases with the limit off (0): the ones that end must not fault
add_executable(hang_tests_off HangTests.cpp ${DMQ_LIB_SOURCES} ${DMQ_PORT_SOURCES})
target_compile_definitions(hang_tests_off PRIVATE DMQ_HANG_TIMEOUT_MS=0)
# shm_open/sem_open (the shared-memory transports) are in librt before glibc 2.34
if (UNIX AND NOT APPLE)
    find_library(HANG_RT_LIB rt)
    if (HANG_RT_LIB)
        target_link_libraries(hang_tests PRIVATE ${HANG_RT_LIB})
        target_link_libraries(hang_tests_off PRIVATE ${HANG_RT_LIB})
    endif()
endif()
