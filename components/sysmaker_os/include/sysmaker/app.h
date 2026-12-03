#pragma once

// SysMaker OS: the part of every SysMaker device's firmware that isn't the
// device. It loads the board's identity (factory data from tools/provision.sh),
// joins Wi-Fi (or opens the setup network and page), talks to the SysMaker
// portal over MQTT (events, telemetry, debug log, crash reports, settings,
// commands), installs the firmware the portal sends, and serves the board's
// status page.
//
// A device's firmware fills an App with its hooks and calls sysmaker::start()
// from app_main. Every hook is optional. To tell the portal something, it uses
// event_raise() (sysmaker/events.h); for its own debug readings,
// debug_report() (sysmaker/debug_log.h).

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cJSON.h"

namespace sysmaker {

// One row of the board's status page: a label and its value (plain text; the
// OS escapes it).
using PageRow = std::pair<std::string, std::string>;

struct App {
    // What the board is, for its status page, setup page and mDNS name, e.g.
    // "House number".
    const char *name = "SysMaker device";

    // Runs once, after NVS, the board's identity and its saved settings are
    // loaded and before the network starts: start the device's own drivers
    // and tasks here.
    void (*start)() = nullptr;

    // A portal command the OS doesn't handle itself (sysmaker/<code>/<id>/cmd/<name>),
    // e.g. "display". `retained` is the broker's kept copy, which arrives on
    // every connect (a wanted state, not a one-off). Returns whether the
    // device knows the command. Runs on the MQTT client's task: be quick.
    bool (*command)(std::string_view name, std::string_view payload, bool retained) = nullptr;

    // cmd/identify: make the board easy to find (flash its LEDs, beep, ...).
    void (*identify)() = nullptr;

    // Adds the device's own state to every "online" event's data, e.g.
    // "display": {...}. The portal keeps it with the board's report.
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
};

// Starts SysMaker OS with the device's hooks. Call once, from app_main; it
// returns once everything runs. `app` must stay alive (make it static).
void start(const App &app);

// The device's hooks (an empty App before start()).
const App &app();

// The SysMaker OS version, e.g. "1.0.0".
const char *version();

}  // namespace sysmaker
