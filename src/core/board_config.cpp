// What the portal sets for this board (retained cmd/config):
//   {"telemetry":{"interval":60,"fields":["rssi","heap"]},"debug":{"level":"warn"},
//    "bluetooth":{"enabled":true}}
// Kept in the "board_config" storage namespace, so it applies from boot. A
// missing part (or an empty payload) means the default: telemetry every
// Options::telemetry_seconds with every field, debug off, Bluetooth on.
//
// The telemetry fields the board can send: the OS's, in this order, then the
// device's own (telemetry::add, App::telemetry_fields), a bit each.
#include <algorithm>
#include <cstring>
#include <iterator>

#include "core/internal.h"

namespace sysmaker::core {

namespace {

constexpr const char *TAG = "board_config";
constexpr const char *NAMESPACE = "board_config";
constexpr int kMinInterval = 10;
constexpr int kMaxInterval = 3600;

constexpr const char *kFieldNames[kOsTelemetryFieldCount] = {"uptime", "rssi", "heap", "heap_min", "psram", "temperature"};
constexpr const char *kLevelNames[] = {"off", "error", "warn", "info", "debug", "verbose"};  // by LogLevel

std::mutex s_mutex;
BoardConfig s_config;

BoardConfig defaults()
{
    BoardConfig config;
    config.telemetry_interval = std::clamp(options().telemetry_seconds, kMinInterval, kMaxInterval);
    return config;
}

bool same(const BoardConfig &a, const BoardConfig &b)
{
    return a.telemetry_interval == b.telemetry_interval && a.telemetry_fields == b.telemetry_fields &&
           a.debug_level == b.debug_level && a.bluetooth_enabled == b.bluetooth_enabled;
}

void save(const BoardConfig &config)
{
    port::Storage &storage = *P().storage;
    const bool saved = storage.set_u16(NAMESPACE, "interval", static_cast<uint16_t>(config.telemetry_interval)) &&
                       storage.set_u32(NAMESPACE, "fields", config.telemetry_fields) &&
                       storage.set_u8(NAMESPACE, "debug", static_cast<uint8_t>(config.debug_level)) &&
                       storage.set_u8(NAMESPACE, "bluetooth", config.bluetooth_enabled ? 1 : 0);
    if (!saved) {
        SM_LOGW(TAG, "can't save the board settings");
    }
}

void log_config(const char *what, const BoardConfig &config)
{
    std::string fields;
    for (int field = 0; field < telemetry_field_count(); field++) {
        if (config.telemetry_fields & (1u << field)) {
            if (!fields.empty()) {
                fields += ",";
            }
            fields += telemetry_field_name(field);
        }
    }
    if (fields.size() > 63) {
        fields.resize(63);  // as the 64-byte buffer it always was
    }
    SM_LOGI(TAG, "%s: telemetry every %d s (%s), debug %s, Bluetooth %s", what, config.telemetry_interval,
            fields.c_str(), debug_level_name(config.debug_level), config.bluetooth_enabled ? "on" : "off");
}

LogLevel parse_level(const cJSON *level)
{
    if (!cJSON_IsString(level)) {
        return LogLevel::None;
    }
    for (size_t i = 0; i < std::size(kLevelNames); i++) {
        if (strcmp(level->valuestring, kLevelNames[i]) == 0) {
            return static_cast<LogLevel>(i);
        }
    }
    SM_LOGW(TAG, "unknown debug level \"%s\"; debug is off", level->valuestring);
    return LogLevel::None;
}

uint32_t parse_fields(const cJSON *fields)
{
    uint32_t bits = 0;
    const cJSON *name = nullptr;
    cJSON_ArrayForEach(name, fields) {
        if (!cJSON_IsString(name)) {
            continue;
        }
        const int known = telemetry_field_index(name->valuestring);
        if (known >= 0) {
            bits |= 1u << known;
        } else {
            SM_LOGW(TAG, "this board has no telemetry field \"%s\"", name->valuestring);
        }
    }
    return bits != 0 ? bits : all_telemetry_fields();  // none (or none known) means all
}

}  // namespace

int telemetry_field_count()
{
    return std::min<int>(kOsTelemetryFieldCount + static_cast<int>(registry().telemetry.size()), kMaxTelemetryFields);
}

uint32_t all_telemetry_fields()
{
    const int count = telemetry_field_count();
    return count >= 32 ? 0xFFFFFFFFu : (1u << count) - 1;
}

const char *telemetry_field_name(int field)
{
    if (field >= 0 && field < kOsTelemetryFieldCount) {
        return kFieldNames[field];
    }
    return field >= kOsTelemetryFieldCount && field < telemetry_field_count()
               ? registry().telemetry[field - kOsTelemetryFieldCount].name.c_str()
               : "";
}

int telemetry_field_index(const char *name)
{
    for (int field = 0; field < telemetry_field_count(); field++) {
        if (strcmp(telemetry_field_name(field), name) == 0) {
            return field;
        }
    }
    return -1;
}

bool telemetry_field_wanted(const char *name)
{
    const int index = telemetry_field_index(name);
    return index >= 0 && (board_config_get().telemetry_fields & (1u << index)) != 0;
}

void board_config_load()
{
    BoardConfig config = defaults();
    port::Storage &storage = *P().storage;
    uint16_t interval = 0;
    uint32_t fields = 0;
    uint8_t level = 0;
    if (storage.get_u16(NAMESPACE, "interval", interval)) {
        config.telemetry_interval = std::clamp<int>(interval, kMinInterval, kMaxInterval);
    }
    if (storage.get_u32(NAMESPACE, "fields", fields) && (fields & all_telemetry_fields()) != 0) {
        config.telemetry_fields = fields & all_telemetry_fields();
    }
    if (storage.get_u8(NAMESPACE, "debug", level) && level <= static_cast<uint8_t>(LogLevel::Verbose)) {
        config.debug_level = static_cast<LogLevel>(level);
    }
    uint8_t bluetooth = 1;
    if (storage.get_u8(NAMESPACE, "bluetooth", bluetooth)) {
        config.bluetooth_enabled = bluetooth != 0;
    }
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_config = config;
    }
    debug_log_set_level(config.debug_level);
    log_config("saved settings", config);
}

BoardConfig board_config_get()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_config;
}

bool board_config_apply(std::string_view payload)
{
    BoardConfig config = defaults();
    if (!payload.empty()) {
        cJSON *json = cJSON_ParseWithLength(payload.data(), payload.size());
        if (!cJSON_IsObject(json)) {
            SM_LOGW(TAG, "settings aren't a JSON object");
            cJSON_Delete(json);
            return false;
        }
        const cJSON *telemetry = cJSON_GetObjectItemCaseSensitive(json, "telemetry");
        const cJSON *interval = cJSON_GetObjectItemCaseSensitive(telemetry, "interval");
        if (cJSON_IsNumber(interval)) {
            config.telemetry_interval = std::clamp(interval->valueint, kMinInterval, kMaxInterval);
        }
        config.telemetry_fields = parse_fields(cJSON_GetObjectItemCaseSensitive(telemetry, "fields"));
        const cJSON *debug = cJSON_GetObjectItemCaseSensitive(json, "debug");
        config.debug_level = parse_level(cJSON_GetObjectItemCaseSensitive(debug, "level"));
        const cJSON *bluetooth = cJSON_GetObjectItemCaseSensitive(json, "bluetooth");
        const cJSON *enabled = cJSON_GetObjectItemCaseSensitive(bluetooth, "enabled");
        config.bluetooth_enabled = !cJSON_IsBool(enabled) || cJSON_IsTrue(enabled);  // missing: on
        cJSON_Delete(json);
    }

    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        changed = !same(config, s_config);
        s_config = config;
    }
    debug_log_set_level(config.debug_level);
    if (changed) {
        save(config);
        log_config("new settings", config);
    }
    return true;
}

}  // namespace sysmaker::core
