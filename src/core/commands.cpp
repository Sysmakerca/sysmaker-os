// The one path every command takes, whatever brought it: the portal over MQTT
// (sysmaker/<code>/<id>/cmd/<name>), a paired phone over Bluetooth, or the
// product itself (run_command). The product's handlers can tell them apart by
// Command::source, but needn't.
//
// The OS's own commands are portal-only: firmware, config, restart, crash and
// bluetooth_forget never run from anywhere else. identify runs the device's
// identify handler; any other name goes to its handler for that name, else to
// its handler for other commands.
#include <array>

#include "core/internal.h"

namespace sysmaker::core {

namespace {

constexpr const char *TAG = "command";

// Only the portal may send these.
constexpr std::array<std::string_view, 5> kPortalOnly = {"firmware", "config", "restart", "crash", "bluetooth_forget"};

const char *source_name(Source source)
{
    switch (source) {
    case Source::Bluetooth: return "bluetooth";
    case Source::Local: return "local";
    case Source::Portal:
    default: return "portal";
    }
}

void run_portal_command(std::string_view name, std::string_view payload, bool retained)
{
    if (name == "restart") {
        restart_board("restart command");
    } else if (name == "firmware") {
        link_firmware(payload);
    } else if (name == "config") {
        if (board_config_apply(payload)) {
            link_settings_changed();
            bluetooth_settings_changed();
        }
    } else if (retained) {
        // crash, bluetooth_forget: never from a retained message, which would
        // run them again on every connect.
        SM_LOGW(TAG, "ignoring a retained %.*s", static_cast<int>(name.size()), name.data());
    } else if (name == "crash") {
        crash_report_test_fault();
    } else if (name == "bluetooth_forget") {
        bluetooth_forget();
    }
}

}  // namespace

CommandResult command_run(Source source, std::string_view name, std::string_view payload, bool retained)
{
    SM_LOGI(TAG, "%s: %.*s", source_name(source), static_cast<int>(name.size()), name.data());
    for (const std::string_view portal_only : kPortalOnly) {
        if (name == portal_only) {
            if (source != Source::Portal) {
                SM_LOGW(TAG, "%.*s is only for the portal", static_cast<int>(name.size()), name.data());
                return CommandResult::NotAllowed;
            }
            run_portal_command(name, payload, retained);
            return CommandResult::Done;
        }
    }

    const Registry &r = registry();
    if (name == "identify") {
        if (!r.identify) {
            SM_LOGW(TAG, "this device has no way to identify itself");
            return CommandResult::Unknown;
        }
        r.identify();
        return CommandResult::Done;
    }
    Command command;
    command.name = name;
    command.payload = payload;
    command.retained = retained;
    command.source = source;
    for (const auto &[known, handler] : r.commands) {
        if (known == name && handler) {
            if (!handler(command)) {
                SM_LOGW(TAG, "unknown command");
                return CommandResult::Unknown;
            }
            return CommandResult::Done;
        }
    }
    if (!r.other_commands || !r.other_commands(command)) {
        SM_LOGW(TAG, "unknown command");
        return CommandResult::Unknown;
    }
    return CommandResult::Done;
}

}  // namespace sysmaker::core
