#pragma once

#include <string_view>

// The one path every command takes, whatever brought it: the portal over MQTT
// (sysmaker/<code>/<id>/cmd/<name>) or a paired phone over Bluetooth. The
// device's hooks (App::command, App::identify) can't tell them apart.
//
// The OS's own commands are portal-only: firmware, config, restart, crash and
// bluetooth_forget never run from Bluetooth. identify runs the device's identify
// hook; any other name goes to its command hook.

enum class CommandSource { Portal, Bluetooth };

enum class CommandResult {
    Done,
    NotAllowed,  // a portal-only command from Bluetooth
    Unknown,     // nobody knows it (or the device has no identify hook)
};

// `retained` is the broker's kept copy (always false from Bluetooth). Runs on
// the caller's task (the MQTT client's, or the NimBLE host's): be quick.
CommandResult command_run(CommandSource source, std::string_view name, std::string_view payload, bool retained);
