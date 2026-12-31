// The board's page on your network (http://<hostname>.local), read-only:
// changing the Wi-Fi network is done on the board itself (hold BOOT for 5 s),
// and firmware comes from the platform. Also the parts every page and JSON
// answer share (the setup portal's too).
#include <cstdio>

#include "core/internal.h"

namespace sysmaker::core {

namespace {

constexpr const char *TAG = "web";

constexpr const char *kStyle =
    "body{font-family:system-ui,sans-serif;margin:0;background:#f4f4f5;color:#18181b}"
    "main{max-width:28rem;margin:0 auto;padding:1.25rem}"
    "h1{font-size:1.4rem}h2{font-size:1.1rem;margin-top:1.75rem}"
    "label{display:block;font-weight:600;margin-top:.75rem}"
    "input,select,button{font:inherit;width:100%;box-sizing:border-box;padding:.6rem;margin-top:.3rem}"
    "button{background:#2563eb;color:#fff;border:0;border-radius:.4rem;margin-top:1rem}"
    "button:disabled{background:#a1a1aa}"
    "table{width:100%;border-collapse:collapse}td{padding:.35rem 0;border-bottom:1px solid #e4e4e7}"
    "td:first-child{color:#71717a;width:40%}"
    ".muted{color:#71717a;font-size:.9rem}.err{color:#b91c1c;font-weight:600}.ok{color:#15803d}";

std::unique_ptr<port::HttpServer> s_server;

int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string url_decode(std::string_view in)
{
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); i++) {
        if (in[i] == '+') {
            out += ' ';
        } else if (in[i] == '%' && i + 2 < in.size() && hex_value(in[i + 1]) >= 0 && hex_value(in[i + 2]) >= 0) {
            out += static_cast<char>(hex_value(in[i + 1]) * 16 + hex_value(in[i + 2]));
            i += 2;
        } else {
            out += in[i];
        }
    }
    return out;
}

std::string row(const std::string &name, const std::string &value_html)
{
    return "<tr><td>" + name + "</td><td>" + value_html + "</td></tr>";
}

std::string uptime_text()
{
    const int64_t minutes = uptime_us() / 60000000;
    if (minutes < 60) {
        return std::to_string(minutes) + " min";
    }
    if (minutes < 24 * 60) {
        return std::to_string(minutes / 60) + " h " + std::to_string(minutes % 60) + " min";
    }
    return std::to_string(minutes / (24 * 60)) + " d " + std::to_string(minutes / 60 % 24) + " h";
}

port::HttpResponse root_get(port::HttpRequest &)
{
    const port::Firmware &app = firmware();
    const bool updating = ota_running();
    const DeviceIdentity &device = identity();
    const port::Memory memory = P().system->memory();

    std::string body = "<table>";
    body += row("Device ID", device.provisioned() ? html_escape(device.device_id) : "not provisioned");
    if (device.provisioned()) {
        body += row("Hardware", html_escape(device.hardware_revision));
    }
    body += row("MQTT", html_escape(link_state()));
    if (registry().page) {
        std::vector<PageRow> rows;
        registry().page(rows);
        for (const auto &[label, value] : rows) {
            body += row(html_escape(label), html_escape(value));
        }
    }
    body += row("Firmware", html_escape(app.version) + " (SysMaker OS " + version() + ")");
    body += row("Built", html_escape(app.date + " " + app.time));
    const std::string slot = P().system->app_slot();
    if (!slot.empty()) {
        body += row("App slot", html_escape(slot));
    }
    if (P().wifi != nullptr) {
        body += row("Network", net_network_text());
        body += row("IP address", net_ip_text());
    } else {
        body += row("Network", "the computer's");
    }
    body += row("Uptime", uptime_text());
    body += row("Free memory", std::to_string(memory.internal_free / 1024) + " KB + " +
                                   std::to_string(memory.psram_free / 1024) + " KB PSRAM");
    body += "</table>";

    body += "<h2>Firmware update</h2>";
    body += "<p>" + html_escape(ota_status()) + "</p>";
    if (P().ota != nullptr) {
        body += "<p class=\"muted\">The SysMaker platform decides which firmware this board runs, and sends "
                "updates over MQTT.</p>";
    }
    if (P().wifi != nullptr) {
        body += "<p class=\"muted\">To move the board to another Wi-Fi network, hold its BOOT button "
                "for 5 seconds. It restarts into setup mode.</p>";
    }

    // While an update runs, refresh so the progress and restart show up.
    return page_response(registry().name, body, updating ? 2 : 0);
}

}  // namespace

std::string html_escape(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    for (char c : text) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        case '\'': out += "&#39;"; break;
        default: out += c;
        }
    }
    return out;
}

std::string form_value(std::string_view body, std::string_view key)
{
    size_t pos = 0;
    while (pos <= body.size()) {
        size_t end = body.find('&', pos);
        if (end == std::string_view::npos) {
            end = body.size();
        }
        const std::string_view pair = body.substr(pos, end - pos);
        if (pair.size() > key.size() && pair.substr(0, key.size()) == key && pair[key.size()] == '=') {
            return url_decode(pair.substr(key.size() + 1));
        }
        pos = end + 1;
    }
    return {};
}

port::HttpResponse page_response(std::string_view title, std::string_view body_html, int refresh_seconds)
{
    port::HttpResponse response;
    std::string &page = response.body;
    page.reserve(body_html.size() + 1024);
    page += "<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\">"
            "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">";
    if (refresh_seconds > 0) {
        page += "<meta http-equiv=\"refresh\" content=\"" + std::to_string(refresh_seconds) + "\">";
    }
    page += "<title>";
    page += title;
    page += "</title><style>";
    page += kStyle;
    page += "</style></head><body><main><h1>";
    page += title;
    page += "</h1>";
    page += body_html;
    page += "</main></body></html>";
    response.content_type = "text/html; charset=utf-8";
    response.headers.emplace_back("Cache-Control", "no-store");
    return response;
}

port::HttpResponse redirect_response(const std::string &location)
{
    port::HttpResponse response;
    response.status = "303 See Other";
    response.content_type = "text/html";
    response.headers.emplace_back("Location", location);
    // iOS only shows its captive-portal sheet when the redirect has a body.
    response.body = "Redirecting";
    return response;
}

port::HttpResponse json_response(const char *status, std::string_view json)
{
    port::HttpResponse response;
    response.status = status;
    response.content_type = "application/json";
    response.headers.emplace_back("Cache-Control", "no-store");
    response.body = std::string(json);
    return response;
}

port::HttpResponse json_response(const char *status, cJSON *json)
{
    char *text = cJSON_PrintUnformatted(json);
    cJSON_Delete(json);
    port::HttpResponse response = json_response(status, text != nullptr ? std::string_view(text) : std::string_view("{}"));
    cJSON_free(text);
    return response;
}

port::HttpResponse json_error(const char *status, const char *message)
{
    cJSON *json = cJSON_CreateObject();
    cJSON_AddStringToObject(json, "error", message);
    return json_response(status, json);
}

void web_start()
{
    if (P().http == nullptr) {
        return;
    }
    port::HttpServerConfig config;
    config.stack = 6144;
    config.purge_oldest = true;
    s_server = P().http->start_server(config);
    if (s_server == nullptr) {
        SM_LOGE(TAG, "the web page didn't start");
        return;
    }
    s_server->handle(port::HttpMethod::Get, "/", root_get);
    SM_LOGI(TAG, "web page started on port %d", config.port);
}

}  // namespace sysmaker::core
