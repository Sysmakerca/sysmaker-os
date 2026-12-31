#pragma once

// SysMaker OS: the part of every SysMaker device's firmware that isn't the
// device. It loads the board's identity (factory data from tools/provision.sh),
// joins Wi-Fi (or opens the setup network and page), talks to the SysMaker
// portal over MQTT (events, telemetry, debug log, crash reports, settings,
// commands, the device's state), lets paired phones control the board over
// Bluetooth, installs the firmware the portal sends, and serves the board's
// status page.
//
// SysMaker OS 1.x's device API, kept in 2.0 so 1.x devices build unchanged
// (ESP-IDF only). New code uses sysmaker/sysmaker.h (Device, on_command,
// state::set, telemetry::add, events::raise, the hardware layer), which has no
// ESP-IDF or cJSON types and works on every port. Both can be mixed: App's
// hooks are registered through the new API.
//
// A device's firmware fills an App with its hooks and calls sysmaker::start()
// from app_main. Every hook is optional. To tell the portal something, it uses
// event_raise() (sysmaker/events.h); for its own debug readings,
// debug_report() (sysmaker/debug_log.h); when its state changes,
// state_changed() (sysmaker/os.h).

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cJSON.h"
#include "sysmaker/os.h"

namespace sysmaker {

// One row of the board's status page: a label and its value (plain text; the
// OS escapes it).
using PageRow = std::pair<std::string, std::string>;

struct App {
    // What the board is, for its status page, setup page and mDNS name, e.g.
    // "House number".
    const char *name = "SysMaker device";

    // Runs once, after NVS, the board's identity and its saved settings are
    // loaded and before Bluetooth and the network start: start the device's
    // own drivers and tasks here.
    void (*start)() = nullptr;

    // A command the OS doesn't handle itself, e.g. "display": from the portal
    // (sysmaker/<code>/<id>/cmd/<name>) or from a paired phone over Bluetooth;
    // both come through the same path, and the payload is the same JSON text.
    // `retained` is the broker's kept copy, which arrives on every connect (a
    // wanted state, not a one-off); always false from Bluetooth. Returns whether
    // the device knows the command. Runs on the MQTT client's task or the
    // Bluetooth host's: be quick.
    bool (*command)(std::string_view name, std::string_view payload, bool retained) = nullptr;

    // identify, from the portal or a phone, and when a short BOOT press opens
    // Bluetooth pairing: make the board easy to find (flash its LEDs, beep, ...).
    void (*identify)() = nullptr;

    // Adds the device's own state to a JSON object, e.g. "display": {...}: in
    // every "online" event's data, and on its own as the device's state (the
    // retained .../state topic and the Bluetooth state characteristic, see
    // state_changed()).
    void (*status)(cJSON *data) = nullptr;

    // The device's own telemetry fields, ending with nullptr, e.g.
    // {"lux", "battery", nullptr}. They are offered to the portal next to the
    // OS's (uptime, rssi, heap, heap_min, psram, temperature); at most 26.
    const char *const *telemetry_fields = nullptr;

    // Adds the values of the device's telemetry fields to a telemetry message;
    // `wanted(field)` says whether the portal asked for that field.
    void (*telemetry)(cJSON *telemetry, bool (*wanted)(const char *field)) = nullptr;

    // Rows the device adds to the board's status page.
    void (*page)(std::vector<PageRow> &rows) = nullptr;

    // What the device does, as JSON text: its commands and their fields, the
    // state it reports, its telemetry fields and the SysMaker app's controls
    // (README.md, "The manifest"). sysmaker_manifest(manifest.json) in
    // main/CMakeLists.txt checks and embeds main/manifest.json:
    //   extern const char kManifest[] asm("_binary_sysmaker_manifest_json_start");
    //   app.manifest = kManifest;
    // The OS sends it to the portal on every connect, so the portal, its
    // console and the app offer what the running firmware does. nullptr: the
    // device says nothing (the portal may know its product's).
    const char *manifest = nullptr;
};

// Starts SysMaker OS with the device's hooks. Call once, from app_main; it
// returns once everything runs. `app` must stay alive (make it static). The
// OS's settings (hostname, setup network, ...) come from menuconfig, as in 1.x.
// version() and state_changed() are in sysmaker/os.h.
void start(const App &app);

// The device's hooks (an empty App before start()).
const App &app();

}  // namespace sysmaker
