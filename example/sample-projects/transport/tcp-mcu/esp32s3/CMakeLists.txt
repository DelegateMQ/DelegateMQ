# transport/tcp-mcu, board side: ArmLwipTcpTransport on an ESP32-S3-DevKitC-1
# over Wi-Fi. An ESP-IDF project: PlatformIO builds it (platformio.ini), and
# so does idf.py:
#
#   . $IDF_PATH/export.sh
#   idf.py set-target esp32s3      (once)
#   idf.py menuconfig              (Wi-Fi SSID and password)
#   idf.py build flash monitor

cmake_minimum_required(VERSION 3.16)

if(NOT DEFINED ENV{IDF_PATH})
    message(FATAL_ERROR "tcp-mcu/esp32s3 is an ESP-IDF project: build it with PlatformIO, or run ESP-IDF's export.sh first (IDF_PATH isn't set).")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(tcp_mcu_esp32s3)
