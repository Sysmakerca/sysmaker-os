#pragma once

// The ESP-IDF port: SysMaker OS's port interfaces (sysmaker/port.h) on
// ESP-IDF 6.1, for the ESP32-S3, ESP32, ESP32-C3 and ESP32-C6. Arduino-ESP32
// 4.x (built on the same ESP-IDF) uses it too, with SYSMAKER_ARDUINO set
// (src/port_arduino): there the hardware layer and the log are Arduino's.
//
// Each part is one file; esp_platform.cpp puts them together.

#if defined(ESP_PLATFORM)

#include "sysmaker/port.h"

#if defined(ARDUINO) && !defined(SYSMAKER_ARDUINO)
#define SYSMAKER_ARDUINO 1
#endif

namespace sysmaker::esp {

port::System *system();
port::Log *log();
port::Storage *storage();
port::Wifi *wifi();
port::Mqtt *mqtt();
port::Http *http();
port::Ota *ota();
port::Crypto *crypto();
port::Crash *crash();
port::Ble *ble();      // nullptr without Bluetooth (NimBLE) in the build
port::Serial *serial();

// What esp_log's lines look like, cut into level, tag and message: for the
// log hook (and the Arduino port's).
bool parse_log_line(char *text, LogLevel &level, char *&tag, char *&message);

}  // namespace sysmaker::esp

#endif
