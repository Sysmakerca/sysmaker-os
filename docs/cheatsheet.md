# Cheatsheet

Every command is one line for PowerShell, from `C:\development`. SysMaker OS
is the house number's `sysmaker-os` submodule, so they use the house
number's `hn` shortcut (its `docs/cheatsheet.md`, "Once: the `hn` shortcut")
and `cd sysmaker-os` first. Put in the version you're working on where it
says `2.0.0`. Tools print their help with `--help`.

## Test on the computer

| What | Command |
| --- | --- |
| Install the host tools once (compiler, CMake, Ninja, OpenSSL) | `hn sudo apt-get install -y g++ cmake ninja-build libssl-dev` |
| Build and run the unit tests | `hn bash -c "cd sysmaker-os && ports/host/run_tests.sh"` |
| Only the tests whose name has a word in it | `hn bash -c "cd sysmaker-os && ports/host/run_tests.sh provision"` |
| The tests with AddressSanitizer and UBSan | `hn bash -c "cd sysmaker-os && SANITIZE=1 ports/host/run_tests.sh"` |
| The tests, with the OS's log lines | `hn bash -c "cd sysmaker-os && SYSMAKER_TEST_LOG=1 ports/host/run_tests.sh"` |
| The manifest tool's tests | `hn python3 sysmaker-os/ports/host/tests/manifest_test.py` |

## The simulator

It keeps its settings and identity in `sysmaker-os/sysmaker-sim.json` (not
in git), so these run it from `sysmaker-os`. Build it first with the tests.

| What | Command |
| --- | --- |
| Start it (status page on http://localhost:8080; `help` in its console) | `hn bash -c "cd sysmaker-os && build-host/sysmaker-sim"` |
| Its options | `hn bash -c "cd sysmaker-os && build-host/sysmaker-sim --help"` |
| With serial provisioning on a pseudo-terminal, no broker | `hn bash -c "cd sysmaker-os && build-host/sysmaker-sim --serial --broker mqtts://127.0.0.1:1"` |
| Ask it who it is (put in the path it printed) | `hn python3 sysmaker-os/tools/serial_provision.py /dev/pts/5 hello` |
| As a test board on the broker (an ID, certificate and key from the platform) | `hn bash -c "cd sysmaker-os && build-host/sysmaker-sim --device-id SIMU-000001-2 --cert board.crt --key board.key"` |
| Start again from scratch (forgets its settings and identity) | `hn rm sysmaker-os/sysmaker-sim.json` |

## Build for every chip

| What | Command |
| --- | --- |
| The blank example for the ESP32-S3 | `hn tools/idf.sh idf.py -C sysmaker-os/examples/blank -B build-esp32s3 -DIDF_TARGET=esp32s3 -DSDKCONFIG=build-esp32s3/sdkconfig build` |
| … for the classic ESP32 | `hn tools/idf.sh idf.py -C sysmaker-os/examples/blank -B build-esp32 -DIDF_TARGET=esp32 -DSDKCONFIG=build-esp32/sdkconfig build` |
| … for the ESP32-C3 | `hn tools/idf.sh idf.py -C sysmaker-os/examples/blank -B build-esp32c3 -DIDF_TARGET=esp32c3 -DSDKCONFIG=build-esp32c3/sdkconfig build` |
| … for the ESP32-C6 | `hn tools/idf.sh idf.py -C sysmaker-os/examples/blank -B build-esp32c6 -DIDF_TARGET=esp32c6 -DSDKCONFIG=build-esp32c6/sdkconfig build` |
| The house number against this OS, leaving `build` alone | `hn tools/idf.sh idf.py -B /tmp/os-check build` |
| How big each part is (after a build) | `hn tools/idf.sh idf.py -B /tmp/os-check size-components` |
| Serial provisioning off (saves about 27 KB) | `hn tools/idf.sh idf.py -B /tmp/os-check menuconfig` (SysMaker OS > Serial provisioning) |

## Arduino and PlatformIO

| What | Command |
| --- | --- |
| Compile the Lamp sketch for the ESP32-S3 | `hn bash -lc "arduino-cli compile --fqbn esp32:esp32:esp32s3:PartitionScheme=custom --library sysmaker-os sysmaker-os/examples/Lamp"` |
| … for the ESP32, C3, C6 | the same with `esp32:esp32:esp32`, `esp32:esp32:esp32c3`, `esp32:esp32:esp32c6` |
| Upload it to a board on USB | `hn bash -lc "arduino-cli upload --fqbn esp32:esp32:esp32s3:PartitionScheme=custom -p /dev/ttyACM0 sysmaker-os/examples/Lamp"` |
| PlatformIO, Arduino, all four chips | `hn ~/.venvs/pio/bin/pio run -d sysmaker-os/examples/pio-arduino` |
| PlatformIO, ESP-IDF | `hn ~/.venvs/pio/bin/pio run -d sysmaker-os/examples/pio-espidf` |

## Manifests

| What | Command |
| --- | --- |
| Check a manifest (format 1 or 2) and see it minified | `hn python3 sysmaker-os/components/sysmaker_os/manifest.py main/manifest.json /tmp/manifest.json` |
| Write it as a C++ header (Arduino, PlatformIO, the host) | `hn python3 sysmaker-os/components/sysmaker_os/manifest.py main/manifest.json --header main/manifest.h` |

## Serial provisioning

The board must run SysMaker OS 2 and have no identity yet; close any serial
monitor first.

| What | Command |
| --- | --- |
| Ask the board on USB who it is | `hn tools/idf.sh python sysmaker-os/tools/serial_provision.py /dev/ttyACM0 hello` |
| Have it make a key and a certificate request | `hn tools/idf.sh python sysmaker-os/tools/serial_provision.py /dev/ttyACM0 csr HNUM-000001-5 --out /tmp/board.csr` |
| Give it its certificate (it restarts provisioned) | `hn tools/idf.sh python sysmaker-os/tools/serial_provision.py /dev/ttyACM0 provision HNUM-000001-5 --hardware "rev 1" --certificate /tmp/board.crt` |
| With a test CA of your own (test brokers only) | `hn tools/idf.sh python sysmaker-os/tools/serial_provision.py /dev/ttyACM0 test SIMU-000001-2 --hardware "sim 1" --ca-cert ca.crt --ca-key ca.key` |

## The API reference

| What | Command |
| --- | --- |
| Build it (into `sysmaker-os/docs/api/html`) | `hn bash -lc "cd sysmaker-os && doxygen docs/Doxyfile"` |
| Open it in the browser | `hn bash -c "cd sysmaker-os/docs/api/html && explorer.exe index.html"` |

## Release

The steps are the README's "Releasing SysMaker OS"; the house number's
cheatsheet, "A SysMaker OS release", has the same commands from its side.
Commit, tag and push only when you've decided to release, and push SysMaker
OS (and its tag) before the house number.

| What | Command |
| --- | --- |
| What changed | `hn git -C sysmaker-os status` |
| Set the version | `hn bash -c "echo 2.0.0 > sysmaker-os/VERSION"` |
| Commit (new files: `hn git -C sysmaker-os add FILE` first) | `hn git -C sysmaker-os commit -am "SysMaker OS 2.0.0: what changed"` |
| Tag it | `hn git -C sysmaker-os tag -a v2.0.0 -m "SysMaker OS 2.0.0"` |
| Push it and its tag | `hn git -C sysmaker-os push origin HEAD:main v2.0.0` |
| Its CI run (once pushed) | `hn gh run list -R Sysmakerca/sysmaker-os -L 5` |
| The house number uses it (then commit the house number) | `hn git add sysmaker-os` |

## Firmware uploads

`tools/publish_firmware.sh` uploads over SFTP as the SSH host `sysmaker-fw`,
an account that can only add releases (the README's "Uploading firmware
releases"). Set it up once per computer.

| What | Command |
| --- | --- |
| Make the upload key (press Enter twice: no passphrase), then give `%USERPROFILE%\.ssh\sysmaker_fw_upload.pub` to the firmware site's operator | `ssh-keygen -t ed25519 -f "$env:USERPROFILE\.ssh\sysmaker_fw_upload" -C sysmaker-fw-upload` |
| Add the `sysmaker-fw` alias (its lines are in the README) | `notepad "$env:USERPROFILE\.ssh\config"` |
| Check it: the house number's releases, as the script sees them | `hn bash -c "echo 'ls house-number/releases' \| sftp.exe -q -b - sysmaker-fw"` |
| Publish the house number's build with it (installs nothing yet) | `hn tools/idf.sh tools/publish_firmware.sh --notes "What changed"` |
| Publish through another SSH host or alias | `hn bash -c "SYSMAKER_UPLOAD_HOST=other-alias tools/idf.sh tools/publish_firmware.sh"` |
