// sysmaker::start() and the rest of the public API (os.h): brings the OS up
// in order, and keeps the product's handlers.
#include <algorithm>
#include <cinttypes>
#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "core/internal.h"
#include "core/json_access.h"
#include "core/version.h"

namespace sysmaker::core {

namespace {

constexpr const char *TAG = "sysmaker";
constexpr int64_t kClockSetAfter = 1767225600;  // 2026-01-01T00:00:00Z: earlier means SNTP hasn't set it yet

std::mutex s_state_mutex;
cJSON *s_state_keys = nullptr;  // the keys state::set() keeps
Options s_options;
std::atomic<bool> s_started{false};

void resolve_options(const Options &device)
{
    Options options = P().system->options();
    if (!device.hostname.empty()) {
        options.hostname = device.hostname;
    }
    if (!device.setup_network_prefix.empty()) {
        options.setup_network_prefix = device.setup_network_prefix;
    }
    if (!device.setup_network_password.empty()) {
        options.setup_network_password = device.setup_network_password == "open" ? "" : device.setup_network_password;
    }
    if (device.setup_timeout_minutes >= 0) {
        options.setup_timeout_minutes = device.setup_timeout_minutes;
    }
    if (device.reset_button_gpio >= -1) {
        options.reset_button_gpio = device.reset_button_gpio;
    }
    if (!device.mqtt_uri.empty()) {
        options.mqtt_uri = device.mqtt_uri;
    }
    if (device.telemetry_seconds > 0) {
        options.telemetry_seconds = device.telemetry_seconds;
    }
    s_options = options;
}

void vlog(LogLevel level, const char *tag, const char *format, va_list args)
{
    char line[320];
    vsnprintf(line, sizeof line, format, args);
    P().log->write(level, tag, line);
}

}  // namespace

port::Platform &P()
{
    static port::Platform &platform = port::platform();
    return platform;
}

const Options &options()
{
    return s_options;
}

void logf(LogLevel level, const char *tag, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vlog(level, tag, format, args);
    va_end(args);
}

int64_t uptime_us()
{
    return P().system->uptime_us();
}

int64_t board_time()
{
    const int64_t now = P().system->wall_us() / 1000000;
    return now >= kClockSetAfter ? now : 0;
}

void add_board_time(cJSON *json)
{
    const int64_t now = board_time();
    if (now != 0) {
        cJSON_AddNumberToObject(json, "ts", static_cast<double>(now));
    }
}

std::string print(cJSON *json)
{
    char *text = cJSON_PrintUnformatted(json);
    cJSON_Delete(json);
    std::string out = text != nullptr ? text : "{}";
    cJSON_free(text);
    return out;
}

std::string ip_text(uint32_t ip)
{
    // Network byte order: the first octet is the lowest byte in memory.
    const auto *bytes = reinterpret_cast<const uint8_t *>(&ip);
    char text[16];
    snprintf(text, sizeof text, "%u.%u.%u.%u", bytes[0], bytes[1], bytes[2], bytes[3]);
    return text;
}

std::string mac_text(const std::array<uint8_t, 6> &mac)
{
    char text[18];
    snprintf(text, sizeof text, "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return text;
}

const port::Firmware &firmware()
{
    static const port::Firmware firmware = P().system->firmware();
    return firmware;
}

Registry &registry()
{
    static Registry registry;
    return registry;
}

void copy_state_keys(cJSON *target)
{
    std::lock_guard<std::mutex> lock(s_state_mutex);
    const cJSON *item = nullptr;
    cJSON_ArrayForEach(item, s_state_keys) {
        cJSON_AddItemToObject(target, item->string, cJSON_Duplicate(item, true));
    }
}

}  // namespace sysmaker::core

namespace sysmaker {

using namespace core;

void start(const Device &device)
{
    if (s_started.exchange(true)) {
        SM_LOGW(TAG, "sysmaker::start() runs once");
        return;
    }
    Registry &r = registry();
    r.name = device.name != nullptr ? device.name : "SysMaker device";
    // About 4 KB on a real product: kept where it is when that is flash, as
    // 1.x did, instead of a copy in RAM for as long as the board runs.
    if (device.manifest != nullptr && device.manifest[0] != '\0') {
        if (P().system->is_read_only(device.manifest)) {
            r.manifest = device.manifest;
        } else {
            r.manifest_copy = device.manifest;
            r.manifest = r.manifest_copy.c_str();
        }
    }
    r.start = device.start;
    r.page = device.page;
    resolve_options(device.options);

    // First, so every log line can reach the debug log once it is on.
    debug_log_start();
    events_init();
    SM_LOGI(TAG, "%s on SysMaker OS %s", r.name.c_str(), version());

    // Storage holds the saved Wi-Fi network, the settings the portal sent and
    // the paired phones.
    P().system->init();

    // Device ID, hardware revision and MQTT certificate, from the factory data.
    identity_load();
    // Telemetry, debug and Bluetooth settings, as the portal last set them.
    board_config_load();
    // A crash before this boot, reported once connected.
    crash_report_load();
    // A board without its credentials listens for a provisioning tool.
    provision_listen();

    if (r.start) {
        r.start();
    }
    // Before the network, which may wait a while for Wi-Fi: paired phones
    // work without it.
    bluetooth_start();
    net_start();
}

const char *version()
{
    return SYSMAKER_OS_VERSION;
}

const char *firmware_version()
{
    return core::firmware().version.c_str();
}

const char *port_name()
{
    return P().system->name();
}

void restart(const char *reason)
{
    // restart_board keeps the pointer: the reason has to outlive the call.
    static char kept[64];
    snprintf(kept, sizeof kept, "%s", reason != nullptr && reason[0] != '\0' ? reason : "restart");
    restart_board(kept);
}

bool connected()
{
    return link_connected();
}

const std::string &device_id()
{
    return identity().device_id;
}

const std::string &product()
{
    return identity().product;
}

const std::string &hardware_revision()
{
    return identity().hardware_revision;
}

Json Command::json() const
{
    Json parsed = Json::parse(payload);
    return parsed.is_object() ? parsed : Json::object();
}

void on_command(const char *name, CommandHandler handler)
{
    if (name == nullptr || name[0] == '\0') {
        return;
    }
    auto &commands = registry().commands;
    const auto known = std::find_if(commands.begin(), commands.end(), [&](const auto &entry) { return entry.first == name; });
    if (known != commands.end()) {
        known->second = std::move(handler);
    } else {
        commands.emplace_back(name, std::move(handler));
    }
}

void on_other_commands(CommandHandler handler)
{
    registry().other_commands = std::move(handler);
}

void on_identify(std::function<void()> handler)
{
    registry().identify = std::move(handler);
}

void on_connected(std::function<void()> handler)
{
    registry().connected.push_back(std::move(handler));
}

bool run_command(std::string_view name, std::string_view payload)
{
    return command_run(Source::Local, name, payload, false) == CommandResult::Done;
}

namespace state {

void on_report(std::function<void(Json &state)> fill)
{
    registry().reporters.push_back(std::move(fill));
}

void set(std::string_view key, Json value)
{
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        if (s_state_keys == nullptr) {
            s_state_keys = cJSON_CreateObject();
        }
        const std::string name(key);
        cJSON *item = JsonAccess::take(value);
        if (cJSON_GetObjectItemCaseSensitive(s_state_keys, name.c_str()) != nullptr) {
            cJSON_ReplaceItemInObjectCaseSensitive(s_state_keys, name.c_str(), item);
        } else {
            cJSON_AddItemToObject(s_state_keys, name.c_str(), item);
        }
    }
    changed();
}

void remove(std::string_view key)
{
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        const std::string name(key);
        cJSON_Delete(cJSON_DetachItemFromObjectCaseSensitive(s_state_keys, name.c_str()));
    }
    changed();
}

void changed()
{
    link_state_changed();
    bluetooth_state_changed();
}

}  // namespace state

void state_changed()
{
    state::changed();
}

namespace events {

void raise(std::string_view type, std::string_view message, Json data)
{
    const std::string type_text(type);
    const std::string message_text(message);
    cJSON *node = data.is_null() && !data.view().exists() ? nullptr : JsonAccess::take(data);
    event_raise(type_text.c_str(), message_text.empty() ? nullptr : message_text.c_str(), node);
}

void raise_after_restart(std::string_view type, std::string_view message, Json data)
{
    const std::string type_text(type);
    const std::string message_text(message);
    cJSON *node = data.is_null() && !data.view().exists() ? nullptr : JsonAccess::take(data);
    event_raise_after_restart(type_text.c_str(), message_text.empty() ? nullptr : message_text.c_str(), node);
}

}  // namespace events

namespace telemetry {

void add(const char *field, std::function<Json()> read)
{
    auto &sources = registry().telemetry;
    if (field == nullptr || field[0] == '\0') {
        return;
    }
    if (static_cast<int>(sources.size()) + kOsTelemetryFieldCount >= kMaxTelemetryFields) {
        SM_LOGW(TAG, "too many telemetry fields; \"%s\" left out", field);
        return;
    }
    sources.push_back({field, std::move(read)});
}

bool wanted(const char *field)
{
    return field != nullptr && telemetry_field_wanted(field);
}

void on_collect(std::function<void(Json &telemetry)> fill)
{
    registry().collectors.push_back(std::move(fill));
}

}  // namespace telemetry

namespace log {

namespace {

void vwrite(LogLevel level, const char *tag, const char *format, va_list args)
{
    if (level == LogLevel::None || level > P().log->tag_level(tag)) {
        return;
    }
    char line[320];
    vsnprintf(line, sizeof line, format, args);
    P().log->write(level, tag, line);
}

}  // namespace

#define SYSMAKER_LOG_FUNCTION(name, level)                  \
    void name(const char *tag, const char *format, ...)     \
    {                                                       \
        va_list args;                                       \
        va_start(args, format);                             \
        vwrite(level, tag, format, args);                   \
        va_end(args);                                       \
    }

SYSMAKER_LOG_FUNCTION(error, LogLevel::Error)
SYSMAKER_LOG_FUNCTION(warn, LogLevel::Warn)
SYSMAKER_LOG_FUNCTION(info, LogLevel::Info)
SYSMAKER_LOG_FUNCTION(debug, LogLevel::Debug)
SYSMAKER_LOG_FUNCTION(verbose, LogLevel::Verbose)

#undef SYSMAKER_LOG_FUNCTION

void write(LogLevel level, const char *tag, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vwrite(level, tag, format, args);
    va_end(args);
}

void report(LogLevel level, const char *tag, const char *message, std::optional<double> value)
{
    debug_report(level, tag, message, value);
}

const char *level_name(LogLevel level)
{
    return debug_level_name(level);
}

}  // namespace log

namespace clock {

int64_t utc()
{
    return board_time();
}

int64_t uptime_ms()
{
    return core::uptime_us() / 1000;
}

}  // namespace clock

namespace timer {

Id every(uint32_t ms, std::function<void()> run)
{
    return app_timers().add(std::max<uint32_t>(ms, 1), std::max<uint32_t>(ms, 1), std::move(run));
}

Id after(uint32_t ms, std::function<void()> run)
{
    return app_timers().add(ms, 0, std::move(run));
}

void cancel(Id id)
{
    app_timers().cancel(id);
}

}  // namespace timer

}  // namespace sysmaker
