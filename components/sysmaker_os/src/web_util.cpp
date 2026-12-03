#include "web_util.h"

namespace {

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
        } else if (in[i] == '%' && i + 2 < in.size() &&
                   hex_value(in[i + 1]) >= 0 && hex_value(in[i + 2]) >= 0) {
            out += static_cast<char>(hex_value(in[i + 1]) * 16 + hex_value(in[i + 2]));
            i += 2;
        } else {
            out += in[i];
        }
    }
    return out;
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

bool read_body(httpd_req_t *req, std::string &out, size_t max_len)
{
    if (req->content_len > max_len) {
        return false;
    }
    out.resize(req->content_len);
    size_t received = 0;
    while (received < out.size()) {
        const int n = httpd_req_recv(req, out.data() + received, out.size() - received);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (n <= 0) {
            return false;
        }
        received += n;
    }
    return true;
}

esp_err_t send_page(httpd_req_t *req, std::string_view title, std::string_view body_html,
                    int refresh_seconds)
{
    std::string page;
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

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, page.data(), page.size());
}

esp_err_t send_json(httpd_req_t *req, const char *status, std::string_view json)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, json.data(), json.size());
}

esp_err_t send_json(httpd_req_t *req, const char *status, cJSON *json)
{
    char *text = cJSON_PrintUnformatted(json);
    cJSON_Delete(json);
    const esp_err_t err = send_json(req, status, text != nullptr ? std::string_view(text) : std::string_view("{}"));
    cJSON_free(text);
    return err;
}

esp_err_t send_json_error(httpd_req_t *req, const char *status, const char *message)
{
    cJSON *json = cJSON_CreateObject();
    cJSON_AddStringToObject(json, "error", message);
    return send_json(req, status, json);
}

esp_err_t redirect(httpd_req_t *req, const char *location)
{
    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", location);
    // iOS only shows its captive-portal sheet when the redirect has a body.
    return httpd_resp_send(req, "Redirecting", HTTPD_RESP_USE_STRLEN);
}
