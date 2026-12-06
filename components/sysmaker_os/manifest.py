#!/usr/bin/env python3
"""Checks a SysMaker device's manifest and writes it minified, for the build to
embed (sysmaker_manifest() in project_include.cmake).

    manifest.py main/manifest.json build/.../sysmaker_manifest.json

Only the basics are checked here: valid JSON, an object, "manifest": 1, at most
16 KB. The portal checks the rest when a board sends it (App\\Manifests\\ManifestSchema
in the platform) and shows what is wrong on the device's page.
"""
import json
import sys

MAX_BYTES = 16384


def main(source: str, output: str) -> None:
    try:
        with open(source, encoding="utf-8") as file:
            manifest = json.load(file)
    except (OSError, ValueError) as error:
        sys.exit(f"{source}: not a valid JSON file ({error})")
    if not isinstance(manifest, dict):
        sys.exit(f"{source}: a manifest is a JSON object")
    version = manifest.get("manifest")
    if type(version) is not int or version != 1:
        sys.exit(f'{source}: "manifest" must be 1 (the version of the format)')
    text = json.dumps(manifest, ensure_ascii=False, separators=(",", ":"))
    size = len(text.encode("utf-8"))
    if size > MAX_BYTES:
        sys.exit(f"{source}: {size} bytes minified; a manifest is at most {MAX_BYTES}")
    with open(output, "w", encoding="utf-8", newline="\n") as file:
        file.write(text)


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit("usage: manifest.py MANIFEST.json OUTPUT.json")
    main(sys.argv[1], sys.argv[2])
