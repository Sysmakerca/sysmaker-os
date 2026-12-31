# Porting SysMaker OS

A port is the code between the portable core (`src/core/`) and one SDK. It
implements the interfaces in `src/sysmaker/port.h` and defines
`sysmaker::port::platform()`, which hands them to the core. The core never
includes an SDK header, so a port needs no change in it.

Look at the host port (`ports/host/`) first: it is the smallest complete one,
about 1,500 lines, with threads for tasks and a JSON file for storage. The
ESP-IDF port (`src/port_esp/`) is the reference for a microcontroller.

## What to implement

`Platform` (end of `port.h`) has one pointer per part. Required parts the
core can't run without; optional ones may be `nullptr`, and the core says so
on the status page and in the log.

| Part | Required | What the core uses it for |
| --- | --- | --- |
| `System` | yes | tasks, the clock, sleeping, restarts, memory figures, the running firmware's version, the chip's MAC and name, default `Options` |
| `Log` | yes | printing log lines; a sink for the portal's debug log; per-tag levels |
| `Storage` | yes | typed key-value storage in namespaces (NVS-like), and the factory data (read; written by serial provisioning) |
| `Mqtt` | to reach the portal | MQTT 3.1.1 with a client certificate: connect, last will, QoS 0 and 1, retained, an outbox while offline |
| `Crypto` | for claims and provisioning | SHA-256, ECDSA P-256 signatures, a new key and its certificate request, checking a certificate against a key |
| `Wifi` | no (`nullptr`: a board on a network already, like the host) | the station, setup mode's access point, scans, SNTP, mDNS, the captive DNS |
| `Http` | no (no status page or setup page) | a small HTTP server; the core registers its handlers |
| `Ota` | no (`cmd/firmware` is reported failed) | download into the other slot, check the SHA-256, switch, confirm after boot, roll back |
| `Crash` | no (no crash reports) | the last crash's summary, erased once the portal has it |
| `Ble` | no (no Bluetooth) | a GATT peripheral: one service, encrypted characteristics, bonding, advertising |
| `Serial` | no (no serial provisioning) | one text line at a time in and out |
| `port::hardware::*` | no (`available()` false: the hardware layer returns false or -1) | pins, PWM, ADC, I2C, LED strips |

Every method's contract is in its comment in `port.h`. The ones that matter
most:

- **Tasks.** `System::start_task` must give each task its own stack of at
  least the size asked for (the sizes are in `architecture.md`). Handlers run
  on the task that delivers them; nothing in the core assumes one core or
  many.
- **Signals.** `System::make_signal()` returns a binary semaphore-like object:
  `notify()` from any task, `wait(ms)` returns whether it was notified.
- **The log.** Lines from the MQTT client's task must never reach the debug
  log sink (`Log::ignore_task`): sending them would need that task.
- **MQTT events.** Call `MqttEvents::on_client_task` once from the client's
  own task before anything else, deliver only whole messages to
  `on_message`, and call `on_published(id)` when the broker acknowledges a
  QoS 1 message (the restart waits for it). `MqttConfig`'s `ca_pem`,
  `certificate_pem` and `key_pem` are pointers to zero-terminated text that
  lasts as long as the board runs: keep the pointers, not copies (on a chip
  a copy is RAM lost for good).
- **Read-only data.** `System::is_read_only(p)` (optional) says whether `p` is
  in the firmware's flash; the core then keeps a pointer to the device's
  manifest instead of a copy in RAM. The default, false, is always safe.
- **Storage.** Namespaces and keys are at most 15 characters; a missing key
  returns false and leaves the output alone. Values written with one type are
  read with the same type.
- **Factory data.** `read_factory` tells "no factory partition", "blank" and
  "can't read" apart from "read": the status page says which.
- **Restart.** `System::restart()` never returns.

The hardware layer is free functions rather than an interface so the linker
drops the drivers a firmware doesn't use: define all of them in one file
(`esp_hardware.cpp`, `arduino_hardware.cpp`, `host_hardware.cpp`), returning
false or -1 for what the board can't do.

## Building

Compile `src/core/*.cpp` and the port's files with C++17, with `src/` on the
include path, `SYSMAKER_OS_VERSION` defined as the `VERSION` file's text, and
cJSON 1.7 available as `"cJSON.h"` (the host port compiles
`ports/host/third_party/cjson`; ESP-IDF and Arduino have it). The ESP-IDF
component (`components/sysmaker_os/CMakeLists.txt`) and the host's
`ports/host/CMakeLists.txt` are short examples.

## Checking a port

1. Run the host tests (`ports/host/run_tests.sh`): they pin down the core's
   behaviour; a port shouldn't need to change them.
2. Start a device on the new port against a test broker with a test CA
   (`tools/serial_provision.py PORT test ...` signs with a CA of your own),
   and compare what it sends with a board on ESP-IDF: the manifest, `online`
   (the same keys), the state, telemetry, a command, a restart
   (`offline.restart`, then the will doesn't fire).
3. Pull the network: events wait in the outbox and arrive after reconnecting.
4. If it has Bluetooth: pair from the SysMaker app, read the state, send a
   command, forget the phone.

## Ports to come

Pico W (lwIP, mbedTLS, BTstack) and Zephyr (its MQTT, settings and Bluetooth
subsystems) fit this shape: their SDKs have each part. Neither is started.
