// Setup portal: lists nearby networks, saves the chosen one, restarts to join it
// (restart_board "setup saved"). The portal hears of it after the next connect
// (setup.saved, kept in NVS over the restart).
#include "portal.h"
#include "sysmaker/app.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "lwip/inet.h"

#include "captive_dns.h"
#include "sysmaker/events.h"
#include "factory_wifi.h"
#include "mqtt_link.h"
#include "web_util.h"

namespace {

constexpr const char *TAG = "portal";
constexpr size_t kMaxNetworks = 20;

struct Network {
    std::string ssid;
    int rssi;
    bool open;
};

// Only touched from the server's single task, or before it starts.
std::vector<Network> s_networks;
std::string s_failure;
char s_portal_url[32];  // "http://4.3.2.1/"

void scan_networks()
{
    wifi_scan_config_t config = {};
    esp_err_t err = esp_wifi_scan_start(&config, true);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "scan failed: %s", esp_err_to_name(err));
        return;
    }
    uint16_t count = 0;
    esp_wifi_scan_get_ap_num(&count);
    std::vector<wifi_ap_record_t> records(count);
    if (count > 0) {
        esp_wifi_scan_get_ap_records(&count, records.data());
        records.resize(count);
    } else {
        esp_wifi_clear_ap_list();
    }
    std::sort(records.begin(), records.end(),
              [](const wifi_ap_record_t &a, const wifi_ap_record_t &b) { return a.rssi > b.rssi; });

    s_networks.clear();
    for (const wifi_ap_record_t &r : records) {
        const auto *raw = reinterpret_cast<const char *>(r.ssid);
        std::string ssid(raw, strnlen(raw, sizeof r.ssid));
        const bool duplicate = std::any_of(s_networks.begin(), s_networks.end(),
                                           [&](const Network &n) { return n.ssid == ssid; });
        if (ssid.empty() || duplicate) {
            continue;  // hidden network, or another access point of a mesh
        }
        s_networks.push_back({std::move(ssid), r.rssi, r.authmode == WIFI_AUTH_OPEN});
        if (s_networks.size() == kMaxNetworks) {
            break;
        }
    }
    ESP_LOGI(TAG, "found %u networks", static_cast<unsigned>(s_networks.size()));
}

const char *signal_word(int rssi)
{
    if (rssi >= -60) return "strong";
    if (rssi >= -72) return "good";
    return "weak";
}

esp_err_t setup_page(httpd_req_t *req, const std::string &error)
{
    std::string body;
    if (!error.empty()) {
        body += "<p class=\"err\">" + html_escape(error) + "</p>";
    } else if (!s_failure.empty()) {
        body += "<p class=\"err\">" + html_escape(s_failure) + "</p>";
    }
    body += "<p>Choose the Wi-Fi network this board should join.</p>"
            "<form method=\"post\" action=\"/save\">"
            "<label for=\"ssid\">Network</label><select id=\"ssid\" name=\"ssid\">";
    for (const Network &n : s_networks) {
        const std::string name = html_escape(n.ssid);
        body += "<option value=\"" + name + "\">" + name + " (" + signal_word(n.rssi) +
                (n.open ? ", open" : "") + ")</option>";
    }
    body += "<option value=\"\">Other (hidden network)</option></select>"
            "<label for=\"other\">Hidden network name</label>"
            "<input id=\"other\" name=\"other\" maxlength=\"32\" autocapitalize=\"none\" autocomplete=\"off\""
            " placeholder=\"Only for &quot;Other&quot;\">"
            "<label for=\"pass\">Password</label>"
            "<input id=\"pass\" name=\"pass\" type=\"password\" maxlength=\"64\" autocomplete=\"off\">"
            "<button type=\"submit\">Connect</button></form>"
            "<p class=\"muted\"><a href=\"/rescan\">Scan again</a> if your network isn't listed. "
            "This board only sees 2.4 GHz networks.</p>";
    return send_page(req, std::string(sysmaker::app().name) + " setup", body);
}

esp_err_t root_get(httpd_req_t *req)
{
    char host[64] = "";
    char agent[96] = "";
    httpd_req_get_hdr_value_str(req, "Host", host, sizeof host);
    httpd_req_get_hdr_value_str(req, "User-Agent", agent, sizeof agent);
    ESP_LOGI(TAG, "setup page opened (Host: %s, User-Agent: %s)", host, agent);
    return setup_page(req, "");
}

esp_err_t rescan_get(httpd_req_t *req)
{
    scan_networks();
    return redirect(req, "/");
}

void restart_cb(void *)
{
    restart_board("setup saved");
}

esp_err_t save_post(httpd_req_t *req)
{
    std::string body;
    if (!read_body(req, body, 512)) {
        return setup_page(req, "The form couldn't be read. Please try again.");
    }
    std::string ssid = form_value(body, "ssid");
    if (ssid.empty()) {
        ssid = form_value(body, "other");
    }
    const std::string pass = form_value(body, "pass");

    wifi_config_t config = {};
    if (ssid.empty() || ssid.size() > sizeof config.sta.ssid) {
        return setup_page(req, "Pick a network, or type the name of a hidden one (up to 32 characters).");
    }
    if (!pass.empty() && (pass.size() < 8 || pass.size() > sizeof config.sta.password)) {
        return setup_page(req, "Wi-Fi passwords are 8 to 64 characters. Leave it empty for an open network.");
    }

    memcpy(config.sta.ssid, ssid.data(), ssid.size());
    memcpy(config.sta.password, pass.data(), pass.size());
    // Never fall back to a weaker network with the same name.
    config.sta.threshold.authmode = pass.empty() ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;
    config.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    config.sta.pmf_cfg.capable = true;
    // The customer's own network is saved; the factory network goes away.
    esp_wifi_set_storage(WIFI_STORAGE_FLASH);
    factory_wifi_erase();
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &config);
    if (err != ESP_OK) {
        return setup_page(req, std::string("Couldn't save the network: ") + esp_err_to_name(err));
    }
    ESP_LOGI(TAG, "saved network \"%s\", restarting to join it", ssid.c_str());
    event_raise_after_restart("setup.saved", "Wi-Fi network saved on the setup page");

    const std::string msg =
        "<p class=\"ok\">Saved. The board is restarting to join <b>" + html_escape(ssid) + "</b>.</p>"
        "<p>This setup network will disappear. Once connected, the board's page is at "
        "<b>http://" CONFIG_NET_HOSTNAME ".local</b> from a device on that network.</p>"
        "<p class=\"muted\">If the setup network comes back after about a minute, the board couldn't "
        "join. Connect to it again and the page will say why.</p>";
    send_page(req, "Connecting", msg);

    // Restart shortly, after the page has gone out.
    esp_timer_create_args_t args = {};
    args.callback = restart_cb;
    args.name = "restart";
    esp_timer_handle_t timer = nullptr;
    if (esp_timer_create(&args, &timer) == ESP_OK) {
        esp_timer_start_once(timer, 1500 * 1000);
    }
    return ESP_OK;
}

// Phones check for a captive portal by fetching a known page, e.g.
// connectivitycheck.gstatic.com/generate_204 (Android) or
// captive.apple.com/hotspot-detect.html (iOS). Our DNS sends every name here,
// and anything but the expected answer makes the phone show the setup page.
//
// DHCP option 114 is deliberately not sent: it must point at an HTTPS JSON API
// (RFC 8908/8910), and pointing it at this HTML page, as the IDF example does,
// can make phones skip the probe above.
esp_err_t not_found(httpd_req_t *req, httpd_err_code_t)
{
    char host[64] = "";
    char agent[96] = "";
    httpd_req_get_hdr_value_str(req, "Host", host, sizeof host);
    httpd_req_get_hdr_value_str(req, "User-Agent", agent, sizeof agent);
    ESP_LOGI(TAG, "probe http://%s%s (User-Agent: %s) -> setup page", host, req->uri, agent);
    return redirect(req, s_portal_url);
}

}  // namespace

void portal_start(const std::string &failure)
{
    s_failure = failure;

    // The setup network uses 4.3.2.1 instead of the default 192.168.4.1.
    // Android 11+ treats a connectivity-check host that resolves to a private
    // address as "no internet" and skips its HTTP check, so it would never
    // notice the portal. The setup network has no internet anyway, so a public
    // address hides nothing (WLED uses the same one for the same reason).
    esp_netif_t *ap = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    esp_netif_ip_info_t ip = {};
    IP4_ADDR(&ip.ip, 4, 3, 2, 1);
    IP4_ADDR(&ip.gw, 4, 3, 2, 1);
    IP4_ADDR(&ip.netmask, 255, 255, 255, 0);
    esp_netif_dhcps_stop(ap);
    ESP_ERROR_CHECK(esp_netif_set_ip_info(ap, &ip));
    ESP_ERROR_CHECK(esp_netif_dhcps_start(ap));
    char ip_text[16];
    inet_ntoa_r(ip.ip.addr, ip_text, sizeof ip_text);
    snprintf(s_portal_url, sizeof s_portal_url, "http://%s/", ip_text);

    // DNS and HTTP go up first, so a phone that joins right away gets answers
    // to its portal check; the network scan (about 3 s) runs after.

    // Answer every name lookup with the board's address.
    captive_dns_start(ip.ip.addr);

    // Phones send lots of requests the server doesn't know; keep the log readable.
    esp_log_level_set("httpd_uri", ESP_LOG_ERROR);
    esp_log_level_set("httpd_txrx", ESP_LOG_ERROR);
    esp_log_level_set("httpd_parse", ESP_LOG_ERROR);

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_open_sockets = 10;
    config.lru_purge_enable = true;
    config.stack_size = 6144;
    httpd_handle_t server = nullptr;
    ESP_ERROR_CHECK(httpd_start(&server, &config));

    httpd_uri_t root = {};
    root.uri = "/";
    root.method = HTTP_GET;
    root.handler = root_get;
    httpd_register_uri_handler(server, &root);

    httpd_uri_t rescan = {};
    rescan.uri = "/rescan";
    rescan.method = HTTP_GET;
    rescan.handler = rescan_get;
    httpd_register_uri_handler(server, &rescan);

    httpd_uri_t save = {};
    save.uri = "/save";
    save.method = HTTP_POST;
    save.handler = save_post;
    httpd_register_uri_handler(server, &save);

    httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, not_found);
    ESP_LOGI(TAG, "setup page ready at %s", s_portal_url);

    // The page is served from the server task, which also runs rescans, so the
    // list is never read while it's being rebuilt. httpd_queue_work runs the
    // scan on that task too.
    httpd_queue_work(server, [](void *) { scan_networks(); }, nullptr);
}
