// The board's identity, from its factory data (ESP-IDF: the "fctry" NVS
// partition, namespace "device": id, product, hw_rev, channel, and mqtt_cert
// and mqtt_key for the MQTT broker). Provisioning writes it (tools/provision.sh,
// or serial provisioning); the OS only reads it. Anything that doesn't check
// out is treated as "not provisioned" rather than trusted.
//
// Also the factory network (tools/provision.sh --wifi): a board with no saved
// network joins it, so it can reach the platform and be updated on the factory
// floor. It lives in the "factory_wifi" namespace of the main storage and is
// erased when a network is saved on the setup page or BOOT is held 5 s, so the
// factory password doesn't ship with the board.
#include <algorithm>

#include "core/internal.h"

namespace sysmaker::core {

namespace {

constexpr const char *TAG = "identity";
constexpr const char *kFactoryWifi = "factory_wifi";

DeviceIdentity s_identity;

bool all_in(std::string_view text, char first, char last)
{
    return std::all_of(text.begin(), text.end(), [=](char c) { return c >= first && c <= last; });
}

bool read_factory_data(DeviceIdentity &out)
{
    port::FactoryData data;
    switch (P().storage->read_factory(data)) {
    case port::FactoryRead::Ok:
        break;
    case port::FactoryRead::NoPartition:
        SM_LOGW(TAG, "no \"fctry\" partition: flash the current partition table (idf.py flash)");
        return false;
    case port::FactoryRead::Blank:
        SM_LOGW(TAG, "not provisioned yet (tools/provision.sh)");
        return false;
    case port::FactoryRead::Unreadable:
    case port::FactoryRead::NoNamespace:
    default:
        return false;  // the port said why
    }
    out.device_id = data.device_id;
    out.product = data.product;
    out.hardware_revision = data.hardware_revision;
    out.channel = data.channel;
    out.mqtt_certificate = data.mqtt_certificate;
    out.mqtt_key = data.mqtt_key;

    if (!device_id_valid(out.device_id, out.product)) {
        SM_LOGE(TAG, "factory data has no valid device ID (\"%s\" for product \"%s\")", out.device_id.c_str(),
                out.product.c_str());
        return false;
    }
    if (!is_pem(out.mqtt_certificate, "CERTIFICATE") || !is_pem(out.mqtt_key, "")) {
        if (!out.mqtt_certificate.empty() || !out.mqtt_key.empty()) {
            SM_LOGE(TAG, "factory data has an unreadable MQTT certificate or key");
        }
        out.mqtt_certificate.clear();
        out.mqtt_key.clear();
    }
    return true;
}

}  // namespace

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

// CODE-NNNNNN-C: CODE is the product (2 to 4 capital letters), NNNNNN the
// device number, C the check digit.
bool device_id_valid(std::string_view id, std::string_view product)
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

bool is_pem(const std::string &text, const char *label)
{
    const std::string head = std::string("-----BEGIN ") + label;
    return text.compare(0, head.size(), head) == 0;
}

void identity_load()
{
    DeviceIdentity factory;
    if (read_factory_data(factory)) {
        s_identity = factory;
        SM_LOGI(TAG, "device %s, hardware %s, %s", s_identity.device_id.c_str(), s_identity.hardware_revision.c_str(),
                s_identity.has_mqtt_credentials() ? "MQTT certificate present" : "no MQTT certificate");
        return;
    }
    s_identity = {};
    SM_LOGW(TAG, "no device ID: this board can't reach the platform until tools/provision.sh gives it one");
}

const DeviceIdentity &identity()
{
    return s_identity;
}

bool factory_wifi_get(std::string &ssid, std::string &password)
{
    if (!P().storage->get_string(kFactoryWifi, "ssid", ssid, 32) || ssid.empty()) {
        return false;
    }
    if (!P().storage->get_string(kFactoryWifi, "pass", password, 64)) {
        password.clear();  // an open network
    }
    return true;
}

void factory_wifi_erase()
{
    if (P().storage->erase_all(kFactoryWifi)) {
        SM_LOGI("factory_wifi", "factory network erased");
    }
}

}  // namespace sysmaker::core
