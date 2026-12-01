# ESP32-S3-DevKitC-1 (N8R8) Comms + SMP + ISR Stress Test Firmware.
# Standalone ESP-IDF project (built via PlatformIO or idf.py).

cmake_minimum_required(VERSION 3.16)

if(NOT DEFINED ENV{IDF_PATH})
    message(FATAL_ERROR "ESP32-S3 stress firmware is an ESP-IDF project: build with PlatformIO (pio run) or run ESP-IDF's export.sh first.")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(esp32s3_stress_fw)
