# SysMaker OS on Arduino-ESP32

The `SysMakerOS` library is the OS for Arduino-ESP32 core 4.x (built on
ESP-IDF 6.1.1, the same as the OS's ESP-IDF port), on the ESP32-S3, ESP32,
ESP32-C3 and ESP32-C6. A sketch uses the same API as ESP-IDF
(`api.md`), through `#include <SysMakerOS.h>`; `examples/Lamp` is one.

```
arduino-cli compile --fqbn esp32:esp32:esp32s3:PartitionScheme=custom --library sysmaker-os examples/Lamp
```

## Setting it up

- **Install.** Arduino IDE: download the repository as a ZIP
  (https://github.com/Sysmakerca/sysmaker-os, Code > Download ZIP, or a
  release's tag), then Sketch > Include Library > Add .ZIP Library.
  arduino-cli: `arduino-cli lib install --git-url https://github.com/Sysmakerca/sysmaker-os.git#v2.0.0`
  (it needs `arduino-cli config set library.enable_unsafe_install true` once).
  PlatformIO: `lib_deps = https://github.com/Sysmakerca/sysmaker-os.git#v2.0.0`.
- **Partitions.** Tools > Partition Scheme > **Custom**, with the OS's table as
  `partitions.csv` in the sketch's folder (`examples/Lamp/partitions.csv` is
  `partitions/4MB.csv`; use `8MB.csv` or `16MB.csv` for larger flash). The OS
  needs two equal app slots for firmware updates, `fctry` for the factory data
  and `coredump` for crash reports. With "Custom", Arduino checks the sketch's
  size against the whole flash, not the app slot: keep it under 1,966,080
  bytes on 4 MB (the build prints the size).
- **The board's identity.** As on ESP-IDF: `tools/provision.sh`, or serial
  provisioning over the sketch's `Serial` (`serial-provisioning.md`).
- **`loop()`** can stay empty: the OS runs on its own tasks.

## What differs from ESP-IDF

| | ESP-IDF | Arduino-ESP32 |
| --- | --- | --- |
| Options (hostname, setup network, reset button, broker, telemetry interval) | menuconfig, "SysMaker OS" | `Device::options` in the sketch; unset ones take menuconfig's defaults |
| 1.x's API (`sysmaker/app.h`) | yes | no: the 2.0 API only |
| Bluetooth | NimBLE on every chip | NimBLE on S3, C3 and C6; **none on the classic ESP32**, whose Arduino core is built with Bluedroid |
| Advertising | legacy advertising | extended advertising with legacy PDUs (the core's NimBLE is built with `BLE_EXT_ADV`): phones see the same thing |
| Log | `ESP_LOGx`, levels from menuconfig | through `esp_log_write` and the core's console; the core's own IDF lines are capped at errors by its build |
| Crash reports | with the time of the crash | without it (the panic-handler wrap needs a linker flag a library can't set) |
| Serial provisioning | the console's UART and USB-Serial-JTAG; menuconfig can turn it off | `Serial` (UART0, or USB with "USB CDC On Boot"), always on |
| Hardware layer | ESP-IDF drivers (gpio, LEDC, ADC oneshot, I2C master, RMT) | the core's calls (`pinMode`, `ledcAttach`, `analogReadMilliVolts`, `Wire`/`Wire1`, `rmtWrite`), so a sketch can mix them with its own |
| C++ | the OS is C++17; ESP-IDF builds it with its default standard | the core's C++20 (the OS builds as is) |

## Don't

- Don't use Arduino's `WiFi`, `BLEDevice`/`NimBLEDevice` or `ESPmDNS` next to
  the OS: it owns Wi-Fi, Bluetooth and mDNS.
- Don't use `Preferences` on the OS's namespaces (`board_config`, `events`,
  `factory_wifi`, `nimble_bond`); `sysmaker::Settings` refuses them anyway.
- Don't use GPIO 0 (BOOT): it is the OS's reset button (`Device::options.reset_button_gpio`).

## Sizes (examples/Lamp, Arduino-ESP32 4.0.0)

| Chip | Flash | Of a 4 MB app slot |
| --- | --- | --- |
| ESP32-S3 | 1,614,840 | 82% |
| ESP32 | 1,408,900 | 72% (no Bluetooth) |
| ESP32-C3 | 1,764,085 | 90% |
| ESP32-C6 | 1,946,963 | 99%: use 8 MB of flash |

## PlatformIO

`library.json` makes the repository a PlatformIO library for
`framework = arduino` and `framework = espidf`. `examples/pio-arduino` builds
the Lamp sketch for all four chips; `examples/pio-espidf` is an ESP-IDF
project that takes the OS as a library: its `src/idf_component.yml` adds
`espressif/mqtt`, `espressif/cjson` and `espressif/mdns`, and its
`sdkconfig.defaults` is the OS's. As a library the menuconfig options don't
exist (the defaults apply, `Device::options` changes them), serial
provisioning is off, and crash reports have no time; an ESP-IDF project that
wants them takes the OS as a component instead (`components/sysmaker_os` in
`EXTRA_COMPONENT_DIRS`).
