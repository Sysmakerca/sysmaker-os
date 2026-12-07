# SysMaker OS (ESP32-S3)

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

A device's own firmware (LEDs, sensors, ...) lives in its own repository, with
this one as a git submodule pinned to a release tag. A new SysMaker OS release
reaches a device only when its repository moves the submodule to that tag and
publishes a firmware release; the portal then rolls it out like any other.

## Layout

| Path | What |
| --- | --- |
| `components/sysmaker_os/` | The ESP-IDF component: `include/sysmaker/` is what a device uses (`app.h`, `events.h`, `debug_log.h`), `src/` the rest |
| `components/sysmaker_os/project_include.cmake` | `sysmaker_manifest(file)` for a device's `main/CMakeLists.txt`; `manifest.py` checks and minifies the file |
| `partitions.csv` | 4 MB: NVS, two OTA app slots, factory data, core dump |
| `sdkconfig.defaults` | The OS baseline (rollback, core dump, MQTT outbox, log levels, Bluetooth, ...) |
| `tools/provision.sh` | Factory programming: an ID from the portal, firmware, factory data, optional factory Wi-Fi |
| `tools/publish_firmware.sh` | Builds a device's firmware, publishes and registers the release, uploads its ELF |
| `examples/blank/` | The smallest device; also the template for a new one |
| `VERSION` | This release, reported by boards as `os` in their online event |

## A device repository

```
my-device/
  sysmaker-os/          this repository, as a submodule at a tag (vX.Y.Z)
  main/                 the device: main.cpp fills a sysmaker::App and calls sysmaker::start()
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
git submodule add ../ESP32S3-Sysmaker-OS.git sysmaker-os   # relative to the device repo's URL
git -C sysmaker-os checkout v1.2.0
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

### The hooks (`sysmaker/app.h`)

Every hook is optional:

- `name`: for the status page, setup page and mDNS;
- `start()`: the device's drivers and tasks, before Bluetooth and the network start;
- `command(name, payload, retained)`: any command the OS doesn't handle, from
  the portal (`cmd/<name>`) or a paired phone; the same path for both, and the
  same JSON payload;
- `identify()`: the `identify` command, and a short BOOT press (pairing opens);
- `status(data)`: the device's state, in every online event and on its own as
  the board's state (below);
- `telemetry_fields` + `telemetry(t, wanted)`: its own telemetry fields, offered
  to the portal next to the OS's;
- `page(rows)`: rows on the status page;
- `manifest`: the device's manifest (below), sent to the portal on every connect.

When what `status` reports changes, the device calls `sysmaker::state_changed()`:
the OS publishes the status JSON plus `"ts"` on the retained `state` topic and
notifies the paired phones. It does so after every connect too, right after the
online event.

To report something, `event_raise("code", "message", data)` (`sysmaker/events.h`):
the portal adds codes it doesn't know as new message types, rated info, for an
admin to name and rate. For readings in the debug log, `debug_report(...)`
(`sysmaker/debug_log.h`). `restart_board(reason)` is the only way to restart on
purpose (it tells the portal first).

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
- Names are lowercase, digits and `_`, up to 30; the OS's own commands
  (`restart`, `identify`, `crash`, `bluetooth_forget`, `firmware`, `config`)
  and telemetry can't be declared again.

The full rules are the platform's `app/Manifests/ManifestSchema.php`; an
invalid manifest is kept, its problems show on the device's page, and the
board gets only the OS's commands until a firmware sends a valid one.
`sysmaker_manifest(manifest.json)` in `main/CMakeLists.txt` checks that it is
a v1 JSON object of at most 16 KB, minifies it and builds it in; `main.cpp`
hands it to the OS:

```cpp
extern const char kManifest[] asm("_binary_sysmaker_manifest_json_start");
// ...
app.manifest = kManifest;
```

A device without one (`app.manifest` unset) sends `null`, and the portal uses
its product's manifest, if it has one.

## The MQTT contract

Topics under `sysmaker/<product code>/<device ID>/`: `events`, `state`
(retained), `telemetry`, `debug`, `crash`, `ota` from the board; `cmd/config`,
`cmd/firmware`, `cmd/restart`, `cmd/identify`, `cmd/crash`,
`cmd/bluetooth_forget` and the device's own `cmd/*` from the portal. The full
description is in the SysMaker platform repository, `docs/architecture.md`
("MQTT"). What 1.2.0 adds:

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

NimBLE, as a peripheral. The board advertises under the same name as its setup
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

## Releasing SysMaker OS

1. Change it here (build `examples/blank` and a device against it).
2. Bump `VERSION` (MAJOR.MINOR.PATCH), commit, tag `vX.Y.Z`, push the tag.
3. In each device that should get it: `git -C sysmaker-os fetch --tags && git -C sysmaker-os checkout vX.Y.Z`,
   bump the device's `version.txt`, commit, then `tools/publish_firmware.sh` and roll it out in the portal.

A change to `partitions.csv` can't reach boards over the air: they need
`tools/provision.sh` again (USB). Keep it fixed within a major version.
