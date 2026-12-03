#pragma once

#include <string>

// The factory network (tools/provision.sh --wifi): a board with no saved
// network joins it, so it can reach the platform and be updated on the factory
// floor. It lives in the "factory_wifi" namespace of the main nvs partition and
// is erased when a network is saved on the setup page or BOOT is held 5 s, so
// the factory password doesn't ship with the board.

// Fills in the factory network; false when there is none.
bool factory_wifi_get(std::string &ssid, std::string &password);

void factory_wifi_erase();
