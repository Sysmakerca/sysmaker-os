// What the board says about itself to a phone, on the setup network
// (GET /api/v1/info) and over Bluetooth (the info characteristic):
//   {"device_id":"HNUM-000001-5","product":"HNUM","hardware":"rev 1",
//    "firmware":"0.7.0","os":"2.0.0","mac":"AA:BB:CC:DD:EE:FF","wifi_saved":true}
// device_id, product and hardware are "" on a board that was never provisioned;
// mac is the Wi-Fi station's; wifi_saved says whether one of the customer's
// networks is saved (the factory network doesn't count).
//
// And the device's state: the keys it set (state::set), what its on_report
// hooks add, and "ts" (once the clock is set), e.g.
// {"display":{"power":true,"brightness":32,"pattern":"auto"},"ts":1764720000}.
// Published on .../state and sent to paired phones (state::changed()).
#include "core/internal.h"
#include "core/json_access.h"

namespace sysmaker::core {

std::string device_info_json()
{
    const DeviceIdentity &device = identity();
    const std::array<uint8_t, 6> mac = P().wifi != nullptr ? P().wifi->mac(false) : P().system->chip_mac();
    cJSON *info = cJSON_CreateObject();
    cJSON_AddStringToObject(info, "device_id", device.device_id.c_str());
    cJSON_AddStringToObject(info, "product", device.product.c_str());
    cJSON_AddStringToObject(info, "hardware", device.hardware_revision.c_str());
    cJSON_AddStringToObject(info, "firmware", firmware().version.c_str());
    cJSON_AddStringToObject(info, "os", version());
    cJSON_AddStringToObject(info, "mac", mac_text(mac).c_str());
    cJSON_AddBoolToObject(info, "wifi_saved", net_wifi_saved());
    return print(info);
}

void fill_state(cJSON *target)
{
    copy_state_keys(target);
    for (const auto &report : registry().reporters) {
        // The hook gets `target` itself, lent: what it adds lands there.
        Json lent = JsonAccess::borrow(target);
        report(lent);
    }
}

std::string device_state_json()
{
    cJSON *state = cJSON_CreateObject();
    fill_state(state);
    add_board_time(state);
    return print(state);
}

}  // namespace sysmaker::core
