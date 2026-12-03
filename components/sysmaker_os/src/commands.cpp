// command_run(): every transport's commands go through here (commands.h).
#include "commands.h"
#include "sysmaker/app.h"

#include <array>
#include <string_view>

#include "esp_log.h"

#include "bluetooth.h"
#include "board_config.h"
#include "crash_report.h"
#include "mqtt_link.h"

namespace {

constexpr const char *TAG = "command";

// Only the portal may send these.
constexpr std::array<std::string_view, 5> kPortalOnly = {"firmware", "config", "restart", "crash", "bluetooth_forget"};

const char *source_name(CommandSource source)
{
    return source == CommandSource::Bluetooth ? "bluetooth" : "portal";
}

void run_portal_command(std::string_view name, std::string_view payload, bool retained)
{
    if (name == "restart") {
        restart_board("restart command");
    } else if (name == "firmware") {
        mqtt_link_firmware(payload);
    } else if (name == "config") {
        if (board_config_apply(payload)) {
            mqtt_link_settings_changed();
            bluetooth_settings_changed();
        }
    } else if (retained) {
        // crash, bluetooth_forget: never from a retained message, which would
        // run them again on every connect.
        ESP_LOGW(TAG, "ignoring a retained %.*s", static_cast<int>(name.size()), name.data());
    } else if (name == "crash") {
        crash_report_test_fault();
    } else if (name == "bluetooth_forget") {
        bluetooth_forget();
    }
}

}  // namespace

CommandResult command_run(CommandSource source, std::string_view name, std::string_view payload, bool retained)
{
    ESP_LOGI(TAG, "%s: %.*s", source_name(source), static_cast<int>(name.size()), name.data());
    for (const std::string_view portal_only : kPortalOnly) {
        if (name == portal_only) {
            if (source != CommandSource::Portal) {
                ESP_LOGW(TAG, "%.*s is only for the portal", static_cast<int>(name.size()), name.data());
                return CommandResult::NotAllowed;
            }
            run_portal_command(name, payload, retained);
            return CommandResult::Done;
        }
    }

    const sysmaker::App &app = sysmaker::app();
    if (name == "identify") {
        if (app.identify == nullptr) {
            ESP_LOGW(TAG, "this device has no way to identify itself");
            return CommandResult::Unknown;
        }
        app.identify();
        return CommandResult::Done;
    }
    if (app.command == nullptr || !app.command(name, payload, retained)) {
        ESP_LOGW(TAG, "unknown command");
        return CommandResult::Unknown;
    }
    return CommandResult::Done;
}
