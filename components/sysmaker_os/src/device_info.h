#pragma once

#include <string>

// What the board says about itself to a phone, on the setup network
// (GET /api/v1/info) and over Bluetooth (the info characteristic):
//   {"device_id":"HNUM-000001-5","product":"HNUM","hardware":"rev 1",
//    "firmware":"0.7.0","os":"1.1.0","mac":"AA:BB:CC:DD:EE:FF","wifi_saved":true}
// device_id, product and hardware are "" on a board that was never provisioned;
// mac is the Wi-Fi station's; wifi_saved says whether one of the customer's
// networks is saved (the factory network doesn't count).
std::string device_info_json();

// The device's state: its status hook's JSON object plus "ts" (once the clock
// is set), e.g. {"display":{"power":true,"brightness":32,"pattern":"auto"},"ts":1764720000}.
// Published on .../state and sent to paired phones (sysmaker::state_changed()).
std::string device_state_json();
