cmake_minimum_required(VERSION 3.16)

if(NOT DEFINED ENV{IDF_PATH})
    message(FATAL_ERROR "targets/esp32s3 is an ESP-IDF project: build with 'pio run' or run ESP-IDF's export.sh first.")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(can_loopback_esp32s3)
