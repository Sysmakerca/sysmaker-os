// SysMaker OS 1.x's device API (sysmaker/app.h, events.h, debug_log.h) on top
// of 2.0's: App's hooks are registered through the new calls, so a 1.x device
// behaves as before, on the wire too.
#include "sysmaker/app.h"
#include "sysmaker/debug_log.h"
#include "sysmaker/events.h"

#include <cstring>

#include "core/internal.h"
#include "core/json_access.h"
#include "sdkconfig.h"

namespace sysmaker {

namespace {

const App kNoApp{};
const App *s_app = &kNoApp;

}  // namespace

void start(const App &app)
{
    s_app = &app;

    // The order of 1.x: the OS's telemetry fields, then the device's, which
    // App::telemetry fills in itself.
    if (app.telemetry_fields != nullptr) {
        for (const char *const *field = app.telemetry_fields; *field != nullptr; field++) {
            telemetry::add(*field, nullptr);
        }
    }
    if (app.telemetry != nullptr) {
        telemetry::on_collect([](Json &telemetry) {
            s_app->telemetry(static_cast<cJSON *>(JsonAccess::node(telemetry)),
                             [](const char *field) { return telemetry::wanted(field); });
        });
    }
    if (app.command != nullptr) {
        on_other_commands([](const Command &command) {
            return s_app->command(command.name, command.payload, command.retained);
        });
    }
    if (app.identify != nullptr) {
        on_identify([] { s_app->identify(); });
    }
    if (app.status != nullptr) {
        state::on_report([](Json &state) { s_app->status(static_cast<cJSON *>(JsonAccess::node(state))); });
    }

    static Device device;
    device.name = app.name;
    device.manifest = app.manifest;
    if (app.start != nullptr) {
        device.start = [] { s_app->start(); };
    }
    if (app.page != nullptr) {
        device.page = [](std::vector<PageRow> &rows) { s_app->page(rows); };
    }
    start(device);
}

const App &app()
{
    return *s_app;
}

}  // namespace sysmaker

void event_raise(const char *type, const char *message, cJSON *data)
{
    sysmaker::core::event_raise(type, message, data);
}

void event_raise_after_restart(const char *type, const char *message, cJSON *data)
{
    sysmaker::core::event_raise_after_restart(type, message, data);
}

char *event_json(const char *type, const char *message, cJSON *data)
{
    const std::string text = sysmaker::core::event_json(type, message, data);
    char *out = static_cast<char *>(cJSON_malloc(text.size() + 1));
    if (out != nullptr) {
        memcpy(out, text.c_str(), text.size() + 1);
    }
    return out;
}

int64_t board_time()
{
    return sysmaker::core::board_time();
}

void add_board_time(cJSON *json)
{
    sysmaker::core::add_board_time(json);
}

void debug_report(esp_log_level_t level, const char *tag, const char *message, std::optional<double> value)
{
    sysmaker::LogLevel to = sysmaker::LogLevel::Info;
    switch (level) {
    case ESP_LOG_NONE: to = sysmaker::LogLevel::None; break;
    case ESP_LOG_ERROR: to = sysmaker::LogLevel::Error; break;
    case ESP_LOG_WARN: to = sysmaker::LogLevel::Warn; break;
    case ESP_LOG_INFO: to = sysmaker::LogLevel::Info; break;
    case ESP_LOG_DEBUG: to = sysmaker::LogLevel::Debug; break;
    default: to = sysmaker::LogLevel::Verbose; break;
    }
    sysmaker::core::debug_report(to, tag, message, value);
}
