// sysmaker::Settings (settings.h) over the port's storage.
#include "sysmaker/settings.h"

#include <cstdio>
#include <cstring>

#include "core/internal.h"

namespace sysmaker {

using core::P;

namespace {

// The OS's own namespaces, and NimBLE's.
constexpr const char *kReserved[] = {"board_config", "events", "factory_wifi", "nimble_bond", "device", "nvs.net80211",
                                     "phy"};
constexpr const char *TAG = "settings";
constexpr size_t kMaxString = 4000;

bool name_ok(const char *name)
{
    const size_t length = name != nullptr ? strlen(name) : 0;
    return length >= 1 && length <= 15;
}

}  // namespace

Settings::Settings(const char *space)
{
    // A name too long for NVS is refused (left empty), not cut short: two
    // long names would otherwise share one namespace.
    if (space == nullptr || strlen(space) >= sizeof space_) {
        if (space != nullptr) {
            SM_LOGW(TAG, "\"%.20s…\" is longer than 15 characters: these settings aren't kept", space);
        }
        space_[0] = '\0';
        return;
    }
    snprintf(space_, sizeof space_, "%s", space);
}

bool Settings::usable() const
{
    if (!name_ok(space_)) {
        return false;
    }
    for (const char *reserved : kReserved) {
        if (strcmp(space_, reserved) == 0) {
            return false;
        }
    }
    return true;
}

#define SETTINGS_GET(name, type)                                                        \
    type Settings::get_##name(const char *key, type fallback) const                     \
    {                                                                                   \
        type value = fallback;                                                          \
        if (usable() && name_ok(key) && P().storage->get_##name(space_, key, value)) {  \
            return value;                                                               \
        }                                                                               \
        return fallback;                                                                \
    }                                                                                   \
    bool Settings::set_##name(const char *key, type value)                              \
    {                                                                                   \
        return usable() && name_ok(key) && P().storage->set_##name(space_, key, value); \
    }

SETTINGS_GET(u8, uint8_t)
SETTINGS_GET(u16, uint16_t)
SETTINGS_GET(u32, uint32_t)
SETTINGS_GET(i32, int32_t)
SETTINGS_GET(i64, int64_t)

#undef SETTINGS_GET

bool Settings::get_bool(const char *key, bool fallback) const
{
    return get_u8(key, fallback ? 1 : 0) != 0;
}

bool Settings::set_bool(const char *key, bool value)
{
    return set_u8(key, value ? 1 : 0);
}

std::string Settings::get_string(const char *key, std::string_view fallback) const
{
    std::string value;
    if (usable() && name_ok(key) && P().storage->get_string(space_, key, value, kMaxString)) {
        return value;
    }
    return std::string(fallback);
}

bool Settings::set_string(const char *key, std::string_view value)
{
    return usable() && name_ok(key) && value.size() <= kMaxString && P().storage->set_string(space_, key, value);
}

bool Settings::get_blob(const char *key, std::vector<uint8_t> &out) const
{
    std::vector<uint8_t> value;
    if (usable() && name_ok(key) && P().storage->get_blob(space_, key, value)) {
        out = std::move(value);
        return true;
    }
    return false;
}

bool Settings::set_blob(const char *key, const void *data, size_t length)
{
    return usable() && name_ok(key) && P().storage->set_blob(space_, key, data, length);
}

bool Settings::has(const char *key) const
{
    if (!usable() || !name_ok(key)) {
        return false;
    }
    // Any type: try each.
    port::Storage &storage = *P().storage;
    uint8_t u8 = 0;
    uint16_t u16 = 0;
    uint32_t u32 = 0;
    int32_t i32 = 0;
    int64_t i64 = 0;
    std::string text;
    std::vector<uint8_t> blob;
    return storage.get_u8(space_, key, u8) || storage.get_u16(space_, key, u16) || storage.get_u32(space_, key, u32) ||
           storage.get_i32(space_, key, i32) || storage.get_i64(space_, key, i64) ||
           storage.get_string(space_, key, text, kMaxString) || storage.get_blob(space_, key, blob);
}

bool Settings::erase(const char *key)
{
    return usable() && name_ok(key) && P().storage->erase(space_, key);
}

bool Settings::erase_all()
{
    return usable() && P().storage->erase_all(space_);
}

}  // namespace sysmaker
