# How SysMaker OS works

SysMaker OS 2 is a portable core with small ports. The core is plain C++17:
no ESP-IDF, FreeRTOS or Arduino type appears in it or in the public API. It
reaches the board only through the port interfaces in `src/sysmaker/port.h`.

```
  the device's code (main.cpp, a sketch)
        │  sysmaker/sysmaker.h: os.h, settings.h, hw.h, json.h
  ┌─────▼──────────────────────────────────────────────────────────┐
  │ src/core: the portable core                                     │
  │  runtime · link (MQTT) · commands · events · telemetry · state  │
  │  debug log · OTA · claims · setup page and API · Bluetooth's    │
  │  protocol · serial provisioning · settings · hardware layer     │
  └─────┬──────────────────────────────────────────────────────────┘
        │  sysmaker/port.h: System, Log, Storage, Wifi, Mqtt, Http,
        │  Ota, Crypto, Crash, Ble, Serial; port::hardware::*
  ┌─────▼─────────┬──────────────────────┬─────────────────────────┐
  │ src/port_esp  │ src/port_esp +       │ ports/host              │
  │ ESP-IDF 6.1   │ src/port_arduino     │ Linux, macOS            │
  │               │ Arduino-ESP32 4.x    │ (tests, simulator)      │
  └───────────────┴──────────────────────┴─────────────────────────┘
```

## The core's parts

One file each in `src/core/` (`internal.h` lists what they give each other):

| File | What |
| --- | --- |
| `runtime.cpp` | `start()`, the device's handlers and options, the log, the clock |
| `timers.cpp` | the OS's timer task (`sysmaker`) and the device's (`app`) |
| `events.cpp` | the event queue, and events kept over a restart |
| `debug_log.cpp` | log lines to the portal's debug log (60 a minute at most) |
| `identity.cpp` | the factory data: device ID, certificate, the factory network |
| `board_config.cpp` | what the portal set with `cmd/config` (telemetry, debug, Bluetooth) |
| `commands.cpp` | every command's one path, whatever brought it |
| `link.cpp` | the MQTT broker: topics, online, manifest, state, telemetry, health, restarts |
| `net.cpp` | Wi-Fi, setup mode, the BOOT button |
| `portal.cpp`, `web.cpp`, `dns.cpp` | the setup page and its JSON API, the status page, the captive DNS |
| `ota.cpp` | firmware updates (`cmd/firmware`) |
| `claim.cpp` | signing a claim nonce with the board's key |
| `crash.cpp` | crash reports, from the port's core dump |
| `bluetooth.cpp` | paired phones: the GATT service, the pairing window, setup over Bluetooth |
| `provision.cpp` | serial provisioning (`serial-provisioning.md`) |
| `settings.cpp`, `hw.cpp`, `json.cpp` | `Settings`, the hardware layer, `Json` (cJSON inside) |
| `device_ca.cpp` | the SysMaker Device CA, the only CA the board trusts for the broker |

## Tasks

The core starts these through `System::start_task` (stack bytes, priority):

| Task | Stack | Priority | What |
| --- | --- | --- | --- |
| `sysmaker` | 4096 | 5 | the OS's timers (setup mode's timeout, Bluetooth's windows, ...) |
| `app` | 6144 | 3 | the device's timers and buttons (`timer::every`, `hw::Button`) |
| `mqtt_link` | 5120 | 4 | events, state, telemetry, the minute's health checks, the crash report |
| `debug_log` | 4096 | 2 | sends queued debug lines |
| `ota` | 8192 | 5 | while an update downloads |
| `restart` | 4096 | 6 | a deliberate restart: `offline.restart`, then a clean disconnect |
| `provision` | 8192 | 2 | serial provisioning, on a board without its credentials |
| `reset_btn` | 3072 | 2 | the BOOT button (5 s: forget Wi-Fi; short: pairing) |

The ports add their own: the MQTT client's task (6144 bytes on ESP-IDF; it
runs the commands), the HTTP server's, NimBLE's host task, the captive DNS.
A command handler runs on the task its command came in on (the MQTT client's
or the Bluetooth host's): quick work only, or `timer::after(0, ...)`.

## Start-up

`sysmaker::start(device)`: debug log and events first (so every line can
reach the portal later), `System::init` (NVS, the network stack), the factory
data, the portal's last settings, the last crash, serial provisioning (only
without credentials), the device's `start`, Bluetooth, then the network. With
a saved network the board joins it (up to about a minute), else it opens
setup mode. Once it has an address: SNTP, mDNS, the status page, then the
MQTT link, which reconnects by itself from then on.

On every connect the board sends, in order: its manifest (retained), the
`online` event, its state (retained), on the first connect after a boot
`boot.<reason>` and the events kept over the restart, then any crash report.

## What the ports do

| Interface | ESP-IDF | Arduino-ESP32 | Host |
| --- | --- | --- | --- |
| System | FreeRTOS tasks, esp_timer, esp_restart | the same | threads, exec() to restart |
| Log | esp_log (its vprintf hook feeds the debug log) | esp_log_write through Arduino's console | stdout |
| Storage | NVS (`nvs`, factory data in `fctry`) | the same | a JSON file |
| Wifi | esp_wifi, esp_netif, SNTP, mDNS, the captive DNS | the same (don't use Arduino's `WiFi` too) | none: the computer's network |
| Mqtt | esp-mqtt (mutual TLS) | the same | its own MQTT 3.1.1 client over OpenSSL |
| Http | esp_http_server | the same | a small HTTP/1.1 server |
| Ota | esp_https_ota, rollback | the same | none |
| Crypto | PSA / mbedTLS 4 | the same | OpenSSL 3 |
| Crash | the core dump partition (and the panic handler, for the time) | the core dump, no time | none |
| Ble | NimBLE | NimBLE (S3, C3, C6); none on the classic ESP32 (Bluedroid) | none |
| Serial | the console's UART and USB-Serial-JTAG | `Serial` | a pseudo-terminal (`--serial`) |
| hardware | gpio, LEDC, ADC oneshot, I2C master, RMT | pinMode, ledcAttach, analogReadMilliVolts, Wire, rmtWrite | simulated pins |

The hardware layer is free functions (`port::hardware::*`), not an
interface: the linker then keeps only the drivers a firmware uses.

## The wire

2.0 sends exactly what 1.3.1 sends: the same topics, payloads, QoS and
retain flags, last will (`{"type":"offline"}`), keepalive (30 s), outbox
(32 KB), reconnect delay (10 s), GATT service and characteristics, ATT
errors, setup API, claim signature and factory data layout. The README has
the contract; the host tests check the parts a fake broker can see.

## Size

The house number (ESP32-S3) on 1.3.1: 1,570,448 bytes; on 2.0.0: 1,640,656
(+70,208, about 4.5%). Serial provisioning is most of it (UART and
USB-Serial-JTAG drivers, certificate requests: about 27 KB; off with
`CONFIG_SYSMAKER_SERIAL_PROVISIONING=n`); the rest is the port layer and the
compatibility layer. The 4 MB layout's app slots are 1,966,080 bytes each:
the house number uses 83% of one.

`examples/blank` (ESP-IDF 6.1.1):

| Chip | Bytes | Of the app slot |
| --- | --- | --- |
| ESP32-S3 | 1,531,248 | 78% |
| ESP32 | 1,548,080 | 79% |
| ESP32-C3 | 1,656,720 | 84% |
| ESP32-C6 | 1,917,744 | 98% |

The ESP32-C6's Wi-Fi 6 and RISC-V code are larger: give C6 boards 8 MB of
flash (`partitions/8MB.csv`).

## Memory

What an ESP32 runs short of is internal RAM. On the house number every block
of 16 KB or less comes from it (`CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL`), and
so does NimBLE; PSRAM takes the larger blocks, TLS's receive buffers among
them (below). On the S3, code placed in IRAM uses the same SRAM, so it leaves
less free as well.
Telemetry's `heap` is the free internal RAM, and `heap_min` the lowest it has
been since the start.

The house number on its board, two starts of each:

| OS | Free 1 min after start | Free after 10 min | Lowest |
| --- | --- | --- | --- |
| 1.3.1 | 91.6 KB | 91.3 to 91.5 KB | 46.3 to 46.6 KB |
| 2.0.0 | 79.6 KB | 79.5 KB | 39.8 to 39.9 KB |
| 2.0.1 | 87.8 KB | 87.5 to 87.8 KB | 42.3 to 45.9 KB |
| 2.0.2 | 105.2 KB | 105.0 to 105.2 KB | 59.9 KB |

Where 2.0.0's 12 KB went, and what 2.0.1 does about it:

- The manifest was copied into RAM (3.6 KB). 2.0.1 keeps it in flash
  (`System::is_read_only`).
- The MQTT settings held copies of the Device CA and the board's certificate
  and key (1.5 KB). 2.0.1 keeps pointers to them.
- Serial provisioning's USB/UART driver brings in the ring buffer, whose
  interrupt functions were in IRAM (2.9 KB). 2.0.1 keeps them in flash
  (`CONFIG_RINGBUF_PLACE_ISR_FUNCTIONS_INTO_FLASH` in `sdkconfig.defaults`).
- The rest, about 4 KB, is the port layer's cost: its objects' static data
  (1.3 KB), about a dozen more mutexes (1.3 KB), the events queue and smaller
  blocks.

The `sysmaker` timer task (4 KB of stack) only starts when an OS timer is
first needed, such as Wi-Fi's first retry, so free RAM drops by about 4.4 KB
after the board's first Wi-Fi drop and stays there.

A firmware download needs the most. It runs its own TLS connection next to
MQTT's, and each connection has a 16.7 KB receive buffer and a 4.4 KB send
buffer. On top come the `ota` task (8 KB of stack), the HTTP client's buffers
(6 KB) and the update's buffer (4 KB). On 2.0.0, with all of TLS in internal
RAM, the house number had 30.7 to 32.3 KB free while downloading, and the
lowest point varied a lot between downloads: 15.5 KB in one, 3.2 KB in another
(1.3.1: 31.6 KB). 3.2 KB is a hair from running out.

So on the S3 the OS has TLS take memory the way malloc() does
(`CONFIG_MBEDTLS_DEFAULT_MEM_ALLOC` in `sdkconfig.defaults.esp32s3`; ESP-IDF's
default is internal RAM only). With PSRAM, the receive buffers, the only TLS
blocks over 16 KB, go there; keys, session state and send buffers stay
internal. On the house number that is 17.4 KB more free at rest (105.2 KB
instead of 87.8 KB on 2.0.1), and a download's lowest point went from 15.0 to
16.7 KB (2.0.1, two downloads; 2.0.0's worst seen was 3.2 KB) to 40.1 KB
(2.0.2, one download).
What lands in PSRAM is what the servers send: certificates, commands,
firmware. With flash encryption on, the S3 encrypts PSRAM as well. Without
PSRAM nothing changes, and the classic ESP32 stays internal, because its flash
encryption doesn't cover PSRAM. A board that wants all of TLS internal sets
`CONFIG_MBEDTLS_INTERNAL_MEM_ALLOC=y`.

Looked at and left out:

- All of TLS in PSRAM (`CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC`) would put the keys
  and the handshake's maths there too, for about 10 to 20 KB more.
- A smaller receive buffer (`CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN`) breaks the
  connection whenever a server sends a full 16 KB record: ESP-IDF's TLS client
  never asks servers for smaller ones, and the setting is for MQTT too.
- TLS buffers made only while in use (`CONFIG_MBEDTLS_DYNAMIC_BUFFER`) mostly
  help an idle connection, and allocating and freeing 16 KB blocks all the time
  can leave no room for the next one. It may be worth it on the C3 and C6,
  which have no PSRAM.
- The update's buffer in PSRAM: ESP-IDF writes flash from PSRAM 32 bytes at a
  time, so the update gets slower, for 4 KB.
- The `ota` task's stack in PSRAM: the task writes flash, and PSRAM can't be
  read while flash is written.

For the core: keep a pointer, not a copy, to text that lasts as long as the
board runs (flash, the identity), and start a task only when something needs
it.
