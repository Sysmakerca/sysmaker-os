# Changelog

## Not released yet

- The repository moved to https://github.com/Sysmakerca/sysmaker-os and is
  public (the old address redirects). Docs and the library files point there.

## 2.0.0 (2026-12-31)

A portable OS: the same behaviour, and the same messages on the wire, on more
boards and toolchains.

- **A portable core** in plain C++17 (`src/core/`), with small ports:
  ESP-IDF 6.1 (ESP32-S3, and now ESP32, ESP32-C3 and ESP32-C6, each with its
  own `sdkconfig.defaults.<chip>`), Arduino-ESP32 4.x (the `SysMakerOS`
  library), PlatformIO (`library.json`, Arduino and ESP-IDF), and the host
  (Linux, macOS).
- **A new public API** without ESP-IDF, FreeRTOS or cJSON types
  (`sysmaker/sysmaker.h`): `Device` and `start()`, `on_command`,
  `on_identify`, `state::set`, `events::raise`, `telemetry::add`, `log::*`,
  `timer::*`, a public `restart(reason)`, `sysmaker::Json`,
  `sysmaker::Settings` (values kept over restarts), and a hardware layer
  (`hw::gpio`, `Pwm`, `adc`, `I2c`, `LedStrip`, `Button`). 1.x's
  `sysmaker/app.h`, `events.h` and `debug_log.h` still work on ESP-IDF.
- **Serial provisioning**: a board without credentials makes its own key and
  takes its identity over USB serial (`serial-provisioning.md`,
  `tools/serial_provision.py`). On by default on ESP-IDF
  (`CONFIG_SYSMAKER_SERIAL_PROVISIONING`).
- **Manifest format 2** (`"manifest": 2`) is accepted next to format 1;
  `manifest.py` checks its keys and the OS's reserved names, drops `"$schema"`,
  and writes a C++ header (`--header`) for Arduino, PlatformIO and the host.
- **Partition tables** for 8 MB and 16 MB flash (`partitions/`), the same
  layout as 4 MB with larger app slots.
- **The host port**: unit tests (`ports/host/run_tests.sh`, also with
  sanitizers), a simulator (`sysmaker-sim`), and a CI workflow
  (`.github/workflows/ci.yml`: the tests and every chip's build).
- **Docs**: architecture, API, porting guide, Arduino, simulator, serial
  provisioning, a Doxygen reference; Apache-2.0 licence.
- Fixes: a settings namespace over 15 characters is refused (it used to be
  cut short, so two long names shared one); the status page leaves out the
  Wi-Fi rows on a port without Wi-Fi.

Boards on 2.0 send `"os":"2.0.0"`; nothing else on the wire changes.

## 1.3.1

Bluetooth: a bonded phone coming back is kept (it was taken for a new
pairing, and forgotten outside the pairing window); reads work after "just
works" pairing (NimBLE's "SC only" mode, now off, refused them).

## 1.3.0

Setting up over Bluetooth (the setup network's API on a GATT
characteristic); with Bluetooth off, a board with no saved network still
offers setup over Bluetooth.

## 1.2.0

The device's manifest on the retained `manifest` topic; commands up to 3584
bytes.

## 1.1.0

Bluetooth (paired phones), the setup network's JSON API, the device's state
on the retained `state` topic.

## 1.0.0

The first release: identity, Wi-Fi and setup mode, the portal over MQTT,
firmware updates, crash reports, the status page.
