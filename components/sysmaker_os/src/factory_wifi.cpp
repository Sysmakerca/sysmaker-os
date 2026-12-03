#include "factory_wifi.h"

#include <algorithm>
#include <array>

#include "esp_log.h"
#include "nvs.h"

namespace {

constexpr const char *TAG = "factory_wifi";
constexpr const char *NAMESPACE = "factory_wifi";

bool read(nvs_handle_t handle, const char *key, std::string &out, size_t max_length)
{
    std::array<char, 72> value{};
    size_t length = std::min(value.size(), max_length + 1);
    if (nvs_get_str(handle, key, value.data(), &length) != ESP_OK) {
        return false;
    }
    out = value.data();
    return true;
}

}  // namespace

bool factory_wifi_get(std::string &ssid, std::string &password)
{
    nvs_handle_t handle = 0;
    if (nvs_open(NAMESPACE, NVS_READONLY, &handle) != ESP_OK) {
        return false;
    }
    const bool found = read(handle, "ssid", ssid, 32) && !ssid.empty();
    if (found && !read(handle, "pass", password, 64)) {
        password.clear();  // an open network
    }
    nvs_close(handle);
    return found;
}

void factory_wifi_erase()
{
    nvs_handle_t handle = 0;
    if (nvs_open(NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) {
        return;
    }
    if (nvs_erase_all(handle) == ESP_OK && nvs_commit(handle) == ESP_OK) {
        ESP_LOGI(TAG, "factory network erased");
    }
    nvs_close(handle);
}
