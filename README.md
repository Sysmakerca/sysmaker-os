# SysMaker OS

https://github.com/Sysmakerca/sysmaker-os · Apache-2.0 · docs: https://docs.sysmakerca.com

The part of every SysMaker device's firmware that isn't the device:

- **Identity**: device ID, hardware revision, MQTT key and certificate from the
  factory partition (`fctry`), written by `tools/provision.sh`.
- **Wi-Fi**: the saved network, else a factory network, else setup mode (the
  board's own network, its setup page, and a JSON API for the customer's app).
  BOOT held 5 s forgets the network.
- **The SysMaker portal over MQTT** (mutual TLS, only the SysMaker Device CA):
  events, telemetry, debug log, crash reports and the device's state; the
  portal's settings (`cmd/config`) and commands.
- **Bluetooth**: phones paired with the board (a short BOOT press opens
  pairing) control it without an account, through the same commands.
- **Firmware updates** the portal sends (`cmd/firmware`), checked and rolled
  back if the new firmware doesn't come up.
- **The board's status page** at `http://<hostname>.local`.
- **Serial provisioning**: a new board makes its own key and gets its
  certificate over USB serial (`docs/serial-provisioning.md`).
- **A hardware layer and settings** for the device's own code: pins, PWM,
  analog input, I2C, LED strips, buttons, and values kept over restarts.

From 2.0 the OS is a portable core in plain C++17 with small ports: ESP-IDF
6.1 (ESP32-S3, ESP32, ESP32-C3, ESP32-C6), Arduino-ESP32 4.x, PlatformIO, and
the host (Linux or macOS: unit tests and a simulator). A product's code is the
same on all of them (`docs/api.md`); `docs/architecture.md` says how it fits
together and `docs/porting.md` how to add a port.

A device's own firmware (LEDs, sensors, ...) lives in its own repository, with
this one as a git submodule pinned to a release tag. A new SysMaker OS release
reaches a device only when its repository moves the submodule to that tag and
publishes a firmware release; the portal then rolls it out like any other.

## Layout

| Path | What |
| --- | --- |
| `src/sysmaker/` | The public API, what a device uses: `sysmaker.h` (all of it), `os.h`, `settings.h`, `hw.h`, `json.h`; `port.h` is the ports' interfaces |
| `src/core/` | The portable core: topics, commands, state, events, telemetry, the debug log, firmware updates, claims, setup, Bluetooth's protocol, serial provisioning |
| `src/port_esp/` | The ESP-IDF port (also used by Arduino-ESP32) |
| `src/port_arduino/` | What Arduino-ESP32 does differently: the hardware layer and the serial line |
| `src/SysMakerOS.h` | Arduino's include |
| `ports/host/` | The host port, its unit tests (`run_tests.sh`) and the simulator (`simulator/`) |
| `components/sysmaker_os/` | The ESP-IDF component: builds `src/` for ESP-IDF; `include/sysmaker/app.h`, `events.h`, `debug_log.h` are 1.x's API, kept working |
| `components/sysmaker_os/project_include.cmake` | `sysmaker_manifest(file)` for a device's `main/CMakeLists.txt`; `manifest.py` checks and minifies the file (`--header` for Arduino and the host) |
| `partitions.csv`, `partitions/` | 4 MB (also `partitions/4MB.csv`): NVS, two OTA app slots, factory data, core dump; `8MB.csv` and `16MB.csv` for larger flash |
| `sdkconfig.defaults`, `sdkconfig.defaults.<chip>` | The OS baseline (rollback, core dump, MQTT outbox, log levels, Bluetooth, ...), and each chip's own |
| `tools/provision.sh` | Factory programming: an ID from the portal, firmware, factory data, optional factory Wi-Fi |
| `tools/serial_provision.py` | Serial provisioning by hand or with a test CA (`docs/serial-provisioning.md`) |
| `tools/publish_firmware.sh` | Builds a device's firmware, publishes and registers the release, uploads its ELF |
| `examples/blank/` | The smallest ESP-IDF device (on the 1.x API); also the template for a new one |
| `examples/Lamp/` | An Arduino sketch on the 2.0 API; `examples/pio-arduino` and `examples/pio-espidf` build with PlatformIO |
| `library.properties`, `library.json` | The Arduino library and the PlatformIO library (Arduino and ESP-IDF) |
| `docs/` | Architecture, API, porting guide, Arduino, simulator, serial provisioning, changelog, cheatsheet; `Doxyfile` for the API reference |
| `VERSION` | This release, reported by boards as `os` in their online event |

## A device repository

```
my-device/
  sysmaker-os/          this repository, as a submodule at a tag (vX.Y.Z)
  main/                 the device: main.cpp fills a sysmaker::Device and calls sysmaker::start()
  main/manifest.json    what it does, for the portal and the app (below)
  CMakeLists.txt        adds sysmaker-os/components and both sdkconfig.defaults
  sdkconfig.defaults    the board: PSRAM, names (CONFIG_NET_HOSTNAME, ...), GPIOs
  sysmaker.conf         product code, firmware site path, project name (for the tools)
  tools/provision.sh    wrappers that run sysmaker-os/tools/* for this project
  tools/publish_firmware.sh
  version.txt           the device firmware's version
```

To start one: copy `examples/blank` into a new repository, then

```sh
git submodule add https://github.com/Sysmakerca/sysmaker-os.git sysmaker-os
git -C sysmaker-os checkout v2.0.0
```

In `CMakeLists.txt` use `sysmaker-os/components` and
`sysmaker-os/sdkconfig.defaults` (instead of the example's `../../`), drop the
example's partition table line from `sdkconfig.defaults`, set `sysmaker.conf`,
and add the product (and its code) in the portal. The wrappers:

```sh
#!/usr/bin/env bash
here=$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)
SYSMAKER_PROJECT_DIR=$here exec "$here/sysmaker-os/tools/provision.sh" "$@"
```

`sdkconfig` is generated: the settings live in the two `sdkconfig.defaults`.
The defaults only fill options a `sdkconfig` doesn't have yet, so after
changing them (or moving to an OS release that does) delete `sdkconfig` and
build again.

### The API (`sysmaker/sysmaker.h`)

`docs/api.md` walks through it; in short:

```cpp
#include <sysmaker/sysmaker.h>   // Arduino: #include <SysMakerOS.h>

extern "C" void app_main(void)   // Arduino: setup()
{
    sysmaker::on_command("beep", [](const sysmaker::Command &command) {
        beep(command.json()["times"].as_int(1));
        return true;                       // false: the device doesn't know it
    });
    sysmaker::on_identify([] { blink(); });
    sysmaker::telemetry::add("lux", [] { return sysmaker::Json(read_lux()); });

    static sysmaker::Device device;
    device.name = "My sensor";
    device.manifest = kManifest;           // main/manifest.json, below
    device.start = [] { start_drivers(); };
    sysmaker::start(device);
}
```

- `on_command(name, handler)`, `on_other_commands(handler)`: commands the OS
  doesn't handle, from the portal (`cmd/<name>`), a paired phone or the device
  itself (`run_command`); the same path and the same JSON payload for all;
  `Command::source` tells them apart.
- `on_identify(fn)`: the `identify` command, and a short BOOT press (pairing opens).
- `state::set(key, value)`, `state::on_report(fill)`, `state::changed()`: the
  device's state, on the retained `state` topic after every connect and every
  change, in every online event, and to paired phones.
- `events::raise(code, message, data)`: the portal adds codes it doesn't know
  as new message types, rated info, for an admin to name and rate.
  `events::raise_after_restart` keeps one over a restart.
- `telemetry::add(field, read)`: the device's own telemetry fields (numbers,
  booleans or strings), sent next to the OS's when the portal asks for them.
- `sysmaker::Settings`: values kept over restarts (an NVS namespace each).
- `sysmaker::hw`: `gpio`, `Pwm`, `adc`, `I2c`, `LedStrip`, `Button`.
- `log::info(tag, ...)` & co.: the serial port and, at the level the portal
  sets, the portal's debug log; `log::report` for readings.
- `timer::every(ms, fn)`, `timer::after(ms, fn)`: on the app task, one at a time.
- `restart(reason)` is the only way to restart on purpose: online, the board
  first tells the portal (`offline.restart`) and disconnects cleanly.

1.x's hooks (`sysmaker/app.h`: `sysmaker::App` with `command`, `status`,
`telemetry_fields`/`telemetry`, `page`, ...; `event_raise` in
`sysmaker/events.h`; `debug_report` in `sysmaker/debug_log.h`) still work on
ESP-IDF, through a thin layer over the API (`components/sysmaker_os/compat/`),
so a 1.x device builds unchanged. 1.x's `restart_board()` was never public:
use `sysmaker::restart(reason)`.

### The manifest

`main/manifest.json` tells the portal what the device does: its commands and
their fields (with types, ranges and defaults), the state keys its `status`
hook reports, its telemetry fields, and the controls the SysMaker app shows.
The portal builds its forms, checks every command against it, and keeps
nothing about a product that the manifest doesn't say. In short:

```json
{"manifest": 1,
 "commands": {"beep": {"label": "Beep", "audience": "customer",
                       "fields": {"times": {"type": "integer", "label": "Times", "min": 1, "max": 5, "default": 1}}}},
 "telemetry": {"lux": {"label": "Light", "unit": "lx", "type": "integer"}},
 "app": [{"control": "button", "command": "beep", "label": "Beep"}]}
```

- A command is for `maker` (the console and the API, the default) or
  `customer` (the SysMaker app too). A `retained` one is the wanted state: the
  broker keeps the last one and hands it over on every connect, and the portal
  fills what a change leaves out from the board's state and its defaults.
- Field types: `boolean`; `integer` and `number` (`min`, `max`, `step`); `enum`
  (`options`: `[{"value","label"}]`); `string` (`max_length`); `color`
  (`#rrggbb`); `list` of integers (`min`, `max`, `max_items`); `json` (maker
  commands only, `max_bytes`).
- `state`: each key the board reports, `{"command": "<name>"}` when it is
  that command's fields as applied, else with its own `fields`.
- A command's `group` is where the app and the console show it: `user`,
  `configure`, `maintenance` or `debug` (default: `user` for a customer
  command, `configure` for a maker one).
- A command's `confirm` is a question (up to 200 characters) the app and the
  console ask before sending it, e.g. `"Forget every paired phone?"`.
- Field type `colors`: a list of up to `max_items` (default 8, at most 16)
  `#rrggbb` colours; an empty list means the board's own.
- A field with `"when": {"field": "pattern", "in": ["solid", "rainbow"]}` is
  shown (in the app and the console) only while that other field of the same
  command, an enum or a boolean, has one of those values; it is sent either way.
- Names are lowercase, digits and `_`, up to 30; the OS's own commands
  (`restart`, `identify`, `crash`, `bluetooth_forget`, `firmware`, `config`)
  and telemetry can't be declared again.
- Format 2 (`"manifest": 2`, from 2.0) adds shared `enums`, translations, units,
  typed `events` and readings, and `definition` (the product definition
  version the firmware was made from); the platform's `docs/messages-v2.md`
  has it. The wire doesn't change: commands, state, telemetry and events keep
  their topics and shapes.

The full rules are the platform's `app/Manifests/ManifestSchema.php`; an
invalid manifest is kept, its problems show on the device's page, and the
board gets only the OS's commands until a firmware sends a valid one.
`sysmaker_manifest(manifest.json)` in `main/CMakeLists.txt` checks that it is
a JSON object of format 1 or 2 of at most 16 KB (in format 2 also its keys and
the OS's reserved names; a `"$schema"` hint is dropped), minifies it and
builds it in; `main.cpp` hands it to the OS:

```cpp
extern const char kManifest[] asm("_binary_sysmaker_manifest_json_start");
// ...
device.manifest = kManifest;
```

Arduino, PlatformIO and the host have no such build step: `python3
sysmaker-os/components/sysmaker_os/manifest.py main/manifest.json --header
src/manifest.h` writes the same text as a C++ string (`kManifest`) to include.
A device without one (`manifest` unset) sends `null`, and the portal uses its
product's manifest, if it has one.

## The MQTT contract

Topics under `sysmaker/<product code>/<device ID>/`: `events`, `state`
(retained), `telemetry`, `debug`, `crash`, `ota` from the board; `cmd/config`,
`cmd/firmware`, `cmd/restart`, `cmd/identify`, `cmd/crash`,
`cmd/bluetooth_forget` and the device's own `cmd/*` from the portal. The full
description is in the SysMaker platform repository, `docs/architecture.md`
("MQTT"). 2.0.0 changes nothing on the wire: a board on 2.0 sends what one on
1.3.1 sends, with `"os":"2.0.0"`. What 1.2.0 added:

- `manifest`, QoS 1, retained, on every connect before the online event:
  `{"firmware":"0.8.0","os":"1.2.0","manifest":{…}}` (`null` without one).
- A command's payload may be up to 3584 bytes of JSON (the MQTT buffer is
  4 KB); the portal refuses larger ones.

What 1.1.0 added:

- `state`, QoS 1, retained: the status hook's JSON object plus `"ts"`, e.g.
  `{"display":{"power":true,"brightness":32,"pattern":"auto"},"ts":1764720000}`.
- The `online` event's data has `"bluetooth":{"enabled":true,"paired":2}`
  (`paired`: how many phones are bonded).
- `cmd/config` may carry `"bluetooth":{"enabled":false}` (missing: on). Off stops
  advertising and drops every connection; kept in NVS with the other settings.
  (From 1.3.0, a board in setup mode with no saved network still offers setup
  over Bluetooth: "Setting up over Bluetooth".)
- `cmd/bluetooth_forget` (not retained; a retained copy is ignored) deletes every
  bond and raises `bluetooth.forgotten` `{"removed":n}`.
- Events `bluetooth.paired` `{"paired":n}` after a phone pairs, and
  `bluetooth.forgotten`.

## The setup network's API

In setup mode the board's own network (`<CONFIG_NET_AP_SSID_PREFIX>-XXXX`, the
board at `4.3.2.1`) serves the setup page and, for the customer's app, JSON:

| Request | Answer |
| --- | --- |
| `GET /api/v1/info` | `{"device_id","product","hardware","firmware","os","mac","wifi_saved":bool}` (`mac`: Wi-Fi station) |
| `POST /api/v1/claim` `{"nonce":"…"}` | `{"device_id","nonce","signature"}`; 400 when the nonce isn't 16-64 characters of `[A-Za-z0-9_-]`, 409 on a board without credentials |
| `GET /api/v1/networks` | `[{"ssid","rssi","secure":bool}]`, strongest first, from the last scan; `?rescan=1` scans again (about 3 s) |
| `POST /api/v1/wifi` `{"ssid","password"}` | `{"ok":true}`, then the board restarts to join it; 400 `{"error"}` for a bad name or password |

The claim's `signature` is base64 of a DER ECDSA P-256 signature over SHA-256
of the UTF-8 bytes `sysmaker-claim:<device_id>:<nonce>`, made with the board's
MQTT private key, so the portal checks it against the board's certificate.
`/api/v1/wifi` saves the network exactly as the setup page does: the factory
network is erased, and `setup.saved` reaches the portal after the next connect.
An empty password means an open network; otherwise 8 to 64 characters.

From 1.3.0 the same four are also offered over Bluetooth ("Setting up over
Bluetooth").

## Bluetooth

NimBLE, as a peripheral (Arduino-ESP32 on the classic ESP32 is built with
Bluedroid instead, so there the OS has no Bluetooth). The board advertises under the same name as its setup
network, with the service UUID `6e5a0001-7b1c-4a5e-9f2d-53594d4b5253` (the name
is in the scan response). Its characteristics (`…` =
`-7b1c-4a5e-9f2d-53594d4b5253`):

| UUID | | |
| --- | --- | --- |
| `6e5a0002…` info | read | the same JSON as `/api/v1/info` |
| `6e5a0003…` state | read, notify | the state JSON (as on the `state` topic) |
| `6e5a0004…` command | write with response | `{"name":"display","payload":{…}}` or `{"name":"identify"}` |
| `6e5a0005…` setup | write with response, read, notify | in setup mode, the setup network's API (below; 1.3.0) |

- Commands go through the same path as the portal's, to the device's hooks, but
  only device commands and `identify`: never `firmware`, `config`, `restart`,
  `crash` or `bluetooth_forget`. A failed write answers an ATT error: `0x80` not
  a command, `0x81` not allowed over Bluetooth, `0x82` the device doesn't know it.
- Every characteristic needs an encrypted link with a bonded phone: LE Secure
  Connections, bonding, no input or output ("just works"). A phone that pairs
  without LE Secure Connections (legacy pairing) is forgotten. Before 1.3.1,
  NimBLE's own "SC only" mode was on: it wants a MITM-protected key, which
  "just works" never gives, so every read failed (ATT `0x05`) after pairing.
- New phones pair only within 2 minutes of a short BOOT press (under 1 s), which
  also runs the device's `identify` hook, or while the board is in setup mode
  (1.3.0); otherwise pairing is refused. A link that doesn't become encrypted
  and bonded within a minute is dropped. A new bond raises `bluetooth.paired`;
  a bonded phone coming back raises nothing and is kept, in or out of the
  window (before 1.3.1 it was taken for a new pairing: outside the window, the
  board forgot it).
- Bonds are kept in NVS (up to 8; when full, the oldest goes).
- A state notification carries the whole JSON when it fits the link's MTU (the
  board offers 256); otherwise it is empty, and the phone reads the
  characteristic.

### Setting up over Bluetooth

From 1.3.0, in setup mode, the setup characteristic offers what the setup
network's API does, so a phone or browser can add the board without joining
its network (and stays online to claim it). The phone writes a request, a JSON
object; once the answer is ready the board notifies it (the whole answer when it
fits the MTU, else an empty notification), and a read returns it
(`{"pending":true}` while the request still runs, `{}` before any). One request
at a time per phone: another write meanwhile fails with ATT error `0x83`.

| Request | Answer |
| --- | --- |
| `{"op":"info"}` | `/api/v1/info`'s JSON plus `"setup":true` and `"failure"`: why the saved network didn't work, or null |
| `{"op":"claim","nonce":"…"}` | `{"device_id","nonce","signature"}`, as `/api/v1/claim` |
| `{"op":"networks","rescan":true,"from":0}` | `{"networks":[{"ssid","rssi","secure"}],"next":n}`: a page of the list from `from` (both optional), as many as fit 512 bytes; `next` is where the next page starts, null on the last; `rescan` scans first (about 3 s) |
| `{"op":"wifi","ssid":"…","password":"…"}` | `{"ok":true}`, then the board restarts (after 3 s) to join it |
| anything else | `{"error":"…","code":"invalid"\|"unprovisioned"\|"failed"\|"unknown"\|"not_setup"}` |

- The requests run on the setup page's task, with the same code as the HTTP API.
- Pairing stays open for the whole of setup mode, as joining the setup network
  is: being in setup mode is the proof that someone is at the board.
- With Bluetooth off (`cmd/config`), a board with no saved network (new, or
  reset with the 5 s hold) still offers setup over Bluetooth, and only the setup
  characteristic answers (the others refuse with an authorization error). A
  board whose saved network fails keeps Bluetooth off: only its setup network.
- A phone connected over Bluetooth counts as activity for setup mode's idle
  timeout, as a phone on the setup network does.

## Serial provisioning

From 2.0, a board without its MQTT credentials listens on its USB serial port
for a provisioning tool (the platform's browser provisioning, or
`tools/serial_provision.py`): it says hello with its MAC, makes its own EC
P-256 key, sends a certificate request, and takes its device ID, hardware
revision, channel and certificate into `fctry`, then restarts. The key never
leaves the board. `docs/serial-provisioning.md` has the protocol.
`tools/provision.sh` still works as before (it erases, flashes and writes the
factory data with esptool). On ESP-IDF it is `CONFIG_SYSMAKER_SERIAL_PROVISIONING`
(on by default; about 27 KB of flash).

## Ports

| Port | Chips | Build | Notes |
| --- | --- | --- | --- |
| ESP-IDF 6.1 | ESP32-S3, ESP32, ESP32-C3, ESP32-C6 | `idf.py` with `components/sysmaker_os` | menuconfig options under "SysMaker OS" |
| Arduino-ESP32 4.x | the same | the `SysMakerOS` library; Partition Scheme: Custom with the sketch's `partitions.csv` | `docs/arduino.md` says what differs |
| PlatformIO | the same | `library.json`, `framework = arduino` or `espidf` | `examples/pio-arduino`, `examples/pio-espidf` |
| Host | Linux, macOS | `ports/host` (CMake, OpenSSL) | unit tests and the simulator (`docs/simulator.md`) |

## Releasing SysMaker OS

1. Change it here: `ports/host/run_tests.sh`, build `examples/blank` for each
   chip and a device against it, compile `examples/Lamp` (`docs/cheatsheet.md`).
2. Bump `VERSION` (MAJOR.MINOR.PATCH), commit, tag `vX.Y.Z`, push the tag.
3. In each device that should get it: `git -C sysmaker-os fetch --tags && git -C sysmaker-os checkout vX.Y.Z`,
   bump the device's `version.txt`, commit, then `tools/publish_firmware.sh` (set it up once:
   "Uploading firmware releases", below) and roll it out in the portal.

A change to `partitions.csv` can't reach boards over the air: they need
`tools/provision.sh` again (USB). Keep it fixed within a major version.

### Uploading firmware releases

`tools/publish_firmware.sh` puts a release on the firmware site over SFTP, as
the SSH host `sysmaker-fw` (to use another, set `SYSMAKER_UPLOAD_HOST` in
`sysmaker.conf` or the environment). It runs the computer's OpenSSH for
Windows (`sftp.exe`, `scp.exe`) through WSL interop, so the key and the alias
live in `%USERPROFILE%\.ssh`. The account behind it gets no shell and no
commands: it can only add releases under `<SYSMAKER_FIRMWARE_PATH>/releases/`
(its paths are the site's, as in the URLs), and can't change releases it
didn't upload. Boards check each download's SHA-256 against the release the
portal registered, so a changed file is refused, not installed.

Once per computer:

1. Make a key without a passphrase (the script can't type one) and give the
   `.pub` file to whoever runs the firmware site, who adds it to the account:
   `ssh-keygen -t ed25519 -f "$env:USERPROFILE\.ssh\sysmaker_fw_upload" -C sysmaker-fw-upload`
   (PowerShell; press Enter twice).
2. Add the alias to `%USERPROFILE%\.ssh\config`:

   ```
   Host sysmaker-fw
       HostName fw.sysmakerca.com
       User fwupload
       IdentityFile ~/.ssh/sysmaker_fw_upload
       IdentitiesOnly yes
   ```

3. Connect once: `sftp sysmaker-fw`, accept the host key if its fingerprint is
   the one the site's operator gave you, `ls <SYSMAKER_FIRMWARE_PATH>/releases`,
   then `bye`.

A new product (a new `SYSMAKER_FIRMWARE_PATH`) needs its `releases` folder on
the site before its first upload; the site's operator makes it.

## Licence

Apache License 2.0 (`LICENSE`, `NOTICE`). `CONTRIBUTING.md` says how to send
changes.
