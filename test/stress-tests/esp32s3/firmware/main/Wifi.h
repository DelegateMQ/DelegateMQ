#ifndef ESP32S3_STRESS_WIFI_H
#define ESP32S3_STRESS_WIFI_H

/// @file Wifi.h
/// @brief Wi-Fi station bring-up for the ESP32-S3 stress firmware (ESP-IDF).

#include <cstdint>

namespace esp32stress {

/// Join the network from menuconfig (CONFIG_APP_WIFI_SSID / PASSWORD) and wait
/// for an IPv4 address. Disables modem power-save (WIFI_PS_NONE) for low-latency UDP.
bool StartWifi(uint32_t timeoutMs);

/// The station's IPv4 address as text ("0.0.0.0" before StartWifi() succeeds).
const char* WifiAddress();

} // namespace esp32stress

#endif // ESP32S3_STRESS_WIFI_H
