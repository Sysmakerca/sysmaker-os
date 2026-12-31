// ESP-IDF port: the HTTP server (esp_http_server) behind the board's page and
// the setup page. The pages themselves are core/web.cpp and core/portal.cpp.
#include "port_esp/esp_port.h"

#if defined(ESP_PLATFORM)

#include <cstring>
#include <list>

#include "esp_http_server.h"
#include "esp_log.h"

namespace sysmaker::esp {

namespace {

constexpr const char *TAG = "web";

class EspRequest : public port::HttpRequest {
public:
    explicit EspRequest(httpd_req_t *req) : req_(req) {}

    std::string uri() override { return req_->uri; }

    std::string header(const char *name) override
    {
        const size_t length = httpd_req_get_hdr_value_len(req_, name);
        if (length == 0) {
            return {};
        }
        std::string value(length + 1, '\0');
        if (httpd_req_get_hdr_value_str(req_, name, value.data(), value.size()) != ESP_OK) {
            return {};
        }
        value.resize(length);
        return value;
    }

    std::string query(const char *key) override
    {
        const size_t length = httpd_req_get_url_query_len(req_);
        if (length == 0) {
            return {};
        }
        std::string query(length + 1, '\0');
        if (httpd_req_get_url_query_str(req_, query.data(), query.size()) != ESP_OK) {
            return {};
        }
        std::string value(length + 1, '\0');
        if (httpd_query_key_value(query.c_str(), key, value.data(), value.size()) != ESP_OK) {
            return {};
        }
        value.resize(strlen(value.c_str()));
        return value;
    }

    bool body(std::string &out, size_t max) override
    {
        if (req_->content_len > max) {
            return false;
        }
        out.resize(req_->content_len);
        size_t received = 0;
        while (received < out.size()) {
            const int n = httpd_req_recv(req_, out.data() + received, out.size() - received);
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

private:
    httpd_req_t *req_;
};

esp_err_t send(httpd_req_t *req, const port::HttpResponse &response)
{
    if (response.status != "200 OK") {
        httpd_resp_set_status(req, response.status.c_str());
    }
    httpd_resp_set_type(req, response.content_type.c_str());
    for (const auto &[name, value] : response.headers) {
        httpd_resp_set_hdr(req, name.c_str(), value.c_str());
    }
    return httpd_resp_send(req, response.body.data(), static_cast<ssize_t>(response.body.size()));
}

esp_err_t serve(httpd_req_t *req, const port::HttpHandler &handler)
{
    EspRequest request(req);
    const port::HttpResponse response = handler(request);
    return send(req, response);
}

class EspServer : public port::HttpServer {
public:
    bool start(const port::HttpServerConfig &config)
    {
        httpd_config_t c = HTTPD_DEFAULT_CONFIG();
        c.server_port = config.port;
        c.max_open_sockets = static_cast<uint16_t>(config.max_sockets);
        c.max_uri_handlers = static_cast<uint16_t>(config.max_handlers);
        c.lru_purge_enable = config.purge_oldest;
        c.stack_size = config.stack;
        // For the 404 handler, which gets no context of its own.
        c.global_user_ctx = this;
        c.global_user_ctx_free_fn = [](void *) {};
        const esp_err_t err = httpd_start(&handle_, &c);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "the HTTP server didn't start (%s)", esp_err_to_name(err));
            handle_ = nullptr;
            return false;
        }
        return true;
    }

    ~EspServer() override
    {
        if (handle_ != nullptr) {
            httpd_stop(handle_);
        }
    }

    void handle(port::HttpMethod method, const char *uri, port::HttpHandler handler) override
    {
        handlers_.push_back({uri, std::move(handler)});
        Entry &entry = handlers_.back();
        httpd_uri_t u = {};
        u.uri = entry.uri.c_str();
        u.method = method == port::HttpMethod::Post ? HTTP_POST : HTTP_GET;
        u.handler = [](httpd_req_t *req) { return serve(req, static_cast<Entry *>(req->user_ctx)->handler); };
        u.user_ctx = &entry;
        httpd_register_uri_handler(handle_, &u);
    }

    void not_found(port::HttpHandler handler) override
    {
        not_found_ = std::move(handler);
        httpd_register_err_handler(handle_, HTTPD_404_NOT_FOUND, [](httpd_req_t *req, httpd_err_code_t) {
            auto *self = static_cast<EspServer *>(httpd_get_global_user_ctx(req->handle));
            return serve(req, self->not_found_);
        });
    }

    bool queue_work(std::function<void()> work) override
    {
        auto *job = new std::function<void()>(std::move(work));
        const esp_err_t err = httpd_queue_work(
            handle_,
            [](void *arg) {
                auto *job = static_cast<std::function<void()> *>(arg);
                (*job)();
                delete job;
            },
            job);
        if (err != ESP_OK) {
            delete job;
            return false;
        }
        return true;
    }

private:
    struct Entry {
        std::string uri;
        port::HttpHandler handler;
    };

    httpd_handle_t handle_ = nullptr;
    std::list<Entry> handlers_;  // stable addresses: the server keeps pointers
    port::HttpHandler not_found_;
};

class EspHttp : public port::Http {
public:
    std::unique_ptr<port::HttpServer> start_server(const port::HttpServerConfig &config) override
    {
        auto server = std::make_unique<EspServer>();
        if (!server->start(config)) {
            return nullptr;
        }
        return server;
    }
};

}  // namespace

port::Http *http()
{
    static EspHttp http;
    return &http;
}

}  // namespace sysmaker::esp

#endif  // ESP_PLATFORM
