#!/usr/bin/env python3
"""Checks a SysMaker device's manifest (format 1 or 2) and writes it minified,
for the build to embed.

    manifest.py main/manifest.json build/.../sysmaker_manifest.json
        ESP-IDF: sysmaker_manifest() in project_include.cmake runs this.
    manifest.py main/manifest.json --header src/manifest.h [--name kManifest]
        Arduino, PlatformIO, the host port: a header with the manifest as a
        C++ string, for Device::manifest.

Checked here: valid JSON, an object, "manifest": 1 or 2, at most 16 KB
minified, and in format 2 the top-level keys, "definition", and the names
SysMaker OS keeps for itself (its commands, telemetry fields and event codes),
which the board would never pass to the device's code. "$schema" (an editor's
hint) is dropped. The portal checks the rest when a board sends its manifest
(App\\Manifests\\ManifestSchema in the platform) and shows what is wrong on the
device's page; format 2 is described in the platform's docs/messages-v2.md.
"""
import json
import re
import sys

MAX_BYTES = 16384

FORMAT_2_KEYS = {"manifest", "definition", "enums", "commands", "state", "telemetry", "events", "app"}
OS_COMMANDS = {"restart", "identify", "crash", "bluetooth_forget", "firmware", "config"}
OS_TELEMETRY = {"uptime", "rssi", "heap", "heap_min", "psram", "temperature"}
# Format 2 also keeps the names the board's status uses.
OS_TELEMETRY_2 = OS_TELEMETRY | {"firmware", "os", "hardware", "ip", "reset", "bluetooth", "ts"}
OS_EVENTS = {"online", "offline", "ip_changed", "button.wifi_reset"}
OS_EVENT_PREFIXES = ("boot.", "crash.", "device.", "firmware.", "memory.", "offline.", "setup.", "wifi.",
                     "bluetooth.", "ota.", "os.", "sysmaker.")
NAME = re.compile(r"^[a-z][a-z0-9_]{0,29}$")


def problems_of_format_2(manifest: dict) -> list:
    problems = []
    for key in manifest:
        if key not in FORMAT_2_KEYS:
            problems.append(f'unknown key "{key}"')
    definition = manifest.get("definition")
    if definition is not None and (type(definition) is not int or definition < 1):
        problems.append('"definition" must be a whole number of 1 or more')
    for section, reserved in (("commands", OS_COMMANDS), ("telemetry", OS_TELEMETRY_2)):
        entries = manifest.get(section, {})
        if not isinstance(entries, dict):
            problems.append(f'"{section}" must be an object')
            continue
        for name, entry in entries.items():
            if name in reserved:
                problems.append(f'{section} "{name}" is SysMaker OS\'s own')
            elif not NAME.match(name):
                problems.append(f'{section} "{name}": names are a-z, 0-9 and _, starting with a letter, at most 30')
            if section == "commands" and isinstance(entry, dict) and "portal" in entry:
                problems.append(f'commands "{name}": "portal" belongs in a product definition, not a board\'s manifest')
    events = manifest.get("events", {})
    if not isinstance(events, dict):
        problems.append('"events" must be an object')
    else:
        for code in events:
            if code in OS_EVENTS or code.startswith(OS_EVENT_PREFIXES):
                problems.append(f'events "{code}" is SysMaker OS\'s or the platform\'s own')
    return problems


def load(source: str) -> dict:
    try:
        with open(source, encoding="utf-8") as file:
            manifest = json.load(file)
    except (OSError, ValueError) as error:
        sys.exit(f"{source}: not a valid JSON file ({error})")
    if not isinstance(manifest, dict):
        sys.exit(f"{source}: a manifest is a JSON object")
    manifest.pop("$schema", None)
    version = manifest.get("manifest")
    if type(version) is not int or version not in (1, 2):
        sys.exit(f'{source}: "manifest" must be 1 or 2 (the version of the format)')
    if version == 2:
        problems = problems_of_format_2(manifest)
        if problems:
            sys.exit(f"{source}: " + "; ".join(problems))
    return manifest


def minified(source: str, manifest: dict) -> str:
    text = json.dumps(manifest, ensure_ascii=False, separators=(",", ":"))
    size = len(text.encode("utf-8"))
    if size > MAX_BYTES:
        sys.exit(f"{source}: {size} bytes minified; a manifest is at most {MAX_BYTES}")
    return text


def c_string(text: str) -> str:
    """The UTF-8 bytes as C string literals, about 100 bytes a line."""
    pieces = []
    for byte in text.encode("utf-8"):
        if byte in (0x22, 0x5C):  # " and \
            pieces.append("\\" + chr(byte))
        elif 0x20 <= byte < 0x7F and byte != 0x3F:  # printable; not ? (trigraphs)
            pieces.append(chr(byte))
        else:
            pieces.append(f"\\{byte:03o}")  # octal: never runs into the next character
    lines, line = [], ""
    for piece in pieces:
        if len(line) + len(piece) > 100:
            lines.append(line)
            line = ""
        line += piece
    lines.append(line)
    return "\n".join(f'    "{line}"' for line in lines)


def write_header(source: str, text: str, output: str, name: str) -> None:
    if not re.match(r"^[A-Za-z_][A-Za-z0-9_]*$", name):
        sys.exit(f"--name {name}: not a C++ name")
    with open(output, "w", encoding="utf-8", newline="\n") as file:
        file.write(f"// The device's manifest, from {source.replace(chr(92), '/')} by SysMaker OS's\n"
                   f"// manifest.py --header. Don't edit: run it again after changing the manifest.\n"
                   f"#pragma once\n\n"
                   f"static const char {name}[] =\n{c_string(text)};\n")


def main(argv: list) -> None:
    if len(argv) == 3 and not argv[2].startswith("--"):
        source, output = argv[1], argv[2]
        text = minified(source, load(source))
        with open(output, "w", encoding="utf-8", newline="\n") as file:
            file.write(text)
        return
    if len(argv) in (4, 6) and argv[2] == "--header" and (len(argv) == 4 or argv[4] == "--name"):
        source, output = argv[1], argv[3]
        name = argv[5] if len(argv) == 6 else "kManifest"
        write_header(source, minified(source, load(source)), output, name)
        return
    sys.exit("usage: manifest.py MANIFEST.json OUTPUT.json\n"
             "       manifest.py MANIFEST.json --header OUTPUT.h [--name kManifest]")


if __name__ == "__main__":
    main(sys.argv)
