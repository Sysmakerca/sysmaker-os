// The board's info and the device's state, as JSON (device_info.h).
#include "device_info.h"
#include "sysmaker/app.h"

#include <cstdio>

#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_mac.h"

#include "device_identity.h"
#include "net.h"
#include "sysmaker/events.h"

namespace {

std::string print(cJSON *json)
{
    char *text = cJSON_PrintUnformatted(json);
    cJSON_Delete(json);
    std::string out = text != nullptr ? text : "{}";
    cJSON_free(text);
    return out;
}

}  // namespace

std::string device_info_json()
{
    const DeviceIdentity &device = identity();
    uint8_t mac[6] = {};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    char mac_text[18];
    snprintf(mac_text, sizeof mac_text, "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    cJSON *info = cJSON_CreateObject();
    cJSON_AddStringToObject(info, "device_id", device.device_id.c_str());
    cJSON_AddStringToObject(info, "product", device.product.c_str());
    cJSON_AddStringToObject(info, "hardware", device.hardware_revision.c_str());
    cJSON_AddStringToObject(info, "firmware", esp_app_get_description()->version);
    cJSON_AddStringToObject(info, "os", sysmaker::version());
    cJSON_AddStringToObject(info, "mac", mac_text);
    cJSON_AddBoolToObject(info, "wifi_saved", net_wifi_saved());
    return print(info);
}

std::string device_state_json()
{
    cJSON *state = cJSON_CreateObject();
    if (sysmaker::app().status != nullptr) {
        sysmaker::app().status(state);
    }
    add_board_time(state);
    return print(state);
}
