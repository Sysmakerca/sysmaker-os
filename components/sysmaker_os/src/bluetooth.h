#pragma once

// Bluetooth (NimBLE): phones paired with the board control it without any
// account. The board advertises as setup_network_name() (net.h) with one GATT
// service, 6e5a0001-7b1c-4a5e-9f2d-53594d4b5253:
//   info     6e5a0002-…  read: the board's info JSON (device_info.h), as /api/v1/info
//   state    6e5a0003-…  read + notify: the device's state JSON (sysmaker::state_changed())
//   command  6e5a0004-…  write with response: {"name":"display","payload":{…}} or
//                        {"name":"identify"}, run by command_run (commands.h);
//                        device commands and identify only
//   setup    6e5a0005-…  write with response, read, notify: in setup mode, the
//                        setup network's API ({"op":"info"|"claim"|"networks"|
//                        "wifi", …}, portal.h); write a request, then read its
//                        answer once an (empty) notification says it's ready
// (… = -7b1c-4a5e-9f2d-53594d4b5253). Every characteristic needs an encrypted
// link with a bonded phone: LE Secure Connections, "just works". New phones
// pair only within 2 minutes of a short BOOT press, which also runs the
// device's identify hook, or while the board is in setup mode; otherwise
// pairing is refused. Bonds are kept in NVS. The portal can turn Bluetooth off
// (cmd/config) and forget every phone (cmd/bluetooth_forget). With Bluetooth
// off, a board in setup mode with no saved network (new, or reset) still
// offers setup, and only setup.
//
// When the stack isn't built in (CONFIG_BT_NIMBLE_ENABLED off), all of this
// does nothing.

// Starts the stack, and advertising when Bluetooth is on. Call once, after
// board_config_load() and the device's start hook.
void bluetooth_start();

// The board settings changed (cmd/config): Bluetooth on or off. Off stops
// advertising and drops every connection.
void bluetooth_settings_changed();

// A short BOOT press: accept new phones for 2 minutes, and identify.
void bluetooth_open_pairing();

// The board is in setup mode (net.cpp): pairing stays open and the setup
// characteristic answers, until the board restarts. `wifi_saved`: a saved
// network failed (Bluetooth off then means no setup over Bluetooth).
void bluetooth_setup_mode(bool wifi_saved);

// How many phones are connected now (setup mode counts them as activity).
int bluetooth_connections();

// cmd/bluetooth_forget: deletes every bond, drops connections, and raises
// bluetooth.forgotten.
void bluetooth_forget();

// The device's state changed: notify the phones that asked for it.
void bluetooth_state_changed();

// Whether Bluetooth is on (the portal's setting) and running.
bool bluetooth_enabled();

// How many phones are paired (bonds kept).
int bluetooth_paired();
