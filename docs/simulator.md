# The simulator

`sysmaker-sim` is a SysMaker board on your computer: SysMaker OS's host port
with a small demo device, a lamp (an LED strip on GPIO 8 and a button on
GPIO 9). It runs the same core as a board: the status page, commands, state,
events, telemetry, settings over restarts, the MQTT link with the board's
certificate, and serial provisioning. It has no Wi-Fi (the computer's network
is used), no Bluetooth and no firmware updates.

Build it with the host tests (`ports/host/run_tests.sh`), then:

```
build-host/sysmaker-sim                      # not provisioned: the status page only
build-host/sysmaker-sim --http-port 8081     # the status page on another port
build-host/sysmaker-sim --serial             # serial provisioning on a pseudo-terminal
build-host/sysmaker-sim --device-id SIMU-000001-2 --cert board.crt --key board.key
                                             # a test board on the SysMaker broker
build-host/sysmaker-sim --broker mqtts://localhost:8883 --device-id ... --cert ... --key ...
```

| Option | What |
| --- | --- |
| `--device-id ID --cert FILE --key FILE` | the board's identity: a device ID the platform knows, its certificate from the SysMaker Device CA, and its key; written to the state file as factory data |
| `--hardware TEXT` | its hardware revision (default `simulator`) |
| `--broker URI` | another broker (default `mqtts://mqtt.sysmakerca.com:8883`; `mqtt://` for one without TLS) |
| `--http-port N` | the status page (default 8080; a board's port 80) |
| `--state-file FILE` | where it keeps its settings and factory data (default `sysmaker-sim.json`) |
| `--firmware VERSION` | the firmware version it reports (default 0.1.0) |
| `--serial` | serial provisioning on a pseudo-terminal, while it has no identity |
| `--quiet` | no log lines |

The console takes `help`, `cmd NAME [JSON]` (a command, as if it came in),
`press PIN` / `release PIN` (the lamp's button is 9), `pins` (the pins and
the strip's colours), `state`, `log on|off`, `restart` and `quit`. A restart
runs the program again, as a board restarts.

## A test board on the SysMaker broker

The broker only lets in boards whose certificate comes from the SysMaker
Device CA, and only on their own topics. To run the simulator as a test
board, the platform needs a device for it (a product of your own, a device
ID, a certificate for that ID): ask the platform's admin for one. Then give
the simulator that ID, certificate and key. Everything it sends then shows on
the device's page like any board's.

## Provisioning it over its serial line

```
build-host/sysmaker-sim --serial --broker mqtts://127.0.0.1:1
#   Serial provisioning on /dev/pts/5
python3 tools/serial_provision.py /dev/pts/5 hello
python3 tools/serial_provision.py /dev/pts/5 test SIMU-000001-2 --hardware "sim 1" --ca-cert ca.crt --ca-key ca.key
```

The `test` step signs the board's request with a CA of your own (make one
with `openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes
-keyout ca.key -out ca.crt -subj "/CN=Test CA" -addext
basicConstraints=critical,CA:TRUE -addext keyUsage=critical,keyCertSign`);
the SysMaker broker won't take such a board, hence the unreachable
`--broker`.
