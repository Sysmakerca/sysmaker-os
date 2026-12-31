#pragma once

// sysmaker::Settings: values a product keeps over restarts, so it needs no
// storage code of its own.
//
//   sysmaker::Settings display("display");     // a namespace of its own
//   const bool power = display.get_bool("power", true);
//   display.set_bool("power", false);
//
// On ESP-IDF and Arduino-ESP32 a Settings is an NVS namespace of the main
// "nvs" partition, and each type is NVS's own: a key written with set_u8 is
// read with get_u8 (get_bool and set_bool use u8 too). So namespaces a
// product made with NVS before keep working. Names (the namespace and keys)
// are 1 to 15 characters. The OS's own namespaces (board_config, events,
// factory_wifi, nimble_bond) can't be used. On the host port each board's
// settings are a JSON file.
//
// Every call reads or writes storage right away, from any task.

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace sysmaker {

class Settings {
public:
    explicit Settings(const char *space = "app");

    const char *space() const { return space_; }
    // Whether `space` is a name a product may use.
    bool usable() const;

    bool get_bool(const char *key, bool fallback) const;
    uint8_t get_u8(const char *key, uint8_t fallback) const;
    uint16_t get_u16(const char *key, uint16_t fallback) const;
    uint32_t get_u32(const char *key, uint32_t fallback) const;
    int32_t get_i32(const char *key, int32_t fallback) const;
    int64_t get_i64(const char *key, int64_t fallback) const;
    std::string get_string(const char *key, std::string_view fallback = {}) const;
    // False (and `out` left alone) when there is no such key.
    bool get_blob(const char *key, std::vector<uint8_t> &out) const;
    bool has(const char *key) const;

    // Each returns whether the value is saved.
    bool set_bool(const char *key, bool value);
    bool set_u8(const char *key, uint8_t value);
    bool set_u16(const char *key, uint16_t value);
    bool set_u32(const char *key, uint32_t value);
    bool set_i32(const char *key, int32_t value);
    bool set_i64(const char *key, int64_t value);
    bool set_string(const char *key, std::string_view value);
    bool set_blob(const char *key, const void *data, size_t length);

    bool erase(const char *key);
    bool erase_all();

private:
    char space_[16];
};

}  // namespace sysmaker
