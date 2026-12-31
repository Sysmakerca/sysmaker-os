// Host port: a small HTTP/1.1 server for the board's page (one thread per
// server, one request at a time, as on the board). Port 80 becomes
// Config::http_port, so the simulator runs without root.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <thread>

#include "host_port.h"

namespace sysmaker::host {

namespace {

std::string lower(std::string text)
{
    for (char &c : text) {
        c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    }
    return text;
}

std::string url_decode(std::string_view text)
{
    std::string out;
    for (size_t i = 0; i < text.size(); i++) {
        if (text[i] == '+') {
            out.push_back(' ');
        } else if (text[i] == '%' && i + 2 < text.size()) {
            out.push_back(static_cast<char>(std::stoi(std::string(text.substr(i + 1, 2)), nullptr, 16)));
            i += 2;
        } else {
            out.push_back(text[i]);
        }
    }
    return out;
}

class HostRequest : public port::HttpRequest {
public:
    std::string method;
    std::string path;
    std::string query_text;
    std::map<std::string, std::string> headers;  // lower-case names
    std::string body_text;

    std::string uri() override { return query_text.empty() ? path : path + "?" + query_text; }

    std::string header(const char *name) override
    {
        const auto found = headers.find(lower(name));
        return found != headers.end() ? found->second : std::string();
    }

    std::string query(const char *key) override
    {
        size_t start = 0;
        while (start <= query_text.size()) {
            size_t end = query_text.find('&', start);
            if (end == std::string::npos) {
                end = query_text.size();
            }
            const std::string_view pair = std::string_view(query_text).substr(start, end - start);
            const size_t eq = pair.find('=');
            if (pair.substr(0, eq) == key) {
                return eq == std::string_view::npos ? std::string() : url_decode(pair.substr(eq + 1));
            }
            start = end + 1;
        }
        return {};
    }

    bool body(std::string &out, size_t max) override
    {
        if (body_text.size() > max) {
            return false;
        }
        out = body_text;
        return true;
    }
};

class HostServer : public port::HttpServer {
public:
    explicit HostServer(int fd) : fd_(fd) {}

    ~HostServer() override
    {
        stop_ = true;
        if (thread_.joinable()) {
            thread_.join();
        }
        ::close(fd_);
    }

    void run_thread()
    {
        thread_ = std::thread([this] { run(); });
    }

    void handle(port::HttpMethod method, const char *uri, port::HttpHandler handler) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        handlers_[{method == port::HttpMethod::Post ? "POST" : "GET", uri}] = std::move(handler);
    }

    void not_found(port::HttpHandler handler) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        not_found_ = std::move(handler);
    }

    bool queue_work(std::function<void()> work) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        work_.push_back(std::move(work));
        return true;
    }

private:
    void run()
    {
        while (!stop_) {
            std::deque<std::function<void()>> work;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                work.swap(work_);
            }
            for (auto &job : work) {
                job();
            }
            pollfd p = {fd_, POLLIN, 0};
            if (poll(&p, 1, 100) <= 0) {
                continue;
            }
            const int client = accept(fd_, nullptr, nullptr);
            if (client >= 0) {
                serve(client);
                ::close(client);
            }
        }
    }

    static bool read_request(int client, HostRequest &request)
    {
        std::string data;
        char buffer[4096];
        size_t header_end = std::string::npos;
        while (header_end == std::string::npos) {
            pollfd p = {client, POLLIN, 0};
            if (poll(&p, 1, 5000) <= 0) {
                return false;
            }
            const ssize_t n = recv(client, buffer, sizeof buffer, 0);
            if (n <= 0 || data.size() > 64 * 1024) {
                return false;
            }
            data.append(buffer, static_cast<size_t>(n));
            header_end = data.find("\r\n\r\n");
        }
        const std::string head = data.substr(0, header_end);
        size_t line_end = head.find("\r\n");
        const std::string first = head.substr(0, line_end);
        const size_t space1 = first.find(' ');
        const size_t space2 = first.find(' ', space1 + 1);
        if (space1 == std::string::npos || space2 == std::string::npos) {
            return false;
        }
        request.method = first.substr(0, space1);
        const std::string target = first.substr(space1 + 1, space2 - space1 - 1);
        const size_t question = target.find('?');
        request.path = target.substr(0, question);
        request.query_text = question == std::string::npos ? std::string() : target.substr(question + 1);
        while (line_end != std::string::npos && line_end < head.size()) {
            const size_t next = head.find("\r\n", line_end + 2);
            const std::string line = head.substr(line_end + 2, next == std::string::npos ? std::string::npos : next - line_end - 2);
            const size_t colon = line.find(':');
            if (colon != std::string::npos) {
                std::string value = line.substr(colon + 1);
                value.erase(0, value.find_first_not_of(' '));
                request.headers[lower(line.substr(0, colon))] = value;
            }
            line_end = next;
        }
        const size_t length = request.headers.count("content-length") ? std::stoul(request.headers["content-length"]) : 0;
        request.body_text = data.substr(header_end + 4);
        while (request.body_text.size() < length) {
            pollfd p = {client, POLLIN, 0};
            if (poll(&p, 1, 5000) <= 0) {
                return false;
            }
            const ssize_t n = recv(client, buffer, sizeof buffer, 0);
            if (n <= 0) {
                return false;
            }
            request.body_text.append(buffer, static_cast<size_t>(n));
        }
        request.body_text.resize(length);
        return true;
    }

    void serve(int client)
    {
        HostRequest request;
        if (!read_request(client, request)) {
            return;
        }
        port::HttpHandler handler;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto found = handlers_.find({request.method, request.path});
            if (found != handlers_.end()) {
                handler = found->second;
            } else {
                handler = not_found_;
            }
        }
        port::HttpResponse response;
        if (handler) {
            response = handler(request);
        } else {
            response.status = "404 Not Found";
            response.content_type = "text/plain";
            response.body = "Not found";
        }
        std::string out = "HTTP/1.1 " + response.status + "\r\nContent-Type: " + response.content_type +
                          "\r\nContent-Length: " + std::to_string(response.body.size()) + "\r\nConnection: close\r\n";
        for (const auto &[name, value] : response.headers) {
            out += name + ": " + value + "\r\n";
        }
        out += "\r\n" + response.body;
        size_t sent = 0;
        while (sent < out.size()) {
            const ssize_t n = ::send(client, out.data() + sent, out.size() - sent, MSG_NOSIGNAL);
            if (n <= 0) {
                break;
            }
            sent += static_cast<size_t>(n);
        }
    }

    int fd_;
    std::atomic<bool> stop_{false};
    std::thread thread_;
    std::mutex mutex_;
    std::map<std::pair<std::string, std::string>, port::HttpHandler> handlers_;
    port::HttpHandler not_found_;
    std::deque<std::function<void()>> work_;
};

class HostHttp : public port::Http {
public:
    std::unique_ptr<port::HttpServer> start_server(const port::HttpServerConfig &config) override
    {
        const uint16_t port = config.port == 80 ? config_port() : config.port;
        const int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
            return nullptr;
        }
        const int yes = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
        sockaddr_in address = {};
        address.sin_family = AF_INET;
        address.sin_port = htons(port);
        address.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(fd, reinterpret_cast<sockaddr *>(&address), sizeof address) != 0 || listen(fd, 8) != 0) {
            char text[96];
            snprintf(text, sizeof text, "can't listen on port %u (%s)", port, strerror(errno));
            host::log()->write(LogLevel::Error, "web", text);
            ::close(fd);
            return nullptr;
        }
        auto server = std::make_unique<HostServer>(fd);
        server->run_thread();
        return server;
    }

private:
    static uint16_t config_port() { return config().http_port; }
};

}  // namespace

port::Http *http()
{
    static HostHttp http;
    return &http;
}

}  // namespace sysmaker::host
