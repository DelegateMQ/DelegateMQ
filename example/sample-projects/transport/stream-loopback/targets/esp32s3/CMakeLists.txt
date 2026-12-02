cmake_minimum_required(VERSION 3.16)

if(NOT DEFINED ENV{IDF_PATH})
    message(FATAL_ERROR "targets/esp32s3 is an ESP-IDF project: build with 'pio run' or source ESP-IDF export.sh first.")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(stream_loopback_esp32s3)
