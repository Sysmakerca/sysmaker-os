// Reads the board's identity from the "fctry" NVS partition (namespace
// "device": id, product, hw_rev, channel, and mqtt_cert and mqtt_key for the
// MQTT broker). The firmware only reads it: a blank
// partition is left untouched, and anything that doesn't check out is treated
// as "not provisioned" rather than trusted.
#include "device_identity.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <string_view>

#include "esp_log.h"
#include "esp_partition.h"
#include "nvs.h"
#include "nvs_flash.h"

namespace {

constexpr const char *TAG = "identity";
constexpr const char *PARTITION = "fctry";
constexpr const char *NAMESPACE = "device";

DeviceIdentity s_identity;

// Same check digit as the platform's DeviceId (app/Support/DeviceId.php):
// letters become 10 to 35, then Luhn mod 10 over the digits.
int check_digit(std::string_view characters)
{
    std::string digits;
    for (const char character : characters) {
        if (character >= '0' && character <= '9') {
            digits += character;
        } else {
            digits += std::to_string(character - 'A' + 10);
        }
    }
    int sum = 0;
    bool double_it = true;
    for (auto it = digits.rbegin(); it != digits.rend(); ++it) {
        int digit = *it - '0';
        if (double_it) {
            digit *= 2;
            if (digit > 9) {
                digit -= 9;
            }
        }
        sum += digit;
        double_it = !double_it;
    }
    return (10 - sum % 10) % 10;
}

bool all_in(std::string_view text, char first, char last)
{
    return std::all_of(text.begin(), text.end(), [=](char c) { return c >= first && c <= last; });
}

// CODE-NNNNNN-C: CODE is the product (2 to 4 capital letters), NNNNNN the
// device number, C the check digit.
bool is_valid_device_id(std::string_view id, std::string_view product)
{
    const size_t dash = id.find('-');
    if (dash == std::string_view::npos || dash < 2 || dash > 4 || id.size() != dash + 9 || id[dash + 7] != '-') {
        return false;
    }
    const std::string_view code = id.substr(0, dash);
    const std::string_view number = id.substr(dash + 1, 6);
    const char check = id[dash + 8];
    if (code != product || !all_in(code, 'A', 'Z') || !all_in(number, '0', '9') || check < '0' || check > '9') {
        return false;
    }
    return check_digit(std::string(code) + std::string(number)) == check - '0';
}

bool is_blank(const esp_partition_t *partition)
{
    std::array<uint8_t, 64> head{};
    if (esp_partition_read(partition, 0, head.data(), head.size()) != ESP_OK) {
        return true;
    }
    return std::all_of(head.begin(), head.end(), [](uint8_t byte) { return byte == 0xFF; });
}

std::string read_string(nvs_handle_t handle, const char *key, size_t max_length = 64)
{
    size_t length = 0;  // including the terminating NUL
    if (nvs_get_str(handle, key, nullptr, &length) != ESP_OK || length == 0 || length > max_length + 1) {
        return {};
    }
    std::string value(length, '\0');
    if (nvs_get_str(handle, key, value.data(), &length) != ESP_OK) {
        return {};
    }
    value.resize(length - 1);
    return value;
}

bool is_pem(const std::string &text, const char *label)
{
    return text.starts_with(std::string("-----BEGIN ") + label);
}

bool read_factory_data(DeviceIdentity &out)
{
    const esp_partition_t *partition =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, PARTITION);
    if (partition == nullptr) {
        ESP_LOGW(TAG, "no \"%s\" partition: flash the current partition table (idf.py flash)", PARTITION);
        return false;
    }
    if (is_blank(partition)) {
        ESP_LOGW(TAG, "not provisioned yet (tools/provision.sh)");
        return false;
    }

    esp_err_t err = nvs_flash_init_partition(PARTITION);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "can't read the factory data (%s)", esp_err_to_name(err));
        return false;
    }
    nvs_handle_t handle = 0;
    err = nvs_open_from_partition(PARTITION, NAMESPACE, NVS_READONLY, &handle);
    if (err == ESP_OK) {
        out.device_id = read_string(handle, "id");
        out.product = read_string(handle, "product");
        out.hardware_revision = read_string(handle, "hw_rev");
        out.channel = read_string(handle, "channel");
        out.mqtt_certificate = read_string(handle, "mqtt_cert", 4000);
        out.mqtt_key = read_string(handle, "mqtt_key", 4000);
        nvs_close(handle);
    }
    nvs_flash_deinit_partition(PARTITION);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "factory data has no \"%s\" namespace (%s)", NAMESPACE, esp_err_to_name(err));
        return false;
    }

    if (!is_valid_device_id(out.device_id, out.product)) {
        ESP_LOGE(TAG, "factory data has no valid device ID (\"%s\" for product \"%s\")", out.device_id.c_str(),
                 out.product.c_str());
        return false;
    }
    if (!is_pem(out.mqtt_certificate, "CERTIFICATE") || !is_pem(out.mqtt_key, "")) {
        if (!out.mqtt_certificate.empty() || !out.mqtt_key.empty()) {
            ESP_LOGE(TAG, "factory data has an unreadable MQTT certificate or key");
        }
        out.mqtt_certificate.clear();
        out.mqtt_key.clear();
    }
    return true;
}

}  // namespace

void identity_load()
{
    DeviceIdentity factory;
    if (read_factory_data(factory)) {
        s_identity = factory;
        ESP_LOGI(TAG, "device %s, hardware %s, %s", s_identity.device_id.c_str(), s_identity.hardware_revision.c_str(),
                 s_identity.has_mqtt_credentials() ? "MQTT certificate present" : "no MQTT certificate");
        return;
    }
    s_identity = {};
    ESP_LOGW(TAG, "no device ID: this board can't reach the platform until tools/provision.sh gives it one");
}

const DeviceIdentity &identity()
{
    return s_identity;
}
