// Setup portal: lists nearby networks, saves the chosen one, restarts to join it
// (restart_board "setup saved"). The portal hears of it after the next connect
// (setup.saved, kept in NVS over the restart).
//
// Next to the page, a JSON API for the customer's app, which joins the setup
// network to claim the board and give it the home network:
//   GET  /api/v1/info      the board's info (device_info.h)
//   POST /api/v1/claim     {"nonce":"…"} -> {"device_id","nonce","signature"} (claim.h);
//                          400 for a bad nonce, 409 on a board without credentials
//   GET  /api/v1/networks  [{"ssid","rssi","secure"}], strongest first, from the
//                          last scan (?rescan=1 scans again, about 3 s)
//   POST /api/v1/wifi      {"ssid","password"}: saved as the setup page does, then
//                          {"ok":true} and a restart; 400 {"error"} when it can't be
//
// The same four, over Bluetooth, are portal_setup_request (portal.h).
#include "portal.h"
#include "sysmaker/app.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "cJSON.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "lwip/inet.h"

#include "captive_dns.h"
#include "claim.h"
#include "device_identity.h"
#include "device_info.h"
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
httpd_handle_t s_server = nullptr;  // set once, then only read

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

// Restarts shortly, after the answer has gone out (over Bluetooth, the phone
// still has to read it).
void restart_soon(int delay_ms = 1500)
{
    esp_timer_create_args_t args = {};
    args.callback = restart_cb;
    args.name = "restart";
    esp_timer_handle_t timer = nullptr;
    if (esp_timer_create(&args, &timer) == ESP_OK) {
        esp_timer_start_once(timer, delay_ms * 1000LL);
    }
}

// Saves the customer's network as the board's own; the factory network goes
// away, and the portal hears setup.saved after the next connect. Returns what
// is wrong, or "" when it's saved.
std::string save_network(const std::string &ssid, const std::string &pass, const char *event_message)
{
    wifi_config_t config = {};
    if (ssid.empty() || ssid.size() > sizeof config.sta.ssid) {
        return "Pick a network, or type the name of a hidden one (up to 32 characters).";
    }
    if (!pass.empty() && (pass.size() < 8 || pass.size() > sizeof config.sta.password)) {
        return "Wi-Fi passwords are 8 to 64 characters. Leave it empty for an open network.";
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
        return std::string("Couldn't save the network: ") + esp_err_to_name(err);
    }
    ESP_LOGI(TAG, "saved network \"%s\", restarting to join it", ssid.c_str());
    event_raise_after_restart("setup.saved", event_message);
    return {};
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
    const std::string error = save_network(ssid, form_value(body, "pass"), "Wi-Fi network saved on the setup page");
    if (!error.empty()) {
        return setup_page(req, error);
    }

    const std::string msg =
        "<p class=\"ok\">Saved. The board is restarting to join <b>" + html_escape(ssid) + "</b>.</p>"
        "<p>This setup network will disappear. Once connected, the board's page is at "
        "<b>http://" CONFIG_NET_HOSTNAME ".local</b> from a device on that network.</p>"
        "<p class=\"muted\">If the setup network comes back after about a minute, the board couldn't "
        "join. Connect to it again and the page will say why.</p>";
    send_page(req, "Connecting", msg);
    restart_soon();
    return ESP_OK;
}

// The request's JSON object, or nullptr (after answering 400) when it isn't one.
cJSON *read_json(httpd_req_t *req)
{
    std::string body;
    cJSON *json = read_body(req, body, 512) ? cJSON_ParseWithLength(body.data(), body.size()) : nullptr;
    if (!cJSON_IsObject(json)) {
        cJSON_Delete(json);
        send_json_error(req, "400 Bad Request", "The body must be a JSON object.");
        return nullptr;
    }
    return json;
}

esp_err_t api_info_get(httpd_req_t *req)
{
    return send_json(req, "200 OK", device_info_json());
}

esp_err_t api_claim_post(httpd_req_t *req)
{
    cJSON *json = read_json(req);
    if (json == nullptr) {
        return ESP_OK;
    }
    const cJSON *nonce_item = cJSON_GetObjectItemCaseSensitive(json, "nonce");
    const std::string nonce = cJSON_IsString(nonce_item) ? nonce_item->valuestring : "";
    cJSON_Delete(json);
    if (!claim_nonce_valid(nonce)) {
        return send_json_error(req, "400 Bad Request", "nonce must be 16 to 64 characters of A-Z, a-z, 0-9, _ and -.");
    }
    if (!identity().has_mqtt_credentials()) {
        return send_json_error(req, "409 Conflict", "This board has no credentials to sign with (not provisioned).");
    }
    const std::string signature = claim_signature(nonce);
    if (signature.empty()) {
        return send_json_error(req, "500 Internal Server Error", "The board couldn't sign the claim.");
    }
    cJSON *answer = cJSON_CreateObject();
    cJSON_AddStringToObject(answer, "device_id", identity().device_id.c_str());
    cJSON_AddStringToObject(answer, "nonce", nonce.c_str());
    cJSON_AddStringToObject(answer, "signature", signature.c_str());
    return send_json(req, "200 OK", answer);
}

esp_err_t api_networks_get(httpd_req_t *req)
{
    char query[32] = "";
    char rescan[8] = "";
    if (httpd_req_get_url_query_str(req, query, sizeof query) == ESP_OK &&
        httpd_query_key_value(query, "rescan", rescan, sizeof rescan) == ESP_OK && strcmp(rescan, "1") == 0) {
        scan_networks();
    }
    cJSON *list = cJSON_CreateArray();
    for (const Network &n : s_networks) {
        cJSON *network = cJSON_CreateObject();
        cJSON_AddStringToObject(network, "ssid", n.ssid.c_str());
        cJSON_AddNumberToObject(network, "rssi", n.rssi);
        cJSON_AddBoolToObject(network, "secure", !n.open);
        cJSON_AddItemToArray(list, network);
    }
    return send_json(req, "200 OK", list);
}

esp_err_t api_wifi_post(httpd_req_t *req)
{
    cJSON *json = read_json(req);
    if (json == nullptr) {
        return ESP_OK;
    }
    const cJSON *ssid = cJSON_GetObjectItemCaseSensitive(json, "ssid");
    const cJSON *password = cJSON_GetObjectItemCaseSensitive(json, "password");
    const std::string error = save_network(cJSON_IsString(ssid) ? ssid->valuestring : "",
                                           cJSON_IsString(password) ? password->valuestring : "",
                                           "Wi-Fi network saved by the app on the setup network");
    cJSON_Delete(json);
    if (!error.empty()) {
        return send_json_error(req, "400 Bad Request", error.c_str());
    }
    cJSON *answer = cJSON_CreateObject();
    cJSON_AddTrueToObject(answer, "ok");
    send_json(req, "200 OK", answer);
    restart_soon();
    return ESP_OK;
}

// --- Setup over Bluetooth ------------------------------------------------------

std::string print(cJSON *json)
{
    char *text = cJSON_PrintUnformatted(json);
    cJSON_Delete(json);
    std::string out = text != nullptr ? text : "{}";
    cJSON_free(text);
    return out;
}

// {"error":"<message>","code":"<code>"}: the HTTP API's status, as a word.
std::string setup_error(const char *code, const char *message)
{
    cJSON *answer = cJSON_CreateObject();
    cJSON_AddStringToObject(answer, "error", message);
    cJSON_AddStringToObject(answer, "code", code);
    return print(answer);
}

// /api/v1/info, and that the board is in setup mode, with why its saved
// network didn't work (null when none was saved).
std::string setup_info()
{
    cJSON *info = cJSON_Parse(device_info_json().c_str());
    if (!cJSON_IsObject(info)) {
        cJSON_Delete(info);
        info = cJSON_CreateObject();
    }
    cJSON_AddTrueToObject(info, "setup");
    if (s_failure.empty()) {
        cJSON_AddNullToObject(info, "failure");
    } else {
        cJSON_AddStringToObject(info, "failure", s_failure.c_str());
    }
    return print(info);
}

std::string setup_claim(const cJSON *request)
{
    const cJSON *nonce_item = cJSON_GetObjectItemCaseSensitive(request, "nonce");
    const std::string nonce = cJSON_IsString(nonce_item) ? nonce_item->valuestring : "";
    if (!claim_nonce_valid(nonce)) {
        return setup_error("invalid", "nonce must be 16 to 64 characters of A-Z, a-z, 0-9, _ and -.");
    }
    if (!identity().has_mqtt_credentials()) {
        return setup_error("unprovisioned", "This board has no credentials to sign with (not provisioned).");
    }
    const std::string signature = claim_signature(nonce);
    if (signature.empty()) {
        return setup_error("failed", "The board couldn't sign the claim.");
    }
    cJSON *answer = cJSON_CreateObject();
    cJSON_AddStringToObject(answer, "device_id", identity().device_id.c_str());
    cJSON_AddStringToObject(answer, "nonce", nonce.c_str());
    cJSON_AddStringToObject(answer, "signature", signature.c_str());
    return print(answer);
}

// A page of the networks, from `from` on, as many as fit one answer:
// {"networks":[…],"next":<where the next page starts, or null>}.
std::string setup_networks(const cJSON *request)
{
    if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(request, "rescan"))) {
        scan_networks();
    }
    const cJSON *from_item = cJSON_GetObjectItemCaseSensitive(request, "from");
    const size_t from = cJSON_IsNumber(from_item) && from_item->valuedouble > 0 ? static_cast<size_t>(from_item->valuedouble) : 0;
    // {"networks":[],"next":null} and a comma per network: room to spare.
    constexpr size_t kFrame = 40;
    std::string items;
    size_t next = from;
    for (; next < s_networks.size(); next++) {
        const Network &n = s_networks[next];
        cJSON *network = cJSON_CreateObject();
        cJSON_AddStringToObject(network, "ssid", n.ssid.c_str());
        cJSON_AddNumberToObject(network, "rssi", n.rssi);
        cJSON_AddBoolToObject(network, "secure", !n.open);
        const std::string item = print(network);
        if (!items.empty() && items.size() + item.size() + kFrame > kSetupAnswerMax) {
            break;
        }
        items += (items.empty() ? "" : ",") + item;
    }
    const std::string rest = next < s_networks.size() ? std::to_string(next) : "null";
    return "{\"networks\":[" + items + "],\"next\":" + rest + "}";
}

std::string setup_wifi(const cJSON *request)
{
    const cJSON *ssid = cJSON_GetObjectItemCaseSensitive(request, "ssid");
    const cJSON *password = cJSON_GetObjectItemCaseSensitive(request, "password");
    const std::string error = save_network(cJSON_IsString(ssid) ? ssid->valuestring : "",
                                           cJSON_IsString(password) ? password->valuestring : "",
                                           "Wi-Fi network saved by the app over Bluetooth");
    if (!error.empty()) {
        return setup_error("invalid", error.c_str());
    }
    restart_soon(3000);
    return R"({"ok":true})";
}

std::string setup_answer(const std::string &text)
{
    cJSON *request = cJSON_ParseWithLength(text.data(), text.size());
    const cJSON *op = cJSON_GetObjectItemCaseSensitive(request, "op");
    std::string answer;
    if (!cJSON_IsObject(request) || !cJSON_IsString(op)) {
        answer = setup_error("invalid", R"(A request is {"op":"info"|"claim"|"networks"|"wifi", …}.)");
    } else if (strcmp(op->valuestring, "info") == 0) {
        answer = setup_info();
    } else if (strcmp(op->valuestring, "claim") == 0) {
        answer = setup_claim(request);
    } else if (strcmp(op->valuestring, "networks") == 0) {
        answer = setup_networks(request);
    } else if (strcmp(op->valuestring, "wifi") == 0) {
        answer = setup_wifi(request);
    } else {
        answer = setup_error("unknown", "This board doesn't know that request; it may need a firmware update.");
    }
    cJSON_Delete(request);
    if (answer.size() > kSetupAnswerMax) {
        answer = setup_error("failed", "The answer didn't fit.");
    }
    return answer;
}

struct SetupJob {
    std::string request;
    void (*done)(void *, const std::string &);
    void *context;
};

void run_setup_job(void *arg)
{
    SetupJob *job = static_cast<SetupJob *>(arg);
    job->done(job->context, setup_answer(job->request));
    delete job;
}

void add_handler(httpd_handle_t server, const char *uri, httpd_method_t method, esp_err_t (*handler)(httpd_req_t *))
{
    httpd_uri_t entry = {};
    entry.uri = uri;
    entry.method = method;
    entry.handler = handler;
    httpd_register_uri_handler(server, &entry);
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
    config.max_uri_handlers = 12;
    config.lru_purge_enable = true;
    config.stack_size = 8192;  // the claim's ECDSA signature
    httpd_handle_t server = nullptr;
    ESP_ERROR_CHECK(httpd_start(&server, &config));
    s_server = server;

    add_handler(server, "/", HTTP_GET, root_get);
    add_handler(server, "/rescan", HTTP_GET, rescan_get);
    add_handler(server, "/save", HTTP_POST, save_post);
    add_handler(server, "/api/v1/info", HTTP_GET, api_info_get);
    add_handler(server, "/api/v1/claim", HTTP_POST, api_claim_post);
    add_handler(server, "/api/v1/networks", HTTP_GET, api_networks_get);
    add_handler(server, "/api/v1/wifi", HTTP_POST, api_wifi_post);

    httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, not_found);
    ESP_LOGI(TAG, "setup page ready at %s", s_portal_url);

    // The page is served from the server task, which also runs rescans, so the
    // list is never read while it's being rebuilt. httpd_queue_work runs the
    // scan on that task too.
    httpd_queue_work(server, [](void *) { scan_networks(); }, nullptr);
}

bool portal_setup_request(std::string request, void (*done)(void *context, const std::string &answer), void *context)
{
    if (s_server == nullptr) {
        return false;
    }
    auto *job = new SetupJob{std::move(request), done, context};
    if (httpd_queue_work(s_server, run_setup_job, job) != ESP_OK) {
        delete job;
        return false;
    }
    return true;
}
