#pragma once

#include <string>

// Connects to the SysMaker MQTT broker (CONFIG_NET_MQTT_URI) with the board's
// client certificate, sends events, telemetry, debug lines and crash reports,
// and runs the platform's commands. Call once, when the board is on the
// network; it reconnects by itself. Does nothing on a board without an MQTT
// certificate.
void mqtt_link_start();

// One line for the board's page, e.g. "connected to mqtt.sysmakerca.com".
std::string mqtt_link_state();

// Every deliberate restart goes through here. When the board is online it
// sends the event offline.restart {reason}, waits for the broker to have it,
// and disconnects cleanly (so the broker sends no last will); then it runs
// `last_step` (if any) and restarts. `reason` is "restart command", "firmware
// update", "wifi reset", "setup saved" or "setup timeout". Doesn't return,
// except on the MQTT client's task (cmd/restart), where the restart follows
// within a few seconds.
void restart_board(const char *reason, void (*last_step)() = nullptr);
