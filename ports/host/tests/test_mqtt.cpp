// The host port's own MQTT 3.1.1 client against a small broker in the test
// (plain TCP; TLS is OpenSSL's).
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <mutex>

#include "host_port.h"
#include "support.h"
#include "test.h"

using namespace sysmaker;

namespace {

struct Packet {
    int type = -1;  // the first byte; -1: nothing came
    std::string body;
};

bool read_exact(int fd, void *data, size_t length, int timeout_ms = 3000)
{
    auto *out = static_cast<uint8_t *>(data);
    while (length > 0) {
        pollfd p{fd, POLLIN, 0};
        if (poll(&p, 1, timeout_ms) <= 0) {
            return false;
        }
        const ssize_t n = read(fd, out, length);
        if (n <= 0) {
            return false;
        }
        out += n;
        length -= static_cast<size_t>(n);
    }
    return true;
}

Packet read_packet(int fd)
{
    Packet packet;
    uint8_t first = 0;
    if (!read_exact(fd, &first, 1)) {
        return packet;
    }
    size_t length = 0;
    int shift = 0;
    uint8_t byte = 0;
    do {
        if (!read_exact(fd, &byte, 1)) {
            return packet;
        }
        length |= static_cast<size_t>(byte & 0x7F) << shift;
        shift += 7;
    } while ((byte & 0x80) != 0 && shift < 28);
    packet.body.resize(length);
    if (length > 0 && !read_exact(fd, packet.body.data(), length)) {
        return packet;
    }
    packet.type = first;
    return packet;
}

void send_bytes(int fd, const std::string &bytes)
{
    (void)!write(fd, bytes.data(), bytes.size());
}

std::string mqtt_string(const std::string &text)
{
    return std::string{static_cast<char>(text.size() >> 8), static_cast<char>(text.size() & 0xFF)} + text;
}

// Reads a length-prefixed string at `at`, moving `at` past it.
std::string take_string(const std::string &body, size_t &at)
{
    if (at + 2 > body.size()) {
        return "";
    }
    const size_t length = (static_cast<uint8_t>(body[at]) << 8) | static_cast<uint8_t>(body[at + 1]);
    const std::string out = body.substr(at + 2, length);
    at += 2 + length;
    return out;
}

class Recorder : public port::MqttEvents {
public:
    void on_client_task() override { client_task = true; }
    void on_connected() override { connected++; }
    void on_disconnected() override { disconnected++; }
    void on_published(int id) override { published = id; }
    void on_message(std::string_view t, std::string_view p, bool r) override
    {
        std::lock_guard<std::mutex> lock(mutex);
        topic = std::string(t);
        payload = std::string(p);
        retained = r;
        messages++;
    }
    void on_error(const std::string &, int r) override { refused = r; }

    std::atomic<bool> client_task{false};
    std::atomic<int> connected{0}, disconnected{0}, published{0}, messages{0}, refused{0};
    std::mutex mutex;
    std::string topic, payload;
    bool retained = false;
};

}  // namespace

TEST(k01_host_mqtt_client_speaks_mqtt_3_1_1)
{
    const int listener = socket(AF_INET, SOCK_STREAM, 0);
    int yes = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    CHECK(bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof address) == 0);
    socklen_t size = sizeof address;
    getsockname(listener, reinterpret_cast<sockaddr *>(&address), &size);
    listen(listener, 2);
    const int port = ntohs(address.sin_port);

    static Recorder events;
    port::MqttConfig config;
    config.uri = "mqtt://127.0.0.1:" + std::to_string(port);
    config.client_id = "HNUM-000001-5";
    config.keepalive_s = 30;
    config.will_topic = "sysmaker/HNUM/HNUM-000001-5/events";
    config.will_payload = R"({"type":"offline"})";
    config.will_qos = 1;
    config.reconnect_ms = 200;
    port::Mqtt &client = *host::mqtt();
    // Before a connection: queued, not sent.
    CHECK(client.publish("x", "y", 0, false) < 0);
    CHECK(client.start(config, &events));

    int fd = accept(listener, nullptr, nullptr);
    CHECK(fd >= 0);
    Packet connect = read_packet(fd);
    CHECK_EQ(connect.type, 0x10);
    size_t at = 0;
    CHECK_EQ(take_string(connect.body, at), std::string("MQTT"));
    CHECK_EQ(int(connect.body[at]), 4);  // 3.1.1
    const uint8_t flags = static_cast<uint8_t>(connect.body[at + 1]);
    CHECK_EQ(int(flags), 0x02 | 0x04 | 0x08);  // clean session, a will, will QoS 1, not retained
    CHECK_EQ((static_cast<uint8_t>(connect.body[at + 2]) << 8) | static_cast<uint8_t>(connect.body[at + 3]), 30);
    at += 4;
    CHECK_EQ(take_string(connect.body, at), std::string("HNUM-000001-5"));
    CHECK_EQ(take_string(connect.body, at), config.will_topic);
    CHECK_EQ(take_string(connect.body, at), config.will_payload);
    CHECK(events.client_task.load());

    // A message queued before CONNACK goes out once connected.
    const int early = client.enqueue("sysmaker/HNUM/HNUM-000001-5/events", R"({"type":"early"})", 1, false);
    CHECK(early > 0);
    send_bytes(fd, std::string("\x20\x02\x00\x00", 4));
    CHECK(test::wait_until([] { return events.connected.load() == 1; }));

    Packet publish = read_packet(fd);
    CHECK_EQ(publish.type, 0x32);  // QoS 1, not retained
    at = 0;
    CHECK_EQ(take_string(publish.body, at), std::string("sysmaker/HNUM/HNUM-000001-5/events"));
    const int id = (static_cast<uint8_t>(publish.body[at]) << 8) | static_cast<uint8_t>(publish.body[at + 1]);
    CHECK_EQ(id, early);
    CHECK_EQ(publish.body.substr(at + 2), std::string(R"({"type":"early"})"));
    send_bytes(fd, std::string("\x40\x02", 2) + static_cast<char>(id >> 8) + static_cast<char>(id & 0xFF));
    CHECK(test::wait_until([&] { return events.published.load() == early; }));

    client.subscribe("sysmaker/HNUM/HNUM-000001-5/cmd/#", 1);
    Packet subscribe = read_packet(fd);
    CHECK_EQ(subscribe.type, 0x82);
    at = 2;
    CHECK_EQ(take_string(subscribe.body, at), std::string("sysmaker/HNUM/HNUM-000001-5/cmd/#"));
    CHECK_EQ(int(subscribe.body[at]), 1);
    send_bytes(fd, std::string("\x90\x03", 2) + subscribe.body.substr(0, 2) + std::string("\x01", 1));

    // A retained QoS 1 command: delivered whole, acknowledged.
    const std::string topic = "sysmaker/HNUM/HNUM-000001-5/cmd/display";
    const std::string payload = R"({"text":"104"})";
    const std::string body = mqtt_string(topic) + std::string("\x00\x07", 2) + payload;
    send_bytes(fd, std::string{static_cast<char>(0x33), static_cast<char>(body.size())} + body);
    CHECK(test::wait_until([] { return events.messages.load() == 1; }));
    {
        std::lock_guard<std::mutex> lock(events.mutex);
        CHECK_EQ(events.topic, topic);
        CHECK_EQ(events.payload, payload);
        CHECK(events.retained);
    }
    Packet ack = read_packet(fd);
    CHECK_EQ(ack.type, 0x40);
    CHECK_EQ(ack.body, std::string("\x00\x07", 2));

    // QoS 0, now.
    CHECK(client.publish("sysmaker/HNUM/HNUM-000001-5/telemetry", R"({"uptime":5})", 0, false) >= 0);
    Packet telemetry = read_packet(fd);
    CHECK_EQ(telemetry.type, 0x30);

    client.disconnect();
    Packet goodbye = read_packet(fd);
    CHECK_EQ(goodbye.type, 0xE0);
    CHECK(test::wait_until([] { return events.disconnected.load() == 1; }));
    close(fd);

    // It reconnects by itself; this time the broker refuses (not authorised).
    fd = accept(listener, nullptr, nullptr);
    CHECK(fd >= 0);
    CHECK_EQ(read_packet(fd).type, 0x10);
    send_bytes(fd, std::string("\x20\x02\x00\x05", 4));
    CHECK(test::wait_until([] { return events.refused.load() == 5; }));
    close(fd);
    // The listener stays open, unanswered: the client's retries wait quietly.
}

// --- Mutual TLS, as with the SysMaker broker -----------------------------------------

#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>

namespace {

X509 *certificate_of(const std::string &pem)
{
    BIO *bio = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
    X509 *out = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
    BIO_free(bio);
    return out;
}

EVP_PKEY *key_of(const std::string &pem)
{
    BIO *bio = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
    EVP_PKEY *out = PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr);
    BIO_free(bio);
    return out;
}

int listen_on_loopback(int &port)
{
    const int listener = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof address);
    socklen_t size = sizeof address;
    getsockname(listener, reinterpret_cast<sockaddr *>(&address), &size);
    listen(listener, 2);
    port = ntohs(address.sin_port);
    return listener;
}

}  // namespace

TEST(k02_host_mqtt_client_uses_mutual_tls)
{
    const test::Credentials server = test::make_credentials("localhost");
    static const test::Credentials board = test::make_credentials("HNUM-000001-5");

    SSL_CTX *context = SSL_CTX_new(TLS_server_method());
    X509 *server_certificate = certificate_of(server.certificate_pem);
    EVP_PKEY *server_key = key_of(server.key_pem);
    SSL_CTX_use_certificate(context, server_certificate);
    SSL_CTX_use_PrivateKey(context, server_key);
    X509 *ca = certificate_of(test::ca_pem());
    X509_STORE_add_cert(SSL_CTX_get_cert_store(context), ca);
    SSL_CTX_set_verify(context, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, nullptr);

    int port = 0;
    const int listener = listen_on_loopback(port);
    static Recorder events;
    // MqttConfig points at the PEM texts: they must outlive the client.
    static const std::string ca_pem = test::ca_pem();
    port::MqttConfig config;
    config.uri = "mqtts://localhost:" + std::to_string(port);
    config.ca_pem = ca_pem.c_str();
    config.certificate_pem = board.certificate_pem.c_str();
    config.key_pem = board.key_pem.c_str();
    config.client_id = "HNUM-000001-5";
    config.reconnect_ms = 200;
    port::Mqtt &client = *host::new_mqtt();
    CHECK(client.start(config, &events));

    const int fd = accept(listener, nullptr, nullptr);
    SSL *ssl = SSL_new(context);
    SSL_set_fd(ssl, fd);
    CHECK(SSL_accept(ssl) == 1);
    X509 *peer = SSL_get1_peer_certificate(ssl);
    CHECK(peer != nullptr);
    if (peer != nullptr) {
        char cn[64] = "";
        X509_NAME_get_text_by_NID(X509_get_subject_name(peer), NID_commonName, cn, sizeof cn);
        CHECK_EQ(std::string(cn), std::string("HNUM-000001-5"));
        X509_free(peer);
    }
    uint8_t header[2] = {0, 0};
    CHECK(SSL_read(ssl, header, 2) == 2);
    CHECK_EQ(int(header[0]), 0x10);  // CONNECT
    std::string rest(header[1], '\0');
    CHECK(SSL_read(ssl, rest.data(), static_cast<int>(rest.size())) == static_cast<int>(rest.size()));
    const char connack[] = {0x20, 0x02, 0x00, 0x00};
    SSL_write(ssl, connack, sizeof connack);
    CHECK(test::wait_until([] { return events.connected.load() == 1; }));
    SSL_shutdown(ssl);
    SSL_free(ssl);
    close(fd);
    CHECK(test::wait_until([] { return events.disconnected.load() == 1; }));

    X509_free(ca);
    X509_free(server_certificate);
    EVP_PKEY_free(server_key);
    SSL_CTX_free(context);
}
