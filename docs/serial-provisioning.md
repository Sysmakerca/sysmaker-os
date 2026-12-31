# Serial provisioning

A board without its MQTT credentials (a new board, or one whose factory data
was erased) listens on its USB serial port for a provisioning tool: the
platform's browser provisioning (Web Serial), or `tools/serial_provision.py`.
The board makes its own key, so its private key never leaves it, and the
tool needs nothing but the serial port: no esptool, no flashing, no NVS
image.

On ESP-IDF it is `CONFIG_SYSMAKER_SERIAL_PROVISIONING` (menuconfig: SysMaker
OS > Serial provisioning; on by default, about 27 KB of flash). It reads the
console's UART (115200 baud) and, where the console has it, USB-Serial-JTAG
(the ESP32-S3's, C3's and C6's native USB port), and answers on the console.
On Arduino it is always on, on `Serial`. On the host, the simulator's
`--serial`.

## The protocol

One JSON object per line, after the prefix `SYSMAKER ` (with its space). Lines
without the prefix (the board's log, a terminal's noise) are ignored, and the
board's own log lines never start with it. A line is at most 6000 bytes. The
board answers every request with one line.

| Tool sends | Board answers |
| --- | --- |
| `{"op":"hello"}` | `{"op":"hello","protocol":1,"mac":"AA:BB:CC:DD:EE:FF","chip":"esp32s3","firmware":"0.12.0","os":"2.0.0","port":"esp-idf","provisioned":false}` |
| `{"op":"csr","device_id":"HNUM-000001-5"}` | `{"op":"csr","device_id":"HNUM-000001-5","csr":"-----BEGIN CERTIFICATE REQUEST-----\n…"}` |
| `{"op":"provision","device_id":"HNUM-000001-5","hardware":"rev 1","channel":"stable","certificate":"-----BEGIN CERTIFICATE-----\n…","wifi":{"ssid":"Factory","password":"…"}}` | `{"op":"provision","ok":true,"device_id":"HNUM-000001-5"}`, then it restarts a second later |

- **hello**: the board also sends it by itself when it starts listening.
  `mac` is the chip's base MAC (the one `esptool read-mac` prints and
  `tools/provision.sh` registers as `chip_mac`). `provisioned` is true once the
  board has its credentials, and then hello is the only request it answers.
- **csr**: a new EC P-256 key, kept in RAM only, and a certificate request
  signed with it, CN = the device ID (`CODE-NNNNNN-C`, its check digit
  checked). The platform signs it (`POST /devices/{id}/certificates`, as
  `tools/provision.sh` does). Another csr replaces the key; a restart loses it.
- **provision**: `product` is optional (the ID's code otherwise); `hardware`
  1 to 64 characters; `channel` up to 64; `certificate` a PEM certificate for
  the key of the last csr, for this device ID (its CN), at most 4000 bytes;
  `wifi` optional: a factory network the board uses until one is saved on its
  setup page. The board writes `fctry` (namespace `device`: `id`, `product`,
  `hw_rev`, `channel`, `mqtt_cert`, `mqtt_key`, the same keys
  `tools/provision.sh` writes), and the factory network into `factory_wifi`.
- Anything wrong: `{"op":"…","error":"what is wrong, for a person","code":"…"}`.

| Code | When |
| --- | --- |
| `invalid` | not JSON, no `op`, a bad device ID, a missing or too long field, a certificate that isn't PEM |
| `unknown` | an `op` the board doesn't know |
| `provisioned` | the board has its credentials already |
| `no_key` | provision without a csr for that device ID first |
| `mismatch` | the certificate isn't for the board's key, or is for another device ID |
| `unsupported` | the port can't make keys |
| `failed` | the board couldn't make the key or write its factory data |

## A whole provisioning, as the tool does it

1. Open the port without toggling DTR and RTS (on an ESP32 they reset it;
   pyserial: `dtr = rts = False` before `open()`; Web Serial: don't call
   `setSignals`).
2. `hello`: read the MAC; with it, register the board with the platform (as
   `tools/provision.sh` does: `POST /products/{code}/devices` with
   `chip_mac`, or take a reserved ID) and get its device ID.
3. `csr` with that ID; send the request to the platform
   (`POST /devices/{id}/certificates`), get the certificate.
4. `provision` with the ID, the hardware revision and the channel the
   platform has, and the certificate. The board restarts and connects.

## And tools/provision.sh?

It keeps working unchanged: it erases the board, flashes a firmware and
writes the same `fctry` keys with esptool, which a board on OS 2.0 reads as
one on 1.3.1 does. It is still what puts the first firmware on a blank chip.
For the identity step, serial provisioning is better once a board runs OS 2:
the key is made on the board (provision.sh makes it on the computer and
deletes it after writing), it needs no ESP-IDF tools, and the browser can do
it. So: keep provision.sh for flashing; move its identity step
(`--identity-only`, `--set-hw-rev`, and the identity part of a full run) to
this protocol when the platform's browser provisioning lands.
