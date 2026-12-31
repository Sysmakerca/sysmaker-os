#!/usr/bin/env python3
"""Tests of components/sysmaker_os/manifest.py (run_tests.sh runs them)."""
import json
import os
import subprocess
import sys
import tempfile
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
TOOL = os.path.join(ROOT, "components", "sysmaker_os", "manifest.py")

HOUSE_NUMBER_2 = {
    "manifest": 2,
    "enums": {"pattern": {"label": "Pattern", "options": [{"value": "auto", "label": "Cycle all"}]}},
    "commands": {
        "display": {
            "label": "Display", "audience": "customer", "group": "user", "retained": True,
            "fields": {
                "power": {"type": "boolean", "label": "LEDs on", "default": True},
                "pattern": {"type": "enum", "label": "Pattern", "enum": "pattern", "default": "auto"},
                "colors": {"type": "colors", "label": "Colours", "max_items": 8, "default": [],
                           "when": {"field": "pattern", "in": ["auto"]}},
            },
        }
    },
    "state": {"display": {"command": "display"}},
    "app": [{"control": "toggle", "command": "display", "field": "power", "label": "Lights"}],
}


class ManifestTest(unittest.TestCase):
    def run_tool(self, manifest, *extra):
        with tempfile.TemporaryDirectory() as folder:
            source = os.path.join(folder, "manifest.json")
            with open(source, "w", encoding="utf-8") as file:
                file.write(manifest if isinstance(manifest, str) else json.dumps(manifest, ensure_ascii=False))
            output = os.path.join(folder, "out.h" if extra else "out.json")
            args = [sys.executable, TOOL, source] + ([extra[0], output] + list(extra[1:]) if extra else [output])
            result = subprocess.run(args, capture_output=True, text=True)
            text = None
            if os.path.exists(output):
                with open(output, encoding="utf-8") as file:
                    text = file.read()
            return result.returncode, result.stderr, text

    def test_format_1_as_before(self):
        code, _, text = self.run_tool({"manifest": 1, "commands": {"beep": {"label": "Beep"}}})
        self.assertEqual(code, 0)
        self.assertEqual(text, '{"manifest":1,"commands":{"beep":{"label":"Beep"}}}')

    def test_format_2(self):
        code, error, text = self.run_tool(HOUSE_NUMBER_2)
        self.assertEqual(code, 0, error)
        self.assertEqual(json.loads(text), HOUSE_NUMBER_2)

    def test_schema_hint_is_dropped(self):
        manifest = dict(HOUSE_NUMBER_2, **{"$schema": "https://docs.sysmakerca.com/schemas/messages-2.json"})
        code, _, text = self.run_tool(manifest)
        self.assertEqual(code, 0)
        self.assertNotIn("$schema", text)

    def test_refused(self):
        cases = [
            ({"manifest": 3}, '"manifest" must be 1 or 2'),
            ({"manifest": "2"}, '"manifest" must be 1 or 2'),
            ([1, 2], "a JSON object"),
            ("{nope", "not a valid JSON file"),
            ({"manifest": 2, "colour": {}}, 'unknown key "colour"'),
            ({"manifest": 2, "definition": 0}, '"definition"'),
            ({"manifest": 2, "commands": {"restart": {}}}, 'commands "restart" is SysMaker OS'),
            ({"manifest": 2, "commands": {"Beep": {}}}, "names are a-z"),
            ({"manifest": 2, "commands": {"beep": {"portal": True}}}, '"portal" belongs'),
            ({"manifest": 2, "telemetry": {"rssi": {}}}, 'telemetry "rssi"'),
            ({"manifest": 2, "telemetry": {"ip": {}}}, 'telemetry "ip"'),
            ({"manifest": 2, "events": {"wifi.lost": {}}}, 'events "wifi.lost"'),
            ({"manifest": 2, "events": {"online": {}}}, 'events "online"'),
            ({"manifest": 1, "big": "x" * 17000}, "at most 16384"),
        ]
        for manifest, message in cases:
            code, error, _ = self.run_tool(manifest)
            self.assertNotEqual(code, 0, manifest)
            self.assertIn(message, error)

    def test_header_holds_the_same_text(self):
        manifest = dict(HOUSE_NUMBER_2)
        manifest["commands"] = dict(manifest["commands"], note={"label": 'Says "hi" ?? \\ — 104 ✓'})
        code, error, header = self.run_tool(manifest, "--header", "--name", "kTheManifest")
        self.assertEqual(code, 0, error)
        self.assertIn("static const char kTheManifest[]", header)
        with tempfile.TemporaryDirectory() as folder:
            with open(os.path.join(folder, "manifest.h"), "w", encoding="utf-8") as file:
                file.write(header)
            program = os.path.join(folder, "print.cpp")
            with open(program, "w", encoding="utf-8") as file:
                file.write('#include <cstdio>\n#include "manifest.h"\n'
                           'int main() { fwrite(kTheManifest, 1, sizeof kTheManifest - 1, stdout); }\n')
            binary = os.path.join(folder, "print")
            build = subprocess.run(["c++", "-std=c++17", "-Wall", "-Werror", program, "-o", binary],
                                   capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stderr)
            printed = subprocess.run([binary], capture_output=True).stdout.decode("utf-8")
        self.assertEqual(json.loads(printed), manifest)


if __name__ == "__main__":
    unittest.main(verbosity=1)
