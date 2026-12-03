#pragma once

// Joins the saved Wi-Fi network and serves the board's page, or opens the setup
// network when nothing is saved or the saved network can't be reached.
// Call once, after nvs_flash_init().
void net_start();
