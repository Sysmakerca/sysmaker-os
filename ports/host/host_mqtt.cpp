// Host port: a small MQTT 3.1.1 client over TLS (OpenSSL) with a client
// certificate, as the boards use: last will, keepalive, QoS 0 and 1, an
// outbox that keeps QoS 1 messages until the broker has them, reconnects.
// All socket work happens on the client's own thread; other threads hand it
// packets through a queue.
#include <cstdarg>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

#include "host_port.h"

namespace sysmaker::host {

namespace {

constexpr const char *TAG = "mqtt";

enum : uint8_t {
    kConnect = 1,
    kConnack = 2,
    kPublish = 3,
    kPuback = 4,
    kSubscribe = 8,
    kSuback = 9,
    kPingreq = 12,
    kPingresp = 13,
    kDisconnect = 14,
};

void put16(std::string &out, size_t value)
{
    out.push_back(static_cast<char>((value >> 8) & 0xFF));
    out.push_back(static_cast<char>(value & 0xFF));
}

void put_string(std::string &out, std::string_view text)
{
    put16(out, text.size());
    out.append(text);
}

std::string packet(uint8_t type, uint8_t flags, const std::string &body)
{
    std::string out;
    out.push_back(static_cast<char>((type << 4) | flags));
    size_t length = body.size();
    do {
        uint8_t byte = length % 128;
        length /= 128;
        if (length > 0) {
            byte |= 0x80;
        }
        out.push_back(static_cast<char>(byte));
    } while (length > 0);
    return out + body;
}

struct Message {
    std::string topic;
    std::string payload;
    int qos = 0;
    bool retain = false;
    int id = 0;
    bool sent = false;  // QoS 1: sent on this connection, waiting for PUBACK
};

// The host port logs through the platform's log.
void mqtt_log(LogLevel level, const char *format, ...) __attribute__((format(printf, 2, 3)));
void mqtt_log(LogLevel level, const char *format, ...)
{
    char text[300];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof text, format, args);
    va_end(args);
    host::log()->write(level, TAG, text);
}
#define SM_ERROR(...) mqtt_log(LogLevel::Error, __VA_ARGS__)
#define SM_WARN(...) mqtt_log(LogLevel::Warn, __VA_ARGS__)

class HostMqtt : public port::Mqtt {
public:
    bool start(const port::MqttConfig &config, port::MqttEvents *events) override
    {
        if (running_.exchange(true)) {
            return true;
        }
        config_ = config;
        events_ = events;
        if (!parse_uri(config_.uri)) {
            SM_ERROR("bad broker address %s", config_.uri.c_str());
            running_ = false;
            return false;
        }
        std::thread([this] { run(); }).detach();
        return true;
    }

    int enqueue(const std::string &topic, std::string_view payload, int qos, bool retain) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        size_t bytes = topic.size() + payload.size();
        for (const Message &m : outbox_) {
            bytes += m.topic.size() + m.payload.size();
        }
        if (bytes > config_.outbox_limit) {
            return -1;
        }
        Message m{topic, std::string(payload), qos, retain, qos > 0 ? next_id() : 0, false};
        outbox_.push_back(m);
        return m.id;
    }

    int publish(const std::string &topic, std::string_view payload, int qos, bool retain) override
    {
        if (!connected_) {
            return -1;
        }
        return enqueue(topic, payload, qos, retain);
    }

    void subscribe(const std::string &topic, int qos) override
    {
        std::string body;
        std::lock_guard<std::mutex> lock(mutex_);
        put16(body, next_id());
        put_string(body, topic);
        body.push_back(static_cast<char>(qos));
        control_.push_back(packet(kSubscribe, 0x02, body));
    }

    void disconnect() override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        control_.push_back(packet(kDisconnect, 0, {}));
        drop_after_send_ = true;
    }

private:
    int next_id()
    {
        id_ = id_ % 65535 + 1;
        return id_;
    }

    bool parse_uri(const std::string &uri)
    {
        const size_t scheme = uri.find("://");
        if (scheme == std::string::npos) {
            return false;
        }
        tls_ = uri.compare(0, scheme, "mqtts") == 0;
        std::string rest = uri.substr(scheme + 3);
        const size_t colon = rest.rfind(':');
        host_ = colon == std::string::npos ? rest : rest.substr(0, colon);
        port_ = colon == std::string::npos ? (tls_ ? "8883" : "1883") : rest.substr(colon + 1);
        return !host_.empty();
    }

    void run()
    {
        events_->on_client_task();
        while (true) {
            std::string error;
            int refused = 0;
            if (connect(error, refused)) {
                session();
                close_connection();
                if (connected_.exchange(false)) {
                    events_->on_disconnected();
                }
            } else {
                close_connection();
                if (refused == 0) {
                    SM_WARN("connection failed: %s", error.c_str());
                }
                events_->on_error(refused == 0 ? error : std::string(), refused);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(config_.reconnect_ms));
        }
    }

    bool connect(std::string &error, int &refused)
    {
        addrinfo hints = {};
        hints.ai_socktype = SOCK_STREAM;
        addrinfo *found = nullptr;
        if (getaddrinfo(host_.c_str(), port_.c_str(), &hints, &found) != 0 || found == nullptr) {
            error = "can't resolve " + host_;
            return false;
        }
        for (addrinfo *a = found; a != nullptr && fd_ < 0; a = a->ai_next) {
            fd_ = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
            if (fd_ >= 0 && ::connect(fd_, a->ai_addr, a->ai_addrlen) != 0) {
                ::close(fd_);
                fd_ = -1;
            }
        }
        freeaddrinfo(found);
        if (fd_ < 0) {
            error = std::string("can't connect (") + strerror(errno) + ")";
            return false;
        }
        if (tls_ && !start_tls(error)) {
            return false;
        }

        std::string body;
        put_string(body, "MQTT");
        body.push_back(4);  // 3.1.1
        uint8_t flags = 0x02;  // clean session
        if (!config_.will_topic.empty()) {
            flags |= 0x04 | static_cast<uint8_t>(config_.will_qos << 3) | (config_.will_retain ? 0x20 : 0);
        }
        body.push_back(static_cast<char>(flags));
        put16(body, static_cast<size_t>(config_.keepalive_s));
        put_string(body, config_.client_id);
        if (!config_.will_topic.empty()) {
            put_string(body, config_.will_topic);
            put_string(body, config_.will_payload);
        }
        if (!send(packet(kConnect, 0, body))) {
            error = "the connection closed";
            return false;
        }
        uint8_t type = 0;
        std::string reply;
        if (!read_packet(type, reply, 10000) || type != kConnack || reply.size() < 2) {
            error = "no answer from the broker";
            return false;
        }
        if (reply[1] != 0) {
            refused = static_cast<uint8_t>(reply[1]);
            return false;
        }
        return true;
    }

    bool start_tls(std::string &error)
    {
        ctx_ = SSL_CTX_new(TLS_client_method());
        SSL_CTX_set_min_proto_version(ctx_, TLS1_2_VERSION);
        X509_STORE *store = SSL_CTX_get_cert_store(ctx_);
        BIO *ca = BIO_new_mem_buf(config_.ca_pem.data(), static_cast<int>(config_.ca_pem.size()));
        while (X509 *cert = PEM_read_bio_X509(ca, nullptr, nullptr, nullptr)) {
            X509_STORE_add_cert(store, cert);
            X509_free(cert);
        }
        BIO_free(ca);
        ERR_clear_error();
        SSL_CTX_set_verify(ctx_, SSL_VERIFY_PEER, nullptr);

        BIO *cert_bio = BIO_new_mem_buf(config_.certificate_pem.data(), static_cast<int>(config_.certificate_pem.size()));
        X509 *cert = PEM_read_bio_X509(cert_bio, nullptr, nullptr, nullptr);
        BIO_free(cert_bio);
        BIO *key_bio = BIO_new_mem_buf(config_.key_pem.data(), static_cast<int>(config_.key_pem.size()));
        EVP_PKEY *key = PEM_read_bio_PrivateKey(key_bio, nullptr, nullptr, nullptr);
        BIO_free(key_bio);
        const bool identity = cert != nullptr && key != nullptr && SSL_CTX_use_certificate(ctx_, cert) == 1 &&
                              SSL_CTX_use_PrivateKey(ctx_, key) == 1;
        X509_free(cert);
        EVP_PKEY_free(key);
        if (!identity) {
            error = "the board's certificate or key doesn't load";
            return false;
        }

        ssl_ = SSL_new(ctx_);
        SSL_set_fd(ssl_, fd_);
        SSL_set_tlsext_host_name(ssl_, host_.c_str());
        X509_VERIFY_PARAM_set1_host(SSL_get0_param(ssl_), host_.c_str(), 0);
        if (SSL_connect(ssl_) != 1) {
            const unsigned long code = ERR_get_error();
            char text[256] = "TLS handshake failed";
            if (code != 0) {
                ERR_error_string_n(code, text, sizeof text);
            }
            const long verify = SSL_get_verify_result(ssl_);
            error = verify != X509_V_OK ? std::string("certificate: ") + X509_verify_cert_error_string(verify) : text;
            return false;
        }
        return true;
    }

    void session()
    {
        connected_ = true;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (Message &m : outbox_) {
                m.sent = false;  // QoS 1 not yet acknowledged: again
            }
            control_.clear();
            drop_after_send_ = false;
        }
        events_->on_connected();
        auto last_sent = std::chrono::steady_clock::now();
        auto last_heard = last_sent;
        while (true) {
            // Out: control packets, then the outbox.
            std::deque<std::string> out;
            bool drop = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                out.swap(control_);
                drop = drop_after_send_;
                for (auto it = outbox_.begin(); it != outbox_.end();) {
                    if (it->sent) {
                        ++it;
                        continue;
                    }
                    std::string body;
                    put_string(body, it->topic);
                    if (it->qos > 0) {
                        put16(body, static_cast<size_t>(it->id));
                    }
                    body += it->payload;
                    out.push_back(packet(kPublish, static_cast<uint8_t>((it->qos > 0 ? 0x02 : 0) | (it->retain ? 1 : 0)),
                                         body));
                    if (it->qos > 0) {
                        it->sent = true;
                        ++it;
                    } else {
                        it = outbox_.erase(it);
                    }
                }
            }
            for (const std::string &p : out) {
                if (!send(p)) {
                    return;
                }
                last_sent = std::chrono::steady_clock::now();
            }
            if (drop) {
                return;
            }
            // In.
            pollfd p = {fd_, POLLIN, 0};
            const bool pending = ssl_ != nullptr && SSL_pending(ssl_) > 0;
            if (pending || poll(&p, 1, 50) > 0) {
                uint8_t type = 0;
                std::string body;
                if (!read_packet(type, body, 5000)) {
                    return;
                }
                last_heard = std::chrono::steady_clock::now();
                handle(type, body);
            }
            const auto now = std::chrono::steady_clock::now();
            if (now - last_sent >= std::chrono::seconds(config_.keepalive_s) / 2) {
                if (!send(packet(kPingreq, 0, {}))) {
                    return;
                }
                last_sent = now;
            }
            if (now - last_heard >= std::chrono::seconds(config_.keepalive_s) * 3 / 2) {
                SM_WARN("the broker went quiet");
                return;
            }
        }
    }

    void handle(uint8_t type, const std::string &body)
    {
        if (type == kPuback && body.size() >= 2) {
            const int id = (static_cast<uint8_t>(body[0]) << 8) | static_cast<uint8_t>(body[1]);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                for (auto it = outbox_.begin(); it != outbox_.end(); ++it) {
                    if (it->id == id && it->sent) {
                        outbox_.erase(it);
                        break;
                    }
                }
            }
            events_->on_published(id);
        }
        // PUBLISH is delivered as it is read; CONNACK, SUBACK and PINGRESP need nothing.
    }

    // Reads one packet; `type` is its type (the header's high nibble).
    bool read_packet(uint8_t &type, std::string &body, int timeout_ms)
    {
        uint8_t header = 0;
        if (!read_exact(&header, 1, timeout_ms)) {
            return false;
        }
        size_t length = 0;
        size_t shift = 0;
        uint8_t byte = 0;
        do {
            if (!read_exact(&byte, 1, timeout_ms) || shift > 21) {
                return false;
            }
            length |= static_cast<size_t>(byte & 0x7F) << shift;
            shift += 7;
        } while (byte & 0x80);
        body.assign(length, '\0');
        if (length > 0 && !read_exact(reinterpret_cast<uint8_t *>(body.data()), length, timeout_ms)) {
            return false;
        }
        type = header >> 4;
        if (type == kPublish) {
            deliver(header & 0x0F, body);
        }
        return true;
    }

    void deliver(uint8_t flags, const std::string &body)
    {
        if (body.size() < 2) {
            return;
        }
        const size_t topic_length = (static_cast<uint8_t>(body[0]) << 8) | static_cast<uint8_t>(body[1]);
        size_t at = 2 + topic_length;
        const int qos = (flags >> 1) & 0x03;
        int id = 0;
        if (qos > 0) {
            if (body.size() < at + 2) {
                return;
            }
            id = (static_cast<uint8_t>(body[at]) << 8) | static_cast<uint8_t>(body[at + 1]);
            at += 2;
        }
        if (body.size() < at) {
            return;
        }
        if (qos > 0) {
            std::string ack;
            put16(ack, static_cast<size_t>(id));
            send(packet(kPuback, 0, ack));
        }
        if (body.size() > static_cast<size_t>(config_.buffer_size)) {
            return;  // larger than a board takes in one piece
        }
        events_->on_message(std::string_view(body).substr(2, topic_length), std::string_view(body).substr(at),
                            (flags & 0x01) != 0);
    }

    bool read_exact(uint8_t *data, size_t length, int timeout_ms)
    {
        size_t got = 0;
        while (got < length) {
            if (!(ssl_ != nullptr && SSL_pending(ssl_) > 0)) {
                pollfd p = {fd_, POLLIN, 0};
                if (poll(&p, 1, timeout_ms) <= 0) {
                    return false;
                }
            }
            const int n = ssl_ != nullptr ? SSL_read(ssl_, data + got, static_cast<int>(length - got))
                                          : static_cast<int>(::recv(fd_, data + got, length - got, 0));
            if (n <= 0) {
                return false;
            }
            got += static_cast<size_t>(n);
        }
        return true;
    }

    bool send(const std::string &data)
    {
        size_t sent = 0;
        while (sent < data.size()) {
            const int n = ssl_ != nullptr ? SSL_write(ssl_, data.data() + sent, static_cast<int>(data.size() - sent))
                                          : static_cast<int>(::send(fd_, data.data() + sent, data.size() - sent,
                                                                    MSG_NOSIGNAL));
            if (n <= 0) {
                return false;
            }
            sent += static_cast<size_t>(n);
        }
        return true;
    }

    void close_connection()
    {
        if (ssl_ != nullptr) {
            SSL_free(ssl_);
            ssl_ = nullptr;
        }
        if (ctx_ != nullptr) {
            SSL_CTX_free(ctx_);
            ctx_ = nullptr;
        }
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }

    port::MqttConfig config_;
    port::MqttEvents *events_ = nullptr;
    std::atomic<bool> running_{false};
    std::atomic<bool> connected_{false};
    std::string host_;
    std::string port_;
    bool tls_ = true;
    int fd_ = -1;
    SSL_CTX *ctx_ = nullptr;
    SSL *ssl_ = nullptr;
    std::mutex mutex_;
    std::deque<Message> outbox_;
    std::deque<std::string> control_;
    bool drop_after_send_ = false;
    int id_ = 0;
};

}  // namespace

port::Mqtt *mqtt()
{
    static HostMqtt mqtt;
    return &mqtt;
}

port::Mqtt *new_mqtt()
{
    return new HostMqtt();  // never deleted: its thread runs for good
}

}  // namespace sysmaker::host
