#pragma once

#include <cstdint>
#include <string_view>

#include "esp_log.h"
#include "sdkconfig.h"

// What the portal sets for this board (retained cmd/config):
//   {"telemetry":{"interval":60,"fields":["rssi","heap"]},"debug":{"level":"warn"},
//    "bluetooth":{"enabled":true}}
// Kept in the "board_config" NVS namespace, so it applies from boot.

// The telemetry fields the board can send: the OS's, in this order, then the
// device's own (sysmaker::App::telemetry_fields), a bit each.
enum TelemetryField : int { kUptime, kRssi, kHeap, kHeapMin, kPsram, kTemperature, kOsTelemetryFieldCount };

// How many there are (the OS's and the device's, at most 32).
int telemetry_field_count();

// Every field's bit.
uint32_t all_telemetry_fields();

// "uptime", "rssi", …, then the device's names; "" for no such field.
const char *telemetry_field_name(int field);

// The field called `name`, or -1.
int telemetry_field_index(const char *name);

struct BoardConfig {
    int telemetry_interval = CONFIG_NET_TELEMETRY_SECONDS;  // seconds, 10-3600
    uint32_t telemetry_fields = 0xFFFFFFFF;                 // a bit per field (all_telemetry_fields())
    esp_log_level_t debug_level = ESP_LOG_NONE;              // lines at or above go on .../debug; NONE is off
    bool bluetooth_enabled = true;                           // off: no advertising, no connections
};

// Reads the saved configuration and applies its debug level. Call once at
// boot, after nvs_flash_init() and debug_log_start().
void board_config_load();

BoardConfig board_config_get();

// Applies and saves a cmd/config payload. A missing part (or an empty payload)
// means the default: telemetry every CONFIG_NET_TELEMETRY_SECONDS with every
// field, debug off, Bluetooth on. Returns false, changing nothing, when it
// isn't JSON. The caller tells mqtt_link and bluetooth (commands.cpp).
bool board_config_apply(std::string_view payload);

// "off", "error", "warn", "info", "debug", "verbose".
const char *debug_level_name(esp_log_level_t level);
