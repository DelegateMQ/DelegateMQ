#ifndef PUMPTRON_WIFI_H
#define PUMPTRON_WIFI_H

/// @file Wifi.h
/// @brief Wi-Fi station bring-up for the ESP32-S3 controller (ESP-IDF).

#include <cstdint>

namespace pumptron::esp32s3 {

enum class WifiResult {
    CONNECTED,          ///< Joined, with an IPv4 address
    NOT_CONFIGURED,     ///< No SSID set in menuconfig
    TIMEOUT,            ///< No address within the timeout (still trying)
};

/// Join the network from menuconfig (CONFIG_APP_WIFI_SSID/PASSWORD) and wait
/// for an IPv4 address. Reconnects on its own after a disconnect.
WifiResult StartWifi(uint32_t timeoutMs);

/// The station's IPv4 address as text ("0.0.0.0" before StartWifi() succeeds).
/// The text is in a buffer of this function's, rewritten on every call: call it
/// from one task (app_main), and copy the text before the next call.
const char* WifiAddress();

} // namespace pumptron::esp32s3

#endif // PUMPTRON_WIFI_H
