#!/usr/bin/env bash
# Builds the firmware and publishes it as a release the SysMaker portal can send
# to boards:
#   https://fw.sysmakerca.com/<SYSMAKER_FIRMWARE_PATH>/releases/<version>/
#     <SYSMAKER_PROJECT_NAME>.bin   what boards download (cmd/firmware)
#     bootloader.bin, partition-table.bin, ota_data_initial.bin
#                                 for factory programming (tools/provision.sh)
# then registers it with the portal (POST /v1/products/<SYSMAKER_PRODUCT>/firmware-releases),
# and uploads the build's ELF there (POST …/firmware-releases/<version>/elf;
# kept private, never on the firmware site), which turns boards' crash reports
# into functions and source lines. Re-running uploads the ELF again.
#
# Publishing installs nothing. Afterwards, in the admin (or the API): assign the
# release to a few boards, watch them update, then make it the channel's
# minimum for the rest.
#
# Usage, in WSL with ESP-IDF activated (source ~/.espressif/tools/activate_idf_v6.1.1.sh),
# signed in with tools/provision.sh login:
#   1. bump version.txt (e.g. 0.5.0 -> 0.5.1); a published version is never replaced
#   2. tools/publish_firmware.sh [--notes "What changed"]   (the device's wrapper; its
#      sysmaker.conf names the product, the firmware site path and the project)
#
# Uploads over SFTP with the computer's OpenSSH for Windows (sftp.exe/scp.exe
# through WSL interop, which hold the key), to the SSH host SYSMAKER_UPLOAD_HOST:
# by default the alias sysmaker-fw (README, "Uploading firmware releases"). That
# account can only write <SYSMAKER_FIRMWARE_PATH>/releases/ on the firmware site;
# its paths are the site's, as in the URLs.
set -euo pipefail

# The device project: the folder with sysmaker.conf (SYSMAKER_PROJECT_DIR, which
# the device's tools/ wrappers set; else the current folder).
PROJECT_DIR=${SYSMAKER_PROJECT_DIR:-$PWD}
[ -f "$PROJECT_DIR/sysmaker.conf" ] || { echo "No sysmaker.conf in $PROJECT_DIR: run this from the device's project folder (or its tools/ wrapper)." >&2; exit 1; }
# shellcheck source=/dev/null
. "$PROJECT_DIR/sysmaker.conf"
: "${SYSMAKER_PRODUCT:?sysmaker.conf must set SYSMAKER_PRODUCT}" "${SYSMAKER_FIRMWARE_PATH:?sysmaker.conf must set SYSMAKER_FIRMWARE_PATH}" "${SYSMAKER_PROJECT_NAME:?sysmaker.conf must set SYSMAKER_PROJECT_NAME}"
[[ $SYSMAKER_FIRMWARE_PATH =~ ^[A-Za-z0-9][A-Za-z0-9._/-]*$ ]] || { echo "SYSMAKER_FIRMWARE_PATH must be letters, digits, '.', '_', '-' and '/', not \"$SYSMAKER_FIRMWARE_PATH\"." >&2; exit 1; }
SYSMAKER_CHIP=${SYSMAKER_CHIP:-esp32s3}
PRODUCT=$SYSMAKER_PRODUCT
APP=$SYSMAKER_PROJECT_NAME
API=${SYSMAKER_API:-https://api.sysmakerca.com/v1}
TOKEN_FILE=${XDG_CONFIG_HOME:-$HOME/.config}/sysmaker/token
UPLOAD_HOST=${SYSMAKER_UPLOAD_HOST:-sysmaker-fw}
REMOTE=$SYSMAKER_FIRMWARE_PATH/releases
BASE_URL=https://fw.sysmakerca.com/$SYSMAKER_FIRMWARE_PATH/releases

notes=''
while [ $# -gt 0 ]; do
    case "$1" in
        --notes) notes=${2:-}; shift 2 ;;
        *) echo "Usage: $0 [--notes \"What changed\"]" >&2; exit 2 ;;
    esac
done

cd "$PROJECT_DIR"
command -v idf.py > /dev/null || { echo "Activate ESP-IDF first: source ~/.espressif/tools/activate_idf_v6.1.1.sh" >&2; exit 1; }
[ -f "$TOKEN_FILE" ] || { echo "Sign in first: tools/provision.sh login" >&2; exit 1; }
# ssh -G prints the alias itself as the host name when no "Host" block defines it.
if [ "$UPLOAD_HOST" = sysmaker-fw ] && ssh.exe -G sysmaker-fw 2> /dev/null | tr -d '\r' | grep -qx 'hostname sysmaker-fw'; then
    echo "Add the SSH alias sysmaker-fw first (README, \"Uploading firmware releases\")." >&2; exit 1
fi
version=$(tr -d '[:space:]' < version.txt)
[[ $version =~ ^[0-9]{1,4}\.[0-9]{1,4}\.[0-9]{1,4}$ ]] || { echo "version.txt must be MAJOR.MINOR.PATCH, not \"$version\"." >&2; exit 1; }

idf.py build > /tmp/publish-build.log 2>&1 || { tail -20 /tmp/publish-build.log; exit 1; }
built=$(python -c 'import json; print(json.load(open("build/project_description.json"))["project_version"])')
[ "$built" = "$version" ] || { echo "The build says $built, version.txt says $version; run idf.py reconfigure." >&2; exit 1; }

# release file name => build file
declare -A files=(
    ["$APP.bin"]="build/$APP.bin"
    [bootloader.bin]=build/bootloader/bootloader.bin
    [partition-table.bin]=build/partition_table/partition-table.bin
    [ota_data_initial.bin]=build/ota_data_initial.bin
)
sha() { sha256sum "$1" | cut -d' ' -f1; }
# Runs the SFTP commands on stdin; it stops at the first that fails, unless it starts with "-".
sftp_run() { sftp.exe -q -b - "$UPLOAD_HOST" > /dev/null; }
# Says which file the public URLs serve differently from the build, if any.
public_differs() {
    local name
    for name in "${!files[@]}"; do
        [ "$(curl -fsS "$BASE_URL/$version/$name" | sha256sum | cut -d' ' -f1)" = "$(sha "${files[$name]}")" ] ||
            { echo "$BASE_URL/$version/$name"; return 0; }
    done
    return 1
}

# A version is published once. Re-running with the same build only registers it.
found=$(curl -sS -o /dev/null -w '%{http_code}' "$BASE_URL/$version/$APP.bin") || { echo "Can't reach $BASE_URL." >&2; exit 1; }
case "$found" in
    200)
        if public_differs > /dev/null; then
            echo "Version $version is already published, from another build. Bump version.txt." >&2; exit 1
        fi
        echo "Version $version is already uploaded; registering it." ;;
    404)
        staging="$REMOTE/.uploading-$version"
        if ! printf 'mkdir %s\n' "$staging" | sftp_run 2> /dev/null; then
            # Left by an upload that stopped half-way (if the host can't be reached, this fails too, and says why).
            printf -- '-rm %s/*\n-rmdir %s\nmkdir %s\n' "$staging" "$staging" "$staging" | sftp_run
        fi
        for name in "${!files[@]}"; do
            scp.exe -q "$(wslpath -w "${files[$name]}")" "$UPLOAD_HOST:$staging/$name" < /dev/null
        done
        # Appears all at once, never half-uploaded. Refused if the version is there by now.
        printf 'rename %s %s\n' "$staging" "$REMOTE/$version" | sftp_run ||
            { echo "Couldn't put $staging in place as $REMOTE/$version." >&2; exit 1; } ;;
    *) echo "$BASE_URL/$version/$APP.bin answered $found." >&2; exit 1 ;;
esac

# What the public URLs serve must be the build.
if differs=$(public_differs); then
    echo "$differs doesn't match the build." >&2; exit 1
fi

body=$(python - "$APP.bin" "$version" "$notes" "$BASE_URL/$version" \
    "$(sha "build/$APP.bin")" "$(stat -c %s "build/$APP.bin")" \
    "$(sha build/bootloader/bootloader.bin)" "$(stat -c %s build/bootloader/bootloader.bin)" \
    "$(sha build/partition_table/partition-table.bin)" "$(stat -c %s build/partition_table/partition-table.bin)" \
    "$(sha build/ota_data_initial.bin)" "$(stat -c %s build/ota_data_initial.bin)" <<'PY'
import json, sys
app_name, version, notes, base, app_sha, app_size, boot_sha, boot_size, part_sha, part_size, ota_sha, ota_size = sys.argv[1:]
file = lambda name, sha, size: {"url": f"{base}/{name}", "size": int(size), "sha256": sha}
print(json.dumps({
    "version": version,
    "notes": notes or None,
    "files": {
        "app": file(app_name, app_sha, app_size),
        "bootloader": file("bootloader.bin", boot_sha, boot_size),
        "partition_table": file("partition-table.bin", part_sha, part_size),
        "ota_data": file("ota_data_initial.bin", ota_sha, ota_size),
    },
}))
PY
)
out=$(printf '%s' "$body" | curl -sS -X POST "$API/products/$PRODUCT/firmware-releases" \
    -H 'Accept: application/json' -H 'Content-Type: application/json' \
    -H @<(printf 'Authorization: Bearer %s\n' "$(cat "$TOKEN_FILE")") \
    --data-binary @- -w '\n%{http_code}')
status=${out##*$'\n'}
case "$status" in
    201) echo "Published and registered $PRODUCT $version: $BASE_URL/$version/" ;;
    422) grep -q 'version has already been taken' <<< "$out" && echo "$PRODUCT $version was registered already." ||
             { echo "The portal refused the release: ${out%$'\n'*}" >&2; exit 1; } ;;
    401) echo "The sign-in has expired. Sign in again: tools/provision.sh login" >&2; exit 1 ;;
    *) echo "The portal answered $status: ${out%$'\n'*}" >&2; exit 1 ;;
esac

# The ELF, signed in the same way. It must be this build's: crash reports name
# the build by its ELF's SHA-256.
elf="build/$APP.elf"
[ -f "$elf" ] || { echo "$elf is missing; the build didn't make it." >&2; exit 1; }
out=$(curl -sS -X POST "$API/products/$PRODUCT/firmware-releases/$version/elf" \
    -H 'Accept: application/json' \
    -H @<(printf 'Authorization: Bearer %s\n' "$(cat "$TOKEN_FILE")") \
    -F "elf=@$elf" -w '\n%{http_code}')
status=${out##*$'\n'}
case "$status" in
    200 | 201) echo "Uploaded the ELF ($(stat -c %s "$elf") bytes, SHA-256 $(sha "$elf" | cut -c1-12)...) for crash reports." ;;
    401) echo "The sign-in has expired. Sign in again (tools/provision.sh login), then run this again to upload the ELF." >&2; exit 1 ;;
    *) echo "The portal didn't take the ELF ($status): ${out%$'\n'*}"$'\n'"The release is registered; run this again to retry the upload." >&2; exit 1 ;;
esac
echo "Nothing is installed yet: assign it to boards, or make it a channel's minimum."
