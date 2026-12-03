// Station-mode web page. Read-only: changing the Wi-Fi network is done on the
// board itself (hold BOOT for 5 s), and firmware comes from the platform.
#include "sysmaker/app.h"
#include "web.h"

#include <cinttypes>
#include <cstring>
#include <string>

#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_timer.h"
#include "esp_wifi.h"

#include "device_identity.h"
#include "mqtt_link.h"
#include "ota.h"
#include "web_util.h"

namespace {

constexpr const char *TAG = "web";

std::string row(const char *name, const std::string &value_html)
{
    return std::string("<tr><td>") + name + "</td><td>" + value_html + "</td></tr>";
}

std::string uptime_text()
{
    const int64_t minutes = esp_timer_get_time() / 60000000;
    if (minutes < 60) {
        return std::to_string(minutes) + " min";
    }
    if (minutes < 24 * 60) {
        return std::to_string(minutes / 60) + " h " + std::to_string(minutes % 60) + " min";
    }
    return std::to_string(minutes / (24 * 60)) + " d " + std::to_string(minutes / 60 % 24) + " h";
}

std::string network_text()
{
    wifi_ap_record_t ap = {};
    if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) {
        return "not connected";
    }
    const auto *raw = reinterpret_cast<const char *>(ap.ssid);
    return html_escape(std::string(raw, strnlen(raw, sizeof ap.ssid))) + " (" + std::to_string(ap.rssi) + " dBm)";
}

std::string ip_text()
{
    esp_netif_ip_info_t ip = {};
    esp_netif_get_ip_info(esp_netif_get_handle_from_ifkey("WIFI_STA_DEF"), &ip);
    char text[16];
    snprintf(text, sizeof text, IPSTR, IP2STR(&ip.ip));
    return text;
}

esp_err_t root_get(httpd_req_t *req)
{
    const esp_app_desc_t *app = esp_app_get_description();
    const esp_partition_t *slot = esp_ota_get_running_partition();
    const bool updating = ota_running();
    const DeviceIdentity &device = identity();

    std::string body = "<table>";
    body += row("Device ID", device.provisioned() ? html_escape(device.device_id) : "not provisioned");
    if (device.provisioned()) {
        body += row("Hardware", html_escape(device.hardware_revision));
    }
    body += row("MQTT", html_escape(mqtt_link_state()));
    if (sysmaker::app().page != nullptr) {
        std::vector<sysmaker::PageRow> rows;
        sysmaker::app().page(rows);
        for (const auto &[label, value] : rows) {
            body += row(html_escape(label).c_str(), html_escape(value));
        }
    }
    body += row("Firmware", html_escape(app->version) + " (SysMaker OS " + sysmaker::version() + ")");
    body += row("Built", html_escape(std::string(app->date) + " " + app->time));
    body += row("App slot", html_escape(slot->label));
    body += row("Network", network_text());
    body += row("IP address", ip_text());
    body += row("Uptime", uptime_text());
    body += row("Free memory", std::to_string(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024) + " KB + " +
                                   std::to_string(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024) + " KB PSRAM");
    body += "</table>";

    body += "<h2>Firmware update</h2>";
    body += "<p>" + html_escape(ota_status()) + "</p>";
    body += "<p class=\"muted\">The SysMaker platform decides which firmware this board runs, and sends "
            "updates over MQTT.</p>";
    body += "<p class=\"muted\">To move the board to another Wi-Fi network, hold its BOOT button "
            "for 5 seconds. It restarts into setup mode.</p>";

    // While an update runs, refresh so the progress and restart show up.
    return send_page(req, sysmaker::app().name, body, updating ? 2 : 0);
}

}  // namespace

void web_start()
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 6144;
    config.lru_purge_enable = true;
    httpd_handle_t server = nullptr;
    ESP_ERROR_CHECK(httpd_start(&server, &config));

    httpd_uri_t root = {};
    root.uri = "/";
    root.method = HTTP_GET;
    root.handler = root_get;
    httpd_register_uri_handler(server, &root);

    ESP_LOGI(TAG, "web page started on port %d", config.server_port);
}
