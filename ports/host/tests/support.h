#pragma once

// Test helpers: a test certificate authority (OpenSSL) and a fake MQTT client.

#include <mutex>
#include <string>
#include <vector>

#include "sysmaker/port.h"

namespace test {

// A board key and a certificate for it, signed by a test CA, CN `name`.
struct Credentials {
    std::string key_pem;
    std::string certificate_pem;
};
Credentials make_credentials(const std::string &name);
// The test CA's certificate (PEM).
std::string ca_pem();
// Signs a certificate request with the test CA (its CN kept).
std::string sign_request(const std::string &csr_pem);
// Whether `signature` (DER) is ECDSA over SHA-256(`message`) by `certificate`'s key.
bool verify(const std::string &certificate_pem, const std::string &message, const std::vector<uint8_t> &signature);
std::vector<uint8_t> base64_decode(const std::string &text);

class FakeMqtt : public sysmaker::port::Mqtt {
public:
    struct Message {
        std::string topic;
        std::string payload;
        int qos;
        bool retain;
    };

    bool start(const sysmaker::port::MqttConfig &config, sysmaker::port::MqttEvents *events) override;
    int enqueue(const std::string &topic, std::string_view payload, int qos, bool retain) override;
    int publish(const std::string &topic, std::string_view payload, int qos, bool retain) override;
    void subscribe(const std::string &topic, int qos) override;
    void disconnect() override;

    // Plays the broker.
    void connect();
    void deliver(const std::string &topic, const std::string &payload, bool retained = false);
    std::vector<Message> sent();
    // The last message on a topic ending in `suffix`; empty topic for none.
    Message last(const std::string &suffix);
    std::vector<std::string> subscriptions();

    sysmaker::port::MqttConfig config;
    sysmaker::port::MqttEvents *events = nullptr;
    bool started = false;
    bool disconnected = false;

private:
    std::mutex mutex_;
    std::vector<Message> sent_;
    std::vector<std::string> subscriptions_;
    int id_ = 0;
};

}  // namespace test
