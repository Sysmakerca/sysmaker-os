#pragma once

#include <cstddef>
#include <string>
#include <string_view>

#include "cJSON.h"
#include "esp_http_server.h"

// Escapes text for HTML. Network names can contain any characters.
std::string html_escape(std::string_view text);

// Decoded value of `key` in an application/x-www-form-urlencoded body, or "" if absent.
std::string form_value(std::string_view body, std::string_view key);

// Reads the whole request body. False if it is longer than max_len or the read fails.
bool read_body(httpd_req_t *req, std::string &out, size_t max_len);

// Sends a complete page: shared head and style, then `body_html` (already escaped).
// refresh_seconds > 0 makes the browser reload the page on its own.
esp_err_t send_page(httpd_req_t *req, std::string_view title, std::string_view body_html,
                    int refresh_seconds = 0);

// 303 redirect, so a browser that posted a form ends on a plain GET.
esp_err_t redirect(httpd_req_t *req, const char *location);

// Sends JSON text with an HTTP status line such as "200 OK" or "400 Bad Request".
esp_err_t send_json(httpd_req_t *req, const char *status, std::string_view json);

// Sends `json` (taken over and freed) the same way.
esp_err_t send_json(httpd_req_t *req, const char *status, cJSON *json);

// {"error":"<message>"} with that status.
esp_err_t send_json_error(httpd_req_t *req, const char *status, const char *message);
