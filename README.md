# SysMaker OS (ESP32-S3)

The part of every SysMaker device's firmware that isn't the device:

- **Identity**: device ID, hardware revision, MQTT key and certificate from the
  factory partition (`fctry`), written by `tools/provision.sh`.
- **Wi-Fi**: the saved network, else a factory network, else setup mode (the
  board's own network and setup page). BOOT held 5 s forgets the network.
- **The SysMaker portal over MQTT** (mutual TLS, only the SysMaker Device CA):
  events, telemetry, debug log and crash reports; the portal's settings
  (`cmd/config`) and commands.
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
| `sdkconfig.defaults` | The OS baseline (rollback, core dump, MQTT outbox, log levels, ...) |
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
git -C sysmaker-os checkout v1.0.0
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

### The hooks (`sysmaker/app.h`)

Every hook is optional:

- `name`: for the status page, setup page and mDNS;
- `start()`: the device's drivers and tasks, before the network starts;
- `command(name, payload, retained)`: any `cmd/<name>` the OS doesn't handle;
- `identify()`: `cmd/identify`;
- `status(data)`: the device's state in every online event;
- `telemetry_fields` + `telemetry(t, wanted)`: its own telemetry fields, offered
  to the portal next to the OS's;
- `page(rows)`: rows on the status page.

To report something, `event_raise("code", "message", data)` (`sysmaker/events.h`):
the portal adds codes it doesn't know as new message types, rated info, for an
admin to name and rate. For readings in the debug log, `debug_report(...)`
(`sysmaker/debug_log.h`). `restart_board(reason)` is the only way to restart on
purpose (it tells the portal first).

## The MQTT contract

Topics under `sysmaker/<product code>/<device ID>/`: `events`, `telemetry`,
`debug`, `crash`, `ota` from the board; `cmd/config`, `cmd/firmware`,
`cmd/restart`, `cmd/identify`, `cmd/crash` and the device's own `cmd/*` from
the portal. The full description is in the SysMaker platform repository,
`docs/architecture.md` ("MQTT").

## Releasing SysMaker OS

1. Change it here (build `examples/blank` and a device against it).
2. Bump `VERSION` (MAJOR.MINOR.PATCH), commit, tag `vX.Y.Z`, push the tag.
3. In each device that should get it: `git -C sysmaker-os fetch --tags && git -C sysmaker-os checkout vX.Y.Z`,
   bump the device's `version.txt`, commit, then `tools/publish_firmware.sh` and roll it out in the portal.

A change to `partitions.csv` can't reach boards over the air: they need
`tools/provision.sh` again (USB). Keep it fixed within a major version.
