// The portal's settings for this board (cmd/config): telemetry interval and
// fields, the debug level, and Bluetooth on or off. See board_config.h.
#include "board_config.h"

#include <algorithm>
#include <cstring>
#include <iterator>
#include <mutex>

#include "cJSON.h"
#include "nvs.h"
#include "sysmaker/app.h"

#include "sysmaker/debug_log.h"

namespace {

constexpr const char *TAG = "board_config";
constexpr const char *NAMESPACE = "board_config";
constexpr int kMinInterval = 10;
constexpr int kMaxInterval = 3600;

constexpr const char *kFieldNames[kOsTelemetryFieldCount] = {"uptime", "rssi", "heap", "heap_min", "psram", "temperature"};
constexpr const char *kLevelNames[] = {"off", "error", "warn", "info", "debug", "verbose"};  // by esp_log_level_t

std::mutex s_mutex;
BoardConfig s_config;

bool same(const BoardConfig &a, const BoardConfig &b)
{
    return a.telemetry_interval == b.telemetry_interval && a.telemetry_fields == b.telemetry_fields &&
           a.debug_level == b.debug_level && a.bluetooth_enabled == b.bluetooth_enabled;
}

void save(const BoardConfig &config)
{
    nvs_handle_t handle = 0;
    if (nvs_open(NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) {
        ESP_LOGW(TAG, "can't save the board settings");
        return;
    }
    nvs_set_u16(handle, "interval", static_cast<uint16_t>(config.telemetry_interval));
    nvs_set_u32(handle, "fields", config.telemetry_fields);
    nvs_set_u8(handle, "debug", static_cast<uint8_t>(config.debug_level));
    nvs_set_u8(handle, "bluetooth", config.bluetooth_enabled ? 1 : 0);
    nvs_commit(handle);
    nvs_close(handle);
}

void log_config(const char *what, const BoardConfig &config)
{
    char fields[64] = "";
    for (int field = 0; field < telemetry_field_count(); field++) {
        if (config.telemetry_fields & (1u << field)) {
            if (fields[0] != '\0') {
                strlcat(fields, ",", sizeof fields);
            }
            strlcat(fields, telemetry_field_name(field), sizeof fields);
        }
    }
    ESP_LOGI(TAG, "%s: telemetry every %d s (%s), debug %s, Bluetooth %s", what, config.telemetry_interval, fields,
             debug_level_name(config.debug_level), config.bluetooth_enabled ? "on" : "off");
}

esp_log_level_t parse_level(const cJSON *level)
{
    if (!cJSON_IsString(level)) {
        return ESP_LOG_NONE;
    }
    for (size_t i = 0; i < std::size(kLevelNames); i++) {
        if (strcmp(level->valuestring, kLevelNames[i]) == 0) {
            return static_cast<esp_log_level_t>(i);
        }
    }
    ESP_LOGW(TAG, "unknown debug level \"%s\"; debug is off", level->valuestring);
    return ESP_LOG_NONE;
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
            ESP_LOGW(TAG, "this board has no telemetry field \"%s\"", name->valuestring);
        }
    }
    return bits != 0 ? bits : all_telemetry_fields();  // none (or none known) means all
}

}  // namespace

int telemetry_field_count()
{
    int count = kOsTelemetryFieldCount;
    for (const char *const *name = sysmaker::app().telemetry_fields; name != nullptr && *name != nullptr && count < 32; name++) {
        count++;
    }
    return count;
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
               ? sysmaker::app().telemetry_fields[field - kOsTelemetryFieldCount]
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

const char *debug_level_name(esp_log_level_t level)
{
    return static_cast<size_t>(level) < std::size(kLevelNames) ? kLevelNames[level] : "off";
}

void board_config_load()
{
    BoardConfig config;
    nvs_handle_t handle = 0;
    if (nvs_open(NAMESPACE, NVS_READONLY, &handle) == ESP_OK) {
        uint16_t interval = 0;
        uint32_t fields = 0;
        uint8_t level = 0;
        if (nvs_get_u16(handle, "interval", &interval) == ESP_OK) {
            config.telemetry_interval = std::clamp<int>(interval, kMinInterval, kMaxInterval);
        }
        if (nvs_get_u32(handle, "fields", &fields) == ESP_OK && (fields & all_telemetry_fields()) != 0) {
            config.telemetry_fields = fields & all_telemetry_fields();
        }
        if (nvs_get_u8(handle, "debug", &level) == ESP_OK && level <= ESP_LOG_VERBOSE) {
            config.debug_level = static_cast<esp_log_level_t>(level);
        }
        uint8_t bluetooth = 1;
        if (nvs_get_u8(handle, "bluetooth", &bluetooth) == ESP_OK) {
            config.bluetooth_enabled = bluetooth != 0;
        }
        nvs_close(handle);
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
    BoardConfig config;
    if (!payload.empty()) {
        cJSON *json = cJSON_ParseWithLength(payload.data(), payload.size());
        if (!cJSON_IsObject(json)) {
            ESP_LOGW(TAG, "settings aren't a JSON object");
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
