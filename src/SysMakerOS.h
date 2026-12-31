#pragma once

// SysMaker OS for Arduino-ESP32 (core 4.x, on ESP-IDF 6.1):
//
//   #include <SysMakerOS.h>
//
//   void setup() {
//       static sysmaker::Device device;
//       device.name = "My lamp";
//       sysmaker::on_command("light", [](const sysmaker::Command &c) { ...; return true; });
//       sysmaker::start(device);
//   }
//   void loop() { delay(1000); }   // the OS runs on its own tasks
//
// The same API as on ESP-IDF (sysmaker/os.h). What differs on Arduino is in
// docs/arduino.md: the settings menuconfig would give are Device::options,
// the log goes through the core's console, Bluetooth needs NimBLE (not the
// classic ESP32's Bluedroid), and crash reports have no time.

#include "sysmaker/sysmaker.h"
