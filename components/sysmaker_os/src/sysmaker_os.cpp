// sysmaker::start(): brings the OS up in order, with the device's hooks.
#include "sysmaker/app.h"

#include "esp_err.h"
#include "esp_log.h"
#include "nvs_flash.h"

#include "board_config.h"
#include "crash_report.h"
#include "device_identity.h"
#include "net.h"
#include "sysmaker/debug_log.h"
#include "sysmaker/events.h"

namespace {

constexpr const char *TAG = "sysmaker";

const sysmaker::App kNoApp{};
const sysmaker::App *s_app = &kNoApp;

}  // namespace

namespace sysmaker {

void start(const App &app)
{
    s_app = &app;

    // First, so every log line can reach the debug log once it is on.
    debug_log_start();
    events_init();
    ESP_LOGI(TAG, "%s on SysMaker OS %s", app.name, version());

    // NVS holds the saved Wi-Fi network and the settings the portal sent.
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    // Device ID, hardware revision and MQTT certificate, from the factory partition.
    identity_load();
    // Telemetry and debug settings, as the portal last set them.
    board_config_load();
    // A crash before this boot, reported once connected.
    crash_report_load();

    if (app.start != nullptr) {
        app.start();
    }
    net_start();
}

const App &app()
{
    return *s_app;
}

const char *version()
{
    return SYSMAKER_OS_VERSION;
}

}  // namespace sysmaker
