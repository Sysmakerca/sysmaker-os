#pragma once

// SysMaker OS 2.0's public API: what a product's code calls. Plain C++17,
// the same on every port (ESP-IDF, Arduino-ESP32, the host).
//
// The OS is the part of every SysMaker device's firmware that isn't the
// device: the board's identity, Wi-Fi and setup mode, the SysMaker portal over
// MQTT (events, telemetry, debug log, crash reports, settings, commands, the
// device's state), paired phones over Bluetooth, the firmware updates the
// portal sends, and the board's status page. A product fills a Device,
// registers its handlers and calls sysmaker::start().
//
// docs/api.md has a walk-through; docs/architecture.md says how it works.

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sysmaker/json.h"

namespace sysmaker {

// One row of the board's status page: a label and its value (plain text; the
// OS escapes it).
using PageRow = std::pair<std::string, std::string>;

// What a port normally takes from its own configuration (ESP-IDF: the
// CONFIG_NET_* Kconfig options). An empty string or -1 keeps the port's.
struct Options {
    std::string hostname;                // mDNS name and DHCP hostname: http://<hostname>.local
    std::string setup_network_prefix;    // the setup network and Bluetooth name: <prefix>-XXXX
    std::string setup_network_password;  // 8 to 63 characters, or "" for the port's ("open" for none)
    int setup_timeout_minutes = -1;      // setup mode with a saved network restarts after this idle
    int reset_button_gpio = -2;          // BOOT: short press pairs, 5 s hold forgets Wi-Fi; -1 none
    std::string mqtt_uri;                // mqtts://mqtt.sysmakerca.com:8883
    int telemetry_seconds = -1;          // until the portal's cmd/config says
};

struct Device {
    // What the board is, for its status page, setup page and mDNS name.
    const char *name = "SysMaker device";
    // The device's manifest (format 1 or 2) as minified JSON text: its
    // commands, state, telemetry, events and the app's controls. ESP-IDF:
    // sysmaker_manifest(manifest.json) in main/CMakeLists.txt; elsewhere
    // components/sysmaker_os/manifest.py --header. nullptr: the device says nothing.
    const char *manifest = nullptr;
    // Runs once, after the board's identity, the portal's settings and the
    // product's Settings can be read, and before Bluetooth and the network
    // start: start the device's own drivers here.
    std::function<void()> start;
    // Rows the device adds to the board's status page.
    std::function<void(std::vector<PageRow> &rows)> page;
    Options options;
};

// Starts SysMaker OS. Call once (ESP-IDF: from app_main; Arduino: from
// setup()); it returns once everything runs, which may take up to about a
// minute while Wi-Fi joins. Register handlers before it.
void start(const Device &device);

// "2.0.0".
const char *version();
// The product firmware's version (ESP-IDF: the project's version.txt).
const char *firmware_version();
// "esp-idf", "arduino-esp32" or "host".
const char *port_name();

// Restarts the board on purpose. Online, the board first sends the event
// offline.restart {"reason"} and disconnects cleanly, so the portal knows.
// Doesn't return, except inside a command handler that runs on the MQTT
// client's task, where the restart follows within a few seconds.
void restart(const char *reason);

// Whether the board is connected to the SysMaker MQTT broker.
bool connected();

// From the board's factory data; "" on a board that was never provisioned.
const std::string &device_id();
const std::string &product();
const std::string &hardware_revision();

// --- Commands ------------------------------------------------------------------

enum class Source : uint8_t {
    Portal,     // sysmaker/<code>/<id>/cmd/<name> over MQTT
    Bluetooth,  // a paired phone
    Local,      // the product itself (sysmaker::run_command)
};

struct Command {
    std::string_view name;     // "display"
    std::string_view payload;  // the JSON text as it came ("" for none)
    bool retained = false;     // the broker's kept copy (a wanted state): on every connect
    Source source = Source::Portal;

    // The payload parsed; an empty object when it isn't a JSON object.
    Json json() const;
};

// Returns whether the device knows the command (false: unknown; over
// Bluetooth that is ATT error 0x82).
using CommandHandler = std::function<bool(const Command &command)>;

// The handler of one command. It runs on the task the command came in on
// (the MQTT client's or the Bluetooth host's): be quick, or hand slow work to
// timer::after(0, ...). The OS's own commands (firmware, config, restart,
// crash, bluetooth_forget, identify) never come here.
void on_command(const char *name, CommandHandler handler);
// Every command without a handler of its own.
void on_other_commands(CommandHandler handler);
// identify (from the portal or a phone) and a short BOOT press, which opens
// Bluetooth pairing: make the board easy to find.
void on_identify(std::function<void()> handler);
// After every connect to the broker, once the OS has sent its own messages.
void on_connected(std::function<void()> handler);
// Runs a command as if it had come in (Source::Local), e.g. from a button.
bool run_command(std::string_view name, std::string_view payload = {});

// --- State ---------------------------------------------------------------------

// The device's state is one JSON object: every key set here, then what the
// on_report hooks add, plus "ts". It goes on the retained .../state topic
// after every connect and whenever changed() is called, and to paired phones
// over Bluetooth; its keys are in every "online" event too.
namespace state {
void on_report(std::function<void(Json &state)> fill);
// Keeps `value` as the state's `key` and reports the change.
void set(std::string_view key, Json value);
void remove(std::string_view key);
// The state changed: publish it. Safe from any task; never waits on the network.
void changed();
}  // namespace state

// Today's name for state::changed().
void state_changed();

// --- Events --------------------------------------------------------------------

// Everything the board tells the portal goes on .../events as
// {"type","ts","message","data"}; the portal decides each type's severity
// (or the manifest's events say it). Never blocks: events wait in a queue and
// the MQTT outbox while the board is offline.
namespace events {
void raise(std::string_view type, std::string_view message = {}, Json data = Json());
// For an event right before a restart: kept, and raised after the next connect.
void raise_after_restart(std::string_view type, std::string_view message = {}, Json data = Json());
}  // namespace events

// --- Telemetry -----------------------------------------------------------------

// The device's telemetry fields, sent on the board's timer next to the OS's
// (uptime, rssi, heap, heap_min, psram, temperature) when the portal asks for
// them (cmd/config). At most 26 of the device's own.
namespace telemetry {
// A field and how to read it: a number, a boolean or a string (an enum's
// value); a null Json skips it this time.
void add(const char *field, std::function<Json()> read);
// Whether the portal wants `field` (any of the board's fields).
bool wanted(const char *field);
// Adds values to the telemetry message by hand (only fields the board
// declares are kept by the portal).
void on_collect(std::function<void(Json &telemetry)> fill);
}  // namespace telemetry

// --- Log -----------------------------------------------------------------------

enum class LogLevel : uint8_t { None, Error, Warn, Info, Debug, Verbose };

// Log lines go to the serial port and, at or above the level the portal set
// (cmd/config), to the portal's debug log (at most 60 lines a minute).
namespace log {
void error(const char *tag, const char *format, ...) __attribute__((format(printf, 2, 3)));
void warn(const char *tag, const char *format, ...) __attribute__((format(printf, 2, 3)));
void info(const char *tag, const char *format, ...) __attribute__((format(printf, 2, 3)));
void debug(const char *tag, const char *format, ...) __attribute__((format(printf, 2, 3)));
void verbose(const char *tag, const char *format, ...) __attribute__((format(printf, 2, 3)));
void write(LogLevel level, const char *tag, const char *format, ...) __attribute__((format(printf, 3, 4)));
// An explicit reading for the debug log, with an optional number.
void report(LogLevel level, const char *tag, const char *message, std::optional<double> value = std::nullopt);
// "off", "error", "warn", "info", "debug", "verbose".
const char *level_name(LogLevel level);
}  // namespace log

// --- Clock ---------------------------------------------------------------------

namespace clock {
// UTC seconds since 1970 once SNTP has set the clock (2026 or later), else 0.
int64_t utc();
int64_t uptime_ms();
}  // namespace clock

// --- Timers --------------------------------------------------------------------

// Timers run one at a time on the app task, a task of the OS's own for the
// device's code, so a slow one never holds up the OS.
namespace timer {
using Id = uint32_t;
// Runs `run` every `ms` milliseconds, first after `ms`.
Id every(uint32_t ms, std::function<void()> run);
// Runs `run` once, after `ms` milliseconds (0: as soon as the app task can).
Id after(uint32_t ms, std::function<void()> run);
void cancel(Id id);
}  // namespace timer

}  // namespace sysmaker
