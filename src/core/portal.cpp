// Setup portal: lists nearby networks, saves the chosen one, restarts to join it
// (restart_board "setup saved"). The portal hears of it after the next connect
// (setup.saved, kept over the restart).
//
// Next to the page, a JSON API for the customer's app, which joins the setup
// network to claim the board and give it the home network:
//   GET  /api/v1/info      the board's info (device_info.cpp)
//   POST /api/v1/claim     {"nonce":"…"} -> {"device_id","nonce","signature"} (claim.cpp);
//                          400 for a bad nonce, 409 on a board without credentials
//   GET  /api/v1/networks  [{"ssid","rssi","secure"}], strongest first, from the
//                          last scan (?rescan=1 scans again, about 3 s)
//   POST /api/v1/wifi      {"ssid","password"}: saved as the setup page does, then
//                          {"ok":true} and a restart; 400 {"error"} when it can't be
//
// The same four, over Bluetooth, are portal_setup_request.
#include <algorithm>
#include <cstring>

#include "core/internal.h"

namespace sysmaker::core {

namespace {

constexpr const char *TAG = "portal";
constexpr size_t kMaxNetworks = 20;

// Only touched from the server's single task, or before it starts.
std::vector<port::WifiNetwork> s_networks;
std::string s_failure;
std::string s_portal_url;  // "http://4.3.2.1/"
std::unique_ptr<port::HttpServer> s_server;  // set once, then only read

void scan_networks()
{
    std::vector<port::WifiNetwork> records = P().wifi->scan();
    std::stable_sort(records.begin(), records.end(),
                     [](const port::WifiNetwork &a, const port::WifiNetwork &b) { return a.rssi > b.rssi; });
    s_networks.clear();
    for (port::WifiNetwork &record : records) {
        const bool duplicate = std::any_of(s_networks.begin(), s_networks.end(),
                                           [&](const port::WifiNetwork &n) { return n.ssid == record.ssid; });
        if (record.ssid.empty() || duplicate) {
            continue;  // hidden network, or another access point of a mesh
        }
        s_networks.push_back(std::move(record));
        if (s_networks.size() == kMaxNetworks) {
            break;
        }
    }
    SM_LOGI(TAG, "found %u networks", static_cast<unsigned>(s_networks.size()));
}

const char *signal_word(int rssi)
{
    if (rssi >= -60) return "strong";
    if (rssi >= -72) return "good";
    return "weak";
}

port::HttpResponse setup_page(const std::string &error)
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
    for (const port::WifiNetwork &n : s_networks) {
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
    return page_response(registry().name + " setup", body);
}

std::string header_text(port::HttpRequest &request, const char *name, size_t max)
{
    std::string value = request.header(name);
    if (value.size() > max) {
        value.resize(max);  // as the fixed buffers they always were
    }
    return value;
}

port::HttpResponse root_get(port::HttpRequest &request)
{
    SM_LOGI(TAG, "setup page opened (Host: %s, User-Agent: %s)", header_text(request, "Host", 63).c_str(),
            header_text(request, "User-Agent", 95).c_str());
    return setup_page("");
}

port::HttpResponse rescan_get(port::HttpRequest &)
{
    scan_networks();
    return redirect_response("/");
}

// Restarts shortly, after the answer has gone out (over Bluetooth, the phone
// still has to read it).
void restart_soon(uint32_t delay_ms = 1500)
{
    os_timers().add(delay_ms, 0, [] { restart_board("setup saved"); });
}

// Saves the customer's network as the board's own; the factory network goes
// away, and the portal hears setup.saved after the next connect. Returns what
// is wrong, or "" when it's saved.
std::string save_network(const std::string &ssid, const std::string &pass, const char *event_message)
{
    if (ssid.empty() || ssid.size() > 32) {
        return "Pick a network, or type the name of a hidden one (up to 32 characters).";
    }
    if (!pass.empty() && (pass.size() < 8 || pass.size() > 64)) {
        return "Wi-Fi passwords are 8 to 64 characters. Leave it empty for an open network.";
    }
    // The customer's own network is saved; the factory network goes away.
    factory_wifi_erase();
    const std::string error = P().wifi->save(ssid, pass);
    if (!error.empty()) {
        return "Couldn't save the network: " + error;
    }
    SM_LOGI(TAG, "saved network \"%s\", restarting to join it", ssid.c_str());
    event_raise_after_restart("setup.saved", event_message);
    return {};
}

port::HttpResponse save_post(port::HttpRequest &request)
{
    std::string body;
    if (!request.body(body, 512)) {
        return setup_page("The form couldn't be read. Please try again.");
    }
    std::string ssid = form_value(body, "ssid");
    if (ssid.empty()) {
        ssid = form_value(body, "other");
    }
    const std::string error = save_network(ssid, form_value(body, "pass"), "Wi-Fi network saved on the setup page");
    if (!error.empty()) {
        return setup_page(error);
    }

    const std::string msg =
        "<p class=\"ok\">Saved. The board is restarting to join <b>" + html_escape(ssid) + "</b>.</p>"
        "<p>This setup network will disappear. Once connected, the board's page is at "
        "<b>http://" + html_escape(options().hostname) + ".local</b> from a device on that network.</p>"
        "<p class=\"muted\">If the setup network comes back after about a minute, the board couldn't "
        "join. Connect to it again and the page will say why.</p>";
    restart_soon();
    return page_response("Connecting", msg);
}

// The request's JSON object, or nullptr (with `error` set) when it isn't one.
cJSON *read_json(port::HttpRequest &request, port::HttpResponse &error)
{
    std::string body;
    cJSON *json = request.body(body, 512) ? cJSON_ParseWithLength(body.data(), body.size()) : nullptr;
    if (!cJSON_IsObject(json)) {
        cJSON_Delete(json);
        error = json_error("400 Bad Request", "The body must be a JSON object.");
        return nullptr;
    }
    return json;
}

port::HttpResponse api_info_get(port::HttpRequest &)
{
    return json_response("200 OK", device_info_json());
}

port::HttpResponse api_claim_post(port::HttpRequest &request)
{
    port::HttpResponse error;
    cJSON *json = read_json(request, error);
    if (json == nullptr) {
        return error;
    }
    const cJSON *nonce_item = cJSON_GetObjectItemCaseSensitive(json, "nonce");
    const std::string nonce = cJSON_IsString(nonce_item) ? nonce_item->valuestring : "";
    cJSON_Delete(json);
    if (!claim_nonce_valid(nonce)) {
        return json_error("400 Bad Request", "nonce must be 16 to 64 characters of A-Z, a-z, 0-9, _ and -.");
    }
    if (!identity().has_mqtt_credentials()) {
        return json_error("409 Conflict", "This board has no credentials to sign with (not provisioned).");
    }
    const std::string signature = claim_signature(nonce);
    if (signature.empty()) {
        return json_error("500 Internal Server Error", "The board couldn't sign the claim.");
    }
    cJSON *answer = cJSON_CreateObject();
    cJSON_AddStringToObject(answer, "device_id", identity().device_id.c_str());
    cJSON_AddStringToObject(answer, "nonce", nonce.c_str());
    cJSON_AddStringToObject(answer, "signature", signature.c_str());
    return json_response("200 OK", answer);
}

port::HttpResponse api_networks_get(port::HttpRequest &request)
{
    if (request.query("rescan") == "1") {
        scan_networks();
    }
    cJSON *list = cJSON_CreateArray();
    for (const port::WifiNetwork &n : s_networks) {
        cJSON *network = cJSON_CreateObject();
        cJSON_AddStringToObject(network, "ssid", n.ssid.c_str());
        cJSON_AddNumberToObject(network, "rssi", n.rssi);
        cJSON_AddBoolToObject(network, "secure", !n.open);
        cJSON_AddItemToArray(list, network);
    }
    return json_response("200 OK", list);
}

port::HttpResponse api_wifi_post(port::HttpRequest &request)
{
    port::HttpResponse error;
    cJSON *json = read_json(request, error);
    if (json == nullptr) {
        return error;
    }
    const cJSON *ssid = cJSON_GetObjectItemCaseSensitive(json, "ssid");
    const cJSON *password = cJSON_GetObjectItemCaseSensitive(json, "password");
    const std::string problem = save_network(cJSON_IsString(ssid) ? ssid->valuestring : "",
                                             cJSON_IsString(password) ? password->valuestring : "",
                                             "Wi-Fi network saved by the app on the setup network");
    cJSON_Delete(json);
    if (!problem.empty()) {
        return json_error("400 Bad Request", problem.c_str());
    }
    cJSON *answer = cJSON_CreateObject();
    cJSON_AddTrueToObject(answer, "ok");
    restart_soon();
    return json_response("200 OK", answer);
}

// --- Setup over Bluetooth ------------------------------------------------------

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
    const size_t from =
        cJSON_IsNumber(from_item) && from_item->valuedouble > 0 ? static_cast<size_t>(from_item->valuedouble) : 0;
    // {"networks":[],"next":null} and a comma per network: room to spare.
    constexpr size_t kFrame = 40;
    std::string items;
    size_t next = from;
    for (; next < s_networks.size(); next++) {
        const port::WifiNetwork &n = s_networks[next];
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

// Phones check for a captive portal by fetching a known page, e.g.
// connectivitycheck.gstatic.com/generate_204 (Android) or
// captive.apple.com/hotspot-detect.html (iOS). Our DNS sends every name here,
// and anything but the expected answer makes the phone show the setup page.
//
// DHCP option 114 is deliberately not sent: it must point at an HTTPS JSON API
// (RFC 8908/8910), and pointing it at this HTML page, as the IDF example does,
// can make phones skip the probe above.
port::HttpResponse not_found(port::HttpRequest &request)
{
    SM_LOGI(TAG, "probe http://%s%s (User-Agent: %s) -> setup page", header_text(request, "Host", 63).c_str(),
            request.uri().c_str(), header_text(request, "User-Agent", 95).c_str());
    return redirect_response(s_portal_url);
}

}  // namespace

void portal_start(const std::string &failure)
{
    s_failure = failure;

    // The setup network uses 4.3.2.1 instead of the default 192.168.4.1.
    // Android 11+ treats a connectivity-check host that resolves to a private
    // address as "no internet" and skips its HTTP check, so it would never
    // notice the portal. The setup network has no internet anyway, so a public
    // address hides nothing (WLED uses the same one for the same reason). The
    // port gave the setup network that address (net.cpp).
    constexpr uint32_t kIp = 0x01020304;
    s_portal_url = "http://" + ip_text(kIp) + "/";

    // DNS and HTTP go up first, so a phone that joins right away gets answers
    // to its portal check; the network scan (about 3 s) runs after.

    // Answer every name lookup with the board's address.
    P().wifi->start_dns([](const uint8_t *query, size_t length, uint8_t *reply, size_t size) {
        return captive_dns_answer(kIp, query, length, reply, size);
    });

    // Phones send lots of requests the server doesn't know; keep the log readable.
    P().log->set_tag_level("httpd_uri", LogLevel::Error);
    P().log->set_tag_level("httpd_txrx", LogLevel::Error);
    P().log->set_tag_level("httpd_parse", LogLevel::Error);

    if (P().http == nullptr) {
        SM_LOGW(TAG, "this port has no web server: setup over Bluetooth only");
        return;
    }
    port::HttpServerConfig config;
    config.max_sockets = 10;
    config.max_handlers = 12;
    config.purge_oldest = true;
    config.stack = 8192;  // the claim's ECDSA signature
    s_server = P().http->start_server(config);
    if (s_server == nullptr) {
        SM_LOGE(TAG, "the setup page didn't start");
        return;
    }

    s_server->handle(port::HttpMethod::Get, "/", root_get);
    s_server->handle(port::HttpMethod::Get, "/rescan", rescan_get);
    s_server->handle(port::HttpMethod::Post, "/save", save_post);
    s_server->handle(port::HttpMethod::Get, "/api/v1/info", api_info_get);
    s_server->handle(port::HttpMethod::Post, "/api/v1/claim", api_claim_post);
    s_server->handle(port::HttpMethod::Get, "/api/v1/networks", api_networks_get);
    s_server->handle(port::HttpMethod::Post, "/api/v1/wifi", api_wifi_post);
    s_server->not_found(not_found);
    SM_LOGI(TAG, "setup page ready at %s", s_portal_url.c_str());

    // The page is served from the server task, which also runs rescans, so the
    // list is never read while it's being rebuilt. queue_work runs the scan on
    // that task too.
    s_server->queue_work([] { scan_networks(); });
}

bool portal_setup_request(std::string request, std::function<void(std::string answer)> done)
{
    if (s_server == nullptr) {
        return false;
    }
    return s_server->queue_work([request = std::move(request), done = std::move(done)] { done(setup_answer(request)); });
}

}  // namespace sysmaker::core
