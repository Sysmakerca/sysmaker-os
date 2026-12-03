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
git -C sysmaker-os checkout v1.1.0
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
- `page(rows)`: rows on the status page.

When what `status` reports changes, the device calls `sysmaker::state_changed()`:
the OS publishes the status JSON plus `"ts"` on the retained `state` topic and
notifies the paired phones. It does so after every connect too, right after the
online event.

To report something, `event_raise("code", "message", data)` (`sysmaker/events.h`):
the portal adds codes it doesn't know as new message types, rated info, for an
admin to name and rate. For readings in the debug log, `debug_report(...)`
(`sysmaker/debug_log.h`). `restart_board(reason)` is the only way to restart on
purpose (it tells the portal first).

## The MQTT contract

Topics under `sysmaker/<product code>/<device ID>/`: `events`, `state`
(retained), `telemetry`, `debug`, `crash`, `ota` from the board; `cmd/config`,
`cmd/firmware`, `cmd/restart`, `cmd/identify`, `cmd/crash`,
`cmd/bluetooth_forget` and the device's own `cmd/*` from the portal. The full
description is in the SysMaker platform repository, `docs/architecture.md`
("MQTT"). What 1.1.0 adds:

- `state`, QoS 1, retained: the status hook's JSON object plus `"ts"`, e.g.
  `{"display":{"power":true,"brightness":32,"pattern":"auto"},"ts":1764720000}`.
- The `online` event's data has `"bluetooth":{"enabled":true,"paired":2}`
  (`paired`: how many phones are bonded).
- `cmd/config` may carry `"bluetooth":{"enabled":false}` (missing: on). Off stops
  advertising and drops every connection; kept in NVS with the other settings.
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

- Commands go through the same path as the portal's, to the device's hooks, but
  only device commands and `identify`: never `firmware`, `config`, `restart`,
  `crash` or `bluetooth_forget`. A failed write answers an ATT error: `0x80` not
  a command, `0x81` not allowed over Bluetooth, `0x82` the device doesn't know it.
- Every characteristic needs an encrypted link with a bonded phone: LE Secure
  Connections, bonding, no input or output ("just works").
- New phones pair only within 2 minutes of a short BOOT press (under 1 s), which
  also runs the device's `identify` hook; outside that window pairing is
  refused. A link that doesn't become encrypted and bonded within a minute is
  dropped. A successful pairing raises `bluetooth.paired`.
- Bonds are kept in NVS (up to 8; when full, the oldest goes).
- A state notification carries the whole JSON when it fits the link's MTU (the
  board offers 256); otherwise it is empty, and the phone reads the
  characteristic.

## Releasing SysMaker OS

1. Change it here (build `examples/blank` and a device against it).
2. Bump `VERSION` (MAJOR.MINOR.PATCH), commit, tag `vX.Y.Z`, push the tag.
3. In each device that should get it: `git -C sysmaker-os fetch --tags && git -C sysmaker-os checkout vX.Y.Z`,
   bump the device's `version.txt`, commit, then `tools/publish_firmware.sh` and roll it out in the portal.

A change to `partitions.csv` can't reach boards over the air: they need
`tools/provision.sh` again (USB). Keep it fixed within a major version.
