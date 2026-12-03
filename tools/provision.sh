#!/usr/bin/env bash
# Factory programming for a SysMaker device (SysMaker OS; the product, chip and
# firmware name come from the device project's sysmaker.conf): a device ID from the SysMaker
# portal (api.sysmakerca.com), a firmware to start with, and the factory data
# (fctry in partitions.csv: ID, hardware revision, a new MQTT key and
# certificate). The board then reaches the portal over MQTT, and the portal
# updates its firmware if its channel requires (FOTA). The portal is the record:
# what gets written is always what the portal has. Every run gives the board a
# new certificate and revokes its earlier ones; the key never leaves the board.
#
# In WSL with ESP-IDF activated (source ~/.espressif/tools/activate_idf_v6.1.1.sh)
# and the board on USB:
#
#   tools/provision.sh login
#       Sign in with your admin email, password and authenticator code. The
#       token (valid 30 days) is kept in ~/.config/sysmaker/token.
#
#   tools/provision.sh --product HNUM [--hw-rev "rev 1"] [--channel development]
#                      [--firmware 0.6.0 | --firmware-dir build] [--wifi "SSID"]
#       ERASES the board and programs it. The portal picks the ID: the oldest
#       free reserved ID of the product on that channel (for example one whose
#       label is already printed), or else the next number. A board that
#       already has an ID keeps it. Without --hw-rev, the reserved ID's own
#       revision or the product's newest is used; the channel defaults to
#       production. The firmware is a registered release (--firmware, checked
#       against its SHA-256), a local build folder (--firmware-dir), or by
#       default the board's channel minimum, else the newest release; it must
#       be 0.6.0 or newer (older firmware speaks the retired MQTT topics).
#       --wifi adds a factory network (its password is asked, or taken from
#       FACTORY_WIFI_PASSWORD) that the board uses until a network is saved on
#       its setup page.
#
#   tools/provision.sh --device HNUM-3 [--hw-rev "rev 1"] [--firmware … | --firmware-dir …] [--wifi …]
#       The same, with that ID, if it's reserved and free in the portal.
#       HNUM-3, HNUM-000003 and HNUM-000003-1 are the same ID: the check digit
#       is worked out here, and checked when you give it.
#
#   tools/provision.sh --product HNUM --identity-only    (or --device … --identity-only)
#       Only rewrites the factory data (new certificate); nothing is erased.
#
#   tools/provision.sh --set-hw-rev "rev 2"
#       Changes the hardware revision of the board on USB, in the portal and
#       on the board (factory data only).
#
#   tools/provision.sh logout
#
# Options: --port <serial port> (default /dev/ttyACM0).
# SYSMAKER_API overrides the portal's address (default https://api.sysmakerca.com/v1).
set -euo pipefail

API=${SYSMAKER_API:-https://api.sysmakerca.com/v1}
TOKEN_FILE=${XDG_CONFIG_HOME:-$HOME/.config}/sysmaker/token
# JSON helpers only need the standard library, so `login` works without ESP-IDF.
PY=$(command -v python || command -v python3)
SELF=$(readlink -f "$0")  # before the cd, so the help works from any folder
# The device project: the folder with sysmaker.conf (SYSMAKER_PROJECT_DIR, which
# the device's tools/ wrappers set; else the current folder).
PROJECT_DIR=${SYSMAKER_PROJECT_DIR:-$PWD}
[ -f "$PROJECT_DIR/sysmaker.conf" ] || { echo "No sysmaker.conf in $PROJECT_DIR: run this from the device's project folder (or its tools/ wrapper)." >&2; exit 1; }
# shellcheck source=/dev/null
. "$PROJECT_DIR/sysmaker.conf"
: "${SYSMAKER_PRODUCT:?sysmaker.conf must set SYSMAKER_PRODUCT}" "${SYSMAKER_FIRMWARE_PATH:?sysmaker.conf must set SYSMAKER_FIRMWARE_PATH}" "${SYSMAKER_PROJECT_NAME:?sysmaker.conf must set SYSMAKER_PROJECT_NAME}"
SYSMAKER_CHIP=${SYSMAKER_CHIP:-esp32s3}
cd "$PROJECT_DIR"

port=/dev/ttyACM0
board_held=''
mac=''
device=''  # the portal's record of the board (JSON), once known
note=''
certificate_serial=''
# Factory programming (set by main): erase and write a firmware too, or only
# the factory data.
full=''
firmware_arg=''
firmware_dir=''
firmware_version=''
wifi_ssid=''
# The oldest firmware factory programming accepts: 0.6.0 speaks MQTT v2
# (events, cmd/config, debug log, crash reports); older firmware speaks the
# status and alert topics the portal no longer reads.
MIN_FIRMWARE=0.6.0
wifi_password=''

usage() {
    sed -n '/^#   tools\/provision.sh login/,/^[^#]/p' "$SELF" | sed '$d' | sed 's/^# \{0,1\}//' >&2
    exit 2
}

fail() {
    echo "$*" >&2
    [ -z "$board_held" ] || release_board
    exit 1
}

# --- JSON ---------------------------------------------------------------------

# Prints one field: json_field '<json>' data.0.device_id (numbers index lists).
json_field() {
    "$PY" - "$1" "$2" <<'PY'
import json, sys
value = json.loads(sys.argv[1]) if sys.argv[1] else None
for key in sys.argv[2].split("."):
    if isinstance(value, list) and key.isdigit():
        value = value[int(key)] if int(key) < len(value) else None
    else:
        value = value.get(key) if isinstance(value, dict) else None
print("" if value is None else value if not isinstance(value, (dict, list)) else json.dumps(value))
PY
}

# Builds a JSON object from key=value arguments, leaving out empty values.
json_object() {
    "$PY" -c 'import json, sys
pairs = (arg.split("=", 1) for arg in sys.argv[1:])
print(json.dumps({key: value for key, value in pairs if value}))' "$@"
}

# Prints the messages of an API error response, one per line.
api_errors() {
    "$PY" - "$1" <<'PY'
import json, sys
try:
    body = json.loads(sys.argv[1])
except ValueError:
    print(sys.argv[1][:300] or "(no response)")
    sys.exit()
messages = [m for ms in (body.get("errors") or {}).values() for m in ms]
print("\n".join(messages or [body.get("message", "")]))
PY
}

# --- Portal -------------------------------------------------------------------

# api METHOD PATH [JSON]: sets $status and $body. The token goes in through a
# file descriptor and the JSON through stdin, so neither shows up in `ps`.
api() {
    local method=$1 path=$2 data=${3:-} out
    [ -f "$TOKEN_FILE" ] || fail "Sign in first: tools/provision.sh login"
    out=$(printf '%s' "$data" | curl -sS -X "$method" "$API$path" \
        -H 'Accept: application/json' -H 'Content-Type: application/json' \
        -H @<(printf 'Authorization: Bearer %s\n' "$(cat "$TOKEN_FILE")") \
        ${data:+--data-binary @-} -w '\n%{http_code}') || fail "Couldn't reach $API."
    status=${out##*$'\n'}
    body=${out%$'\n'*}
    if [ "$status" = 401 ]; then
        fail "The sign-in has expired or was revoked. Sign in again: tools/provision.sh login"
    fi
}

# Fails with the portal's error; when it's about the hardware revision, lists
# the product's revisions.
fail_api() {
    local product=$1 message
    message=$(api_errors "$body")
    if [ -n "$(json_field "$body" errors.hardware_revision)" ]; then
        api GET "/products/$product/hardware-revisions"
        message+=$'\n'"Hardware revisions of $product in the portal: $("$PY" -c 'import json, sys
names = [r["name"] for r in json.loads(sys.argv[1]).get("data", [])]
print(", ".join(names) or "none yet (add one on the product page in the admin)")' "$body")"
    fi
    fail "$message"
}

login() {
    local email password code request out token
    read -rp "Email: " email
    read -rsp "Password: " password
    echo
    read -rp "Authenticator code: " code
    request=$(json_object "email=$email" "password=$password" "code=$code" "device_name=provision.sh on $(hostname)")
    unset password
    out=$(printf '%s' "$request" | curl -sS -X POST "$API/auth/token" \
        -H 'Accept: application/json' -H 'Content-Type: application/json' \
        --data-binary @- -w '\n%{http_code}') || fail "Couldn't reach $API."
    status=${out##*$'\n'}
    body=${out%$'\n'*}
    [ "$status" = 201 ] || fail "$(api_errors "$body")"
    token=$(json_field "$body" token)
    (umask 077 && mkdir -p "$(dirname "$TOKEN_FILE")" && printf '%s\n' "$token" > "$TOKEN_FILE")
    echo "Signed in until $(json_field "$body" expires_at)."
}

logout() {
    [ -f "$TOKEN_FILE" ] || { echo "Not signed in."; return; }
    (api DELETE /auth/token) > /dev/null 2>&1 || true  # an expired token is fine too
    rm -f "$TOKEN_FILE"
    echo "Signed out."
}

# Sets $device to the portal's record of the board on USB, or empty.
find_board() {
    api GET "/devices?mac=$mac"
    [ "$status" = 200 ] || fail "$(api_errors "$body")"
    device=$(json_field "$body" data.0)
}

# --- Device IDs ---------------------------------------------------------------

# HNUM-3, hnum-000003 or HNUM-000003-1 -> HNUM-000003-1. Same check digit as
# the portal (app/Support/DeviceId.php): letters become 10 to 35, then Luhn
# mod 10 over the digits.
full_device_id() {
    "$PY" - "$1" <<'PY'
import re, sys
typed = sys.argv[1]
match = re.fullmatch(r"([A-Z]{2,4})-0*(\d{1,6})(?:-(\d))?", typed.strip().upper())
if not match or int(match[2]) == 0:
    sys.exit(f'"{typed}" isn\'t a device ID; they look like HNUM-3, HNUM-000003 or HNUM-000003-1.')
code, number = match[1], int(match[2])
digits = "".join(c if c.isdigit() else str(ord(c) - ord("A") + 10) for c in f"{code}{number:06d}")
total = 0
for i, digit in enumerate(reversed(digits)):
    value = int(digit) * (2 if i % 2 == 0 else 1)
    total += value - 9 if value > 9 else value
device_id = f"{code}-{number:06d}-{(10 - total % 10) % 10}"
if match[3] is not None and device_id[-1] != match[3]:
    sys.exit(f'"{typed}" has the wrong check digit (it would be {device_id}), so it was probably mistyped.')
print(device_id)
PY
}

# --- Board --------------------------------------------------------------------

# The serial port disappears for a few seconds whenever the board restarts,
# until usbipd attaches it to WSL again, so wait for it before each step.
wait_for_port() {
    local second
    for second in $(seq 30); do
        [ -e "$port" ] && return 0
        sleep 1
    done
    fail "No board on $port. Is it plugged in and attached to WSL (usbipd attach --wsl --busid <id>)?"
}

# Sets $mac to the board's factory MAC (AA:BB:CC:DD:EE:FF). Leaves the board in
# download mode, so the port stays put until the factory data is written;
# fail() restarts it.
read_mac() {
    local out
    wait_for_port
    out=$(python -m esptool --chip "$SYSMAKER_CHIP" -p "$port" --after no-reset read-mac 2>&1) ||
        fail "Couldn't talk to the board on $port:"$'\n'"$(tail -3 <<< "$out")"
    board_held=1
    mac=$(awk '/^MAC:/ { print toupper($2); exit }' <<< "$out")
    [[ $mac =~ ^([0-9A-F]{2}:){5}[0-9A-F]{2}$ ]] || fail "Couldn't read the board's MAC."
    echo "Board on $port: chip MAC $mac"
}

# Restarts a board that read_mac left in download mode.
release_board() {
    board_held=''
    [ -e "$port" ] || return 0
    python -m esptool --chip "$SYSMAKER_CHIP" -p "$port" --after watchdog-reset read-mac > /dev/null 2>&1 || true
}

# Writes $device (the portal's record) to the board's factory partition, as an
# NVS image with the keys main/device_identity.cpp reads, and restarts it.
write_factory_data() {
    local device_id revision channel offset size
    device_id=$(json_field "$device" device_id)
    revision=$(json_field "$device" hardware_revision)
    channel=$(json_field "$device" channel)
    [ "$(json_field "$device" status)" = provisioned ] || fail "$device_id is $(json_field "$device" status) in the portal, so nothing was written."
    [ "$(json_field "$device" chip_mac)" = "$mac" ] || fail "The portal has another board for $device_id, so nothing was written."

    # Everything here, the board's private key included, is deleted on exit;
    # the key then exists only on the board.
    work=$(mktemp -d)
    trap 'rm -rf "$work"' EXIT

    # The partition layout: the one being flashed, or (factory data only) this project's.
    local layout=partitions.csv
    if [ -n "$full" ]; then
        fetch_firmware
        python "$IDF_PATH/components/partition_table/gen_esp32part.py" "$work/fw/partition_table.bin" "$work/layout.csv" > /dev/null 2>&1 ||
            fail "Couldn't read the firmware's partition table."
        layout=$work/layout.csv
    fi
    read -r offset size <<< "$(partition fctry "$layout")"
    [ -n "${offset:-}" ] || fail "The partition table has no fctry partition."

    issue_certificate "$device_id"

    python - "$work/factory.csv" "$device_id" "$(json_field "$device" product)" "$revision" "$channel" "$work/mqtt.crt" "$work/mqtt.key" <<'PY'
import csv, sys
path, *values = sys.argv[1:]
rows = [("key", "type", "encoding", "value"), ("device", "namespace", "", "")]
rows += [(key, "data", "string", value) for key, value in zip(("id", "product", "hw_rev", "channel"), values[:4])]
rows += [("mqtt_cert", "file", "string", values[4]), ("mqtt_key", "file", "string", values[5])]
with open(path, "w", newline="") as f:
    csv.writer(f).writerows(rows)
PY
    python -m esp_idf_nvs_partition_gen generate "$work/factory.csv" "$work/factory.bin" "$size" > /dev/null ||
        fail "Couldn't build the factory data image."

    local -a images=("$offset" "$work/factory.bin") erase=()
    if [ -n "$full" ]; then
        # The bootloader at 0x0 and the partition table at 0x8000 are fixed on
        # the ESP32-S3 (CONFIG_PARTITION_TABLE_OFFSET); the rest from the table.
        local otadata ota_0
        otadata=$(partition otadata "$layout" | cut -d' ' -f1)
        ota_0=$(partition ota_0 "$layout" | cut -d' ' -f1)
        [ -n "$otadata" ] && [ -n "$ota_0" ] || fail "The partition table has no otadata or ota_0."
        images=(0x0 "$work/fw/bootloader.bin" 0x8000 "$work/fw/partition_table.bin" "$otadata" "$work/fw/ota_data.bin"
            "$ota_0" "$work/fw/app.bin" "${images[@]}")
        if [ -n "$wifi_ssid" ]; then
            factory_wifi_image "$layout"
            images+=("$(partition nvs "$layout" | cut -d' ' -f1)" "$work/nvs.bin")
        fi
        erase=(--erase-all)
    fi

    wait_for_port
    python -m esptool --chip "$SYSMAKER_CHIP" -p "$port" --after watchdog-reset write-flash "${erase[@]}" "${images[@]}" > "$work/flash.log" 2>&1 ||
        fail "Couldn't write to the board:"$'\n'"$(tail -3 "$work/flash.log")"
    board_held=''

    [ -z "$note" ] || echo "$note"
    if [ -n "$full" ]; then
        echo "Erased and programmed $device_id ($revision, $channel channel): firmware $firmware_version, MQTT certificate $certificate_serial${wifi_ssid:+, factory network \"$wifi_ssid\"}."
        echo "It's restarting; once online, the portal updates its firmware if its channel requires."
    else
        echo "Wrote $device_id's factory data ($revision, $channel channel) with MQTT certificate $certificate_serial. It's restarting."
    fi
    echo "Label: $(json_field "$device" label_url)"
}

# Prints "<offset> <size>" of a partition, from a partition table CSV, with the
# size in hex (gen_esp32part.py writes sizes like 24K).
partition() {
    awk -F, -v name="$1" '{ gsub(/[[:space:]]/, "") } $1 == name {
        size = $5
        if (size ~ /[Kk]$/) size = sprintf("0x%x", substr(size, 1, length(size) - 1) * 1024)
        else if (size ~ /[Mm]$/) size = sprintf("0x%x", substr(size, 1, length(size) - 1) * 1048576)
        print $4, size
        exit
    }' "$2"
}

# Fails unless version $1 is $MIN_FIRMWARE or newer.
require_min_firmware() {
    [[ $1 =~ ^[0-9]{1,4}\.[0-9]{1,4}\.[0-9]{1,4}$ ]] ||
        fail "Firmware version \"$1\" isn't MAJOR.MINOR.PATCH, so it can't be checked against $MIN_FIRMWARE."
    [ "$(printf '%s
' "$MIN_FIRMWARE" "$1" | sort -V | head -1)" = "$MIN_FIRMWARE" ] ||
        fail "Firmware $1 is older than $MIN_FIRMWARE, which boards need now (it speaks the retired MQTT topics). Use $MIN_FIRMWARE or newer."
}

# The version of a build folder (from its project_description.json), or "?".
build_version() {
    "$PY" -c 'import json, sys; print(json.load(open(sys.argv[1]))["project_version"])' "$1/project_description.json" 2> /dev/null || echo '?'
}

# Puts the firmware to flash in $work/fw: bootloader.bin, partition_table.bin,
# ota_data.bin, app.bin. From --firmware-dir (a build folder), or a release:
# --firmware's, the board's channel minimum, or the product's newest. Release
# files are checked against their SHA-256 in the portal.
fetch_firmware() {
    mkdir -p "$work/fw"
    if [ -n "$firmware_dir" ]; then
        local name source
        for name in bootloader:bootloader/bootloader.bin partition_table:partition_table/partition-table.bin \
            ota_data:ota_data_initial.bin "app:$SYSMAKER_PROJECT_NAME.bin"; do
            source="$firmware_dir/${name#*:}"
            [ -f "$source" ] || fail "$source is missing; build the firmware first (idf.py build)."
            cp "$source" "$work/fw/${name%%:*}.bin"
        done
        local built
        built=$(build_version "$firmware_dir")
        require_min_firmware "$built"
        firmware_version="$built (local build)"
        return
    fi

    local product channel version=$firmware_arg
    product=$(json_field "$device" product)
    channel=$(json_field "$device" channel)
    if [ -z "$version" ]; then
        api GET "/products/$product/minimum-firmware"
        version=$("$PY" -c 'import json, sys
print(next((m["version"] for m in json.loads(sys.argv[1]).get("data", []) if m["channel"] == sys.argv[2]), ""))' "$body" "$channel")
    fi
    if [ -z "$version" ]; then
        api GET "/products/$product/firmware-releases"
        version=$(json_field "$body" data.0.version)
    fi
    [ -n "$version" ] || fail "$product has no firmware releases yet: publish one (tools/publish_firmware.sh), or use --firmware-dir build."
    require_min_firmware "$version"

    api GET "/products/$product/firmware-releases/$version"
    case "$status" in
        200) ;;
        404) fail "$product has no release $version." ;;
        *) fail "$(api_errors "$body")" ;;
    esac
    local file url sha
    for file in bootloader partition_table ota_data app; do
        url=$(json_field "$body" "data.files.$file.url")
        sha=$(json_field "$body" "data.files.$file.sha256")
        [ -n "$url" ] || fail "Release $version has no $file file, so it can't be used for factory programming."
        curl -fsS -o "$work/fw/$file.bin" "$url" || fail "Couldn't download $url."
        [ "$(sha256sum "$work/fw/$file.bin" | cut -d' ' -f1)" = "$sha" ] || fail "$url doesn't match release $version's SHA-256."
    done
    firmware_version=$version
}

# $work/nvs.bin: an NVS image for the nvs partition holding the factory
# network (namespace factory_wifi, main/factory_wifi.cpp).
factory_wifi_image() {
    local layout=$1 size
    size=$(partition nvs "$layout" | cut -d' ' -f2)
    [ -n "$size" ] || fail "The partition table has no nvs partition."
    python - "$work/wifi.csv" "$wifi_ssid" "$wifi_password" <<'PY'
import csv, sys
path, ssid, password = sys.argv[1:]
rows = [("key", "type", "encoding", "value"), ("factory_wifi", "namespace", "", ""), ("ssid", "data", "string", ssid)]
if password:
    rows.append(("pass", "data", "string", password))
with open(path, "w", newline="") as f:
    csv.writer(f).writerows(rows)
PY
    python -m esp_idf_nvs_partition_gen generate "$work/wifi.csv" "$work/nvs.bin" "$size" > /dev/null ||
        fail "Couldn't build the factory network image."
}

# Makes a new EC P-256 key for the board in $work, has the portal sign it for
# MQTT (POST /devices/{id}/certificates; the board's earlier certificates are
# revoked), and leaves mqtt.key and mqtt.crt in $work.
issue_certificate() {
    local device_id=$1
    (umask 077 && openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:P-256 -out "$work/mqtt.key" 2> /dev/null) ||
        fail "Couldn't make a key (openssl)."
    openssl req -new -key "$work/mqtt.key" -subj "/CN=$device_id" -out "$work/mqtt.csr" 2> /dev/null ||
        fail "Couldn't make the certificate request (openssl)."

    api POST "/devices/$device_id/certificates" "$(json_object "csr=$(cat "$work/mqtt.csr")")"
    [ "$status" = 201 ] || fail "The portal didn't issue a certificate:"$'\n'"$(api_errors "$body")"
    json_field "$body" data.certificate > "$work/mqtt.crt"
    certificate_serial=$(json_field "$body" data.serial)
}

# Notes where the board's record differs from what was asked for; the portal's
# values are the ones written.
note_differences() {
    local wanted_revision=$1 wanted_channel=$2 id revision channel
    id=$(json_field "$device" device_id)
    revision=$(json_field "$device" hardware_revision)
    channel=$(json_field "$device" channel)
    if [ -n "$wanted_revision" ] && [ "$wanted_revision" != "$revision" ]; then
        note+=$'\n'"The portal has it as $revision, so that's what gets written. To change it: tools/provision.sh --set-hw-rev \"$wanted_revision\""
    fi
    if [ -n "$wanted_channel" ] && [ "$wanted_channel" != "$channel" ]; then
        note+=$'\n'"The portal has it on the $channel channel, so that's what gets written. Change it on $id's page in the admin, then run this again."
    fi
}

# --- Commands -----------------------------------------------------------------

provision_product() {
    local product=$1 revision=$2 channel=$3 channel_given=$4
    read_mac
    find_board
    if [ -n "$device" ]; then
        [ "$(json_field "$device" product)" = "$product" ] ||
            fail "This board already has $(json_field "$device" device_id), which is another product."
        note="This board already has $(json_field "$device" device_id)."
        note_differences "$revision" "${channel_given:+$channel}"
    else
        api POST "/products/$product/devices" "$(json_object "chip_mac=$mac" "channel=$channel" "hardware_revision=$revision")"
        case "$status" in
            201) note="New device ID $(json_field "$body" data.device_id)." ;;
            200) note="Took the reserved ID $(json_field "$body" data.device_id); if its label is printed, that's the one for this board." ;;
            404) fail "There's no product $product in the portal." ;;
            *) fail_api "$product" ;;
        esac
        device=$(json_field "$body" data)
    fi
    write_factory_data
}

provision_device() {
    local device_id=$1 revision=$2 state
    read_mac
    find_board
    if [ -n "$device" ]; then
        [ "$(json_field "$device" device_id)" = "$device_id" ] ||
            fail "This board already has $(json_field "$device" device_id), so it can't take $device_id too."
        note="This board already has $device_id."
        note_differences "$revision" ''
    else
        api GET "/devices/$device_id"
        case "$status" in
            200) ;;
            404) fail "$device_id isn't in the portal. Reserve IDs on the product's page in the admin first." ;;
            *) fail "$(api_errors "$body")" ;;
        esac
        state=$(json_field "$body" data.status)
        case "$state" in
            reserved) ;;
            provisioned) fail "$device_id isn't free: it's on the board with chip MAC $(json_field "$body" data.chip_mac)." ;;
            *) fail "$device_id isn't free: it's $state." ;;
        esac
        api POST "/devices/$device_id/provisioning" "$(json_object "chip_mac=$mac" "hardware_revision=$revision")"
        [ "$status" = 200 ] || fail_api "${device_id%%-*}"
        device=$(json_field "$body" data)
    fi
    write_factory_data
}

set_hw_rev() {
    local revision=$1 id current
    read_mac
    find_board
    [ -n "$device" ] || fail "This board has no device ID yet. Give it one first: tools/provision.sh --product <code>"
    id=$(json_field "$device" device_id)
    current=$(json_field "$device" hardware_revision)
    if [ "$current" = "$revision" ]; then
        note="$id is already $revision in the portal."
    else
        api PATCH "/devices/$id" "$(json_object "hardware_revision=$revision")"
        [ "$status" = 200 ] || fail_api "$(json_field "$device" product)"
        device=$(json_field "$body" data)
        note="Changed $id from $current to $revision in the portal."
    fi
    write_factory_data
}

# --- Arguments ----------------------------------------------------------------

needs_value() {
    [ $# -ge 2 ] && [ -n "$2" ] || fail "$1 needs a value."
}

main() {
    local product='' device_arg='' revision='' new_revision='' channel=production channel_given='' identity_only=''
    case "${1:-}" in
        login) login; return ;;
        logout) logout; return ;;
        '' | -h | --help) usage ;;
    esac
    while [ $# -gt 0 ]; do
        case "$1" in
            --product) needs_value "$@"; product=$2; shift 2 ;;
            --device) needs_value "$@"; device_arg=$2; shift 2 ;;
            --hw-rev) needs_value "$@"; revision=$2; shift 2 ;;
            --set-hw-rev) needs_value "$@"; new_revision=$2; shift 2 ;;
            --channel) needs_value "$@"; channel=$2; channel_given=1; shift 2 ;;
            --firmware) needs_value "$@"; firmware_arg=$2; shift 2 ;;
            --firmware-dir) needs_value "$@"; firmware_dir=$2; shift 2 ;;
            --wifi) needs_value "$@"; wifi_ssid=$2; shift 2 ;;
            --identity-only) identity_only=1; shift ;;
            --port) needs_value "$@"; port=$2; shift 2 ;;
            -h | --help) usage ;;
            -*) echo "Unknown option $1" >&2; usage ;;
            *)
                # The older form: provision.sh HNUM "rev 1", provision.sh --device HNUM-3 "rev 1".
                if [ -z "$product" ] && [ -z "$device_arg" ] && [ -z "$new_revision" ]; then
                    product=$1
                elif [ -z "$revision" ]; then
                    revision=$1
                else
                    usage
                fi
                shift
                ;;
        esac
    done

    local modes=0
    [ -z "$product" ] || modes=$((modes + 1))
    [ -z "$device_arg" ] || modes=$((modes + 1))
    [ -z "$new_revision" ] || modes=$((modes + 1))
    [ "$modes" = 1 ] || fail "Use one of --product, --device or --set-hw-rev (tools/provision.sh --help)."
    [[ $channel =~ ^[a-z][a-z0-9-]{1,39}$ ]] || fail "\"$channel\" isn't a channel name (lower case, e.g. production)."
    if [ -n "$channel_given" ] && [ -z "$product" ]; then
        fail "--channel goes with --product; a reserved ID keeps the channel it was reserved on."
    fi
    if [ -n "$new_revision" ] && [ -n "$revision" ]; then
        fail "--set-hw-rev already names the revision."
    fi

    # --product and --device program the whole board, unless --identity-only.
    if [ -z "$new_revision" ] && [ -z "$identity_only" ]; then
        full=1
    elif [ -n "$firmware_arg$firmware_dir$wifi_ssid" ]; then
        fail "--firmware, --firmware-dir and --wifi go with factory programming (--product or --device, without --identity-only)."
    fi
    if [ -n "$firmware_arg" ] && [ -n "$firmware_dir" ]; then
        fail "Use --firmware or --firmware-dir, not both."
    fi
    if [ -n "$firmware_arg" ] && ! [[ $firmware_arg =~ ^[0-9]{1,4}\.[0-9]{1,4}\.[0-9]{1,4}$ ]]; then
        fail "\"$firmware_arg\" isn't a version (MAJOR.MINOR.PATCH)."
    fi
    # Checked again once the firmware is known (the channel minimum or the newest release).
    [ -z "$firmware_arg" ] || require_min_firmware "$firmware_arg"
    if [ -n "$firmware_dir" ]; then
        [ -d "$firmware_dir" ] || fail "There's no folder $firmware_dir (relative paths start at the project folder)."
        firmware_dir=$(readlink -f "$firmware_dir")
        require_min_firmware "$(build_version "$firmware_dir")"
    fi
    if [ -n "$wifi_ssid" ]; then
        [ ${#wifi_ssid} -le 32 ] || fail "A Wi-Fi network name is up to 32 characters."
        if [ -n "${FACTORY_WIFI_PASSWORD+set}" ]; then
            wifi_password=$FACTORY_WIFI_PASSWORD
        else
            read -rsp "Password for \"$wifi_ssid\" (empty for an open network): " wifi_password
            echo
        fi
        [ -z "$wifi_password" ] || { [ ${#wifi_password} -ge 8 ] && [ ${#wifi_password} -le 64 ]; } ||
            fail "Wi-Fi passwords are 8 to 64 characters."
    fi

    command -v idf.py > /dev/null || fail "Activate ESP-IDF first: source ~/.espressif/tools/activate_idf_v6.1.1.sh"
    [ -f "$TOKEN_FILE" ] || fail "Sign in first: tools/provision.sh login"

    if [ -n "$product" ]; then
        product=$(tr '[:lower:]' '[:upper:]' <<< "$product")
        [[ $product =~ ^[A-Z]{2,4}$ ]] || fail "\"$product\" isn't a product code (2 to 4 letters, e.g. HNUM)."
        provision_product "$product" "$revision" "$channel" "$channel_given"
    elif [ -n "$device_arg" ]; then
        local device_id
        device_id=$(full_device_id "$device_arg") || exit 1
        provision_device "$device_id" "$revision"
    else
        set_hw_rev "$new_revision"
    fi
}

main "$@"
