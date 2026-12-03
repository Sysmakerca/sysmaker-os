#pragma once

#include <string>

// Joins the saved Wi-Fi network and serves the board's page, or opens the setup
// network when nothing is saved or the saved network can't be reached. Also
// watches the BOOT button: a short press opens Bluetooth pairing, a 5 s hold
// forgets Wi-Fi. Call once, after nvs_flash_init().
void net_start();

// "<CONFIG_NET_AP_SSID_PREFIX>-XXXX" (XXXX from the board's MAC): the setup
// network's name, and the board's Bluetooth name.
std::string setup_network_name();

// Whether one of the customer's networks is saved (the factory network doesn't
// count). Known once net_start() has read the Wi-Fi settings; false before.
bool net_wifi_saved();
