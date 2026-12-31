// The whole OS, started once against a fake broker (named z… so it runs last).
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>

#include "core/internal.h"
#include "host_port.h"
#include "support.h"
#include "sysmaker/sysmaker.h"
#include "test.h"

using namespace sysmaker;

namespace {

constexpr const char *kDevice = "HNUM-000001-5";
constexpr const char *kBase = "sysmaker/HNUM/HNUM-000001-5/";

test::FakeMqtt s_broker;
test::Credentials s_credentials;
std::atomic<int> s_restarts{0};
std::atomic<int> s_started{0};
std::string s_display;  // the last display command's text
std::mutex s_display_mutex;
uint16_t s_http_port = 0;

std::vector<Json> events_of_type(const std::string &type)
{
    std::vector<Json> out;
    for (const test::FakeMqtt::Message &message : s_broker.sent()) {
        if (message.topic == std::string(kBase) + "events") {
            Json event = Json::parse(message.payload);
            if (event["type"].as_string() == type) {
                out.push_back(event);
            }
        }
    }
    return out;
}

std::string http_get(uint16_t port, const std::string &path)
{
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof address) != 0) {
        close(fd);
        return "";
    }
    const std::string request = "GET " + path + " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    (void)!write(fd, request.data(), request.size());
    std::string response;
    char buffer[4096];
    ssize_t n;
    while ((n = read(fd, buffer, sizeof buffer)) > 0) {
        response.append(buffer, static_cast<size_t>(n));
    }
    close(fd);
    return response;
}

}  // namespace

TEST(z01_start_connects_with_the_board_s_certificate)
{
    s_credentials = test::make_credentials(kDevice);
    port::FactoryData factory;
    factory.device_id = kDevice;
    factory.product = "HNUM";
    factory.hardware_revision = "rev 1";
    factory.channel = "stable";
    factory.mqtt_certificate = s_credentials.certificate_pem;
    factory.mqtt_key = s_credentials.key_pem;
    host::set_factory(factory);
    host::on_restart([] { s_restarts++; });
    s_http_port = static_cast<uint16_t>(20000 + getpid() % 20000);
    host::config().http_port = s_http_port;
    port::platform().mqtt = &s_broker;

    on_command("display", [](const Command &command) {
        std::lock_guard<std::mutex> lock(s_display_mutex);
        s_display = command.json()["text"].as_string();
        return true;
    });
    state::set("power", true);
    state::on_report([](Json &state) { state.set("text", "104"); });
    telemetry::add("brightness", [] { return Json(42); });

    static Device device;
    device.name = "House number";
    device.manifest = R"({"manifest":2,"commands":{"display":{"label":"Display","fields":{}}}})";
    device.start = [] { s_started++; };
    device.page = [](std::vector<PageRow> &rows) { rows.emplace_back("Showing", "104 <b>"); };
    device.options.mqtt_uri = "mqtts://broker.test:8883";
    start(device);

    CHECK_EQ(s_started.load(), 1);
    CHECK_EQ(device_id(), std::string(kDevice));
    CHECK_EQ(product(), std::string("HNUM"));
    CHECK_EQ(hardware_revision(), std::string("rev 1"));
    CHECK_EQ(std::string(firmware_version()), std::string("0.12.0"));
    CHECK(test::wait_until([] { return s_broker.started; }));
    const port::MqttConfig &config = s_broker.config;
    CHECK_EQ(config.uri, std::string("mqtts://broker.test:8883"));
    CHECK_EQ(config.client_id, std::string(kDevice));
    CHECK_EQ(std::string(config.certificate_pem), s_credentials.certificate_pem);
    CHECK_EQ(std::string(config.key_pem), s_credentials.key_pem);
    CHECK_EQ(std::string(config.ca_pem), std::string(port::device_ca_pem()));
    // Pointers to the CA text and the identity, not copies (2.0.1).
    CHECK(config.ca_pem == port::device_ca_pem());
    CHECK_EQ(config.keepalive_s, 30);
    CHECK_EQ(config.will_topic, std::string(kBase) + "events");
    CHECK_EQ(config.will_payload, std::string(R"({"type":"offline"})"));
    CHECK_EQ(config.will_qos, 1);
    CHECK(!config.will_retain);
    CHECK_EQ(config.reconnect_ms, 10000);
    CHECK_EQ(config.outbox_limit, uint32_t(32 * 1024));
    CHECK_EQ(config.buffer_size, 3584 + 512);
    CHECK(!connected());
}

TEST(z02_connect_sends_manifest_online_and_state)
{
    s_broker.connect();
    CHECK(connected());
    const std::vector<std::string> subscriptions = s_broker.subscriptions();
    CHECK_EQ(subscriptions.size(), size_t(1));
    CHECK_EQ(subscriptions.empty() ? std::string() : subscriptions[0], std::string(kBase) + "cmd/#");

    CHECK(test::wait_until([] { return !s_broker.last("/state").topic.empty(); }));
    const test::FakeMqtt::Message manifest = s_broker.last("/manifest");
    CHECK_EQ(manifest.topic, std::string(kBase) + "manifest");
    CHECK(manifest.retain);
    CHECK_EQ(manifest.qos, 1);
    const Json manifest_json = Json::parse(manifest.payload);
    CHECK_EQ(manifest_json["firmware"].as_string(), std::string("0.12.0"));
    CHECK_EQ(manifest_json["os"].as_string(), std::string(version()));
    CHECK_EQ(manifest_json["manifest"]["manifest"].as_int(), 2);

    const std::vector<Json> online = events_of_type("online");
    CHECK_EQ(online.size(), size_t(1));
    if (!online.empty()) {
        const JsonView data = online[0]["data"];
        CHECK_EQ(data["firmware"].as_string(), std::string("0.12.0"));
        CHECK_EQ(data["os"].as_string(), std::string(version()));
        CHECK_EQ(data["hardware"].as_string(), std::string("rev 1"));
        CHECK_EQ(data["reset"].as_string(), std::string("power-on"));
        CHECK(data["bluetooth"].has("enabled"));
        CHECK(data["power"].as_bool());
        CHECK_EQ(data["text"].as_string(), std::string("104"));
        CHECK(!data.has("port"));  // the wire is 1.3.1's
        bool brightness = false;
        for (JsonView field : data["telemetry_fields"]) {
            brightness = brightness || field.as_string() == "brightness";
        }
        CHECK(brightness);
    }
    CHECK_EQ(events_of_type("boot.power_on").size(), size_t(1));

    const test::FakeMqtt::Message state = s_broker.last("/state");
    CHECK(state.retain);
    CHECK_EQ(state.qos, 1);
    const Json state_json = Json::parse(state.payload);
    CHECK(state_json["power"].as_bool());
    CHECK_EQ(state_json["text"].as_string(), std::string("104"));

    // The order: manifest, then online, then the state.
    int manifest_at = -1, online_at = -1, state_at = -1, i = 0;
    for (const test::FakeMqtt::Message &message : s_broker.sent()) {
        if (message.topic == std::string(kBase) + "manifest" && manifest_at < 0) manifest_at = i;
        if (message.payload.find("\"type\":\"online\"") != std::string::npos && online_at < 0) online_at = i;
        if (message.topic == std::string(kBase) + "state" && state_at < 0) state_at = i;
        i++;
    }
    CHECK(manifest_at >= 0 && manifest_at < online_at && online_at < state_at);
}

TEST(z03_commands_events_and_state_changes)
{
    s_broker.deliver(std::string(kBase) + "cmd/display", R"({"text":"12"})");
    {
        std::lock_guard<std::mutex> lock(s_display_mutex);
        CHECK_EQ(s_display, std::string("12"));
    }
    // Not this board's topic: ignored.
    s_broker.deliver("sysmaker/HNUM/HNUM-000002-3/cmd/display", R"({"text":"99"})");
    {
        std::lock_guard<std::mutex> lock(s_display_mutex);
        CHECK_EQ(s_display, std::string("12"));
    }

    Json data = Json::object();
    data.set("text", "12");
    events::raise("display.changed", "now 12", data);
    CHECK(test::wait_until([] { return !events_of_type("display.changed").empty(); }));
    const std::vector<Json> changed = events_of_type("display.changed");
    if (!changed.empty()) {
        CHECK_EQ(changed[0]["message"].as_string(), std::string("now 12"));
        CHECK_EQ(changed[0]["data"]["text"].as_string(), std::string("12"));
        CHECK(changed[0]["ts"].as_int64() > 0);  // the host's clock is set
    }

    const size_t before = s_broker.sent().size();
    state::set("power", false);
    CHECK(test::wait_until([&] {
        const test::FakeMqtt::Message state = s_broker.last("/state");
        return s_broker.sent().size() > before && !Json::parse(state.payload)["power"].as_bool(true);
    }));

    // cmd/config: telemetry every 10 s, only uptime and the device's brightness.
    s_broker.deliver(std::string(kBase) + "cmd/config",
                     R"({"telemetry":{"interval":10,"fields":["uptime","brightness"]},"debug":{"level":"off"}})", true);
    CHECK_EQ(core::board_config_get().telemetry_interval, 10);
    CHECK(telemetry::wanted("brightness"));
    CHECK(!telemetry::wanted("heap"));
    CHECK(test::wait_until([] { return !s_broker.last("/telemetry").topic.empty(); }, 15000));
    const Json telemetry = Json::parse(s_broker.last("/telemetry").payload);
    CHECK(telemetry.has("uptime"));
    CHECK_EQ(telemetry["brightness"].as_int(), 42);
    CHECK(!telemetry.has("heap"));
    CHECK_EQ(s_broker.last("/telemetry").qos, 0);
}

TEST(z04_claim_signature_verifies_with_the_certificate)
{
    const std::string nonce = "n0nce_for_the_test-1234";
    const std::string signature = core::claim_signature(nonce);
    CHECK(!signature.empty());
    CHECK(test::verify(s_credentials.certificate_pem, std::string("sysmaker-claim:") + kDevice + ":" + nonce,
                       test::base64_decode(signature)));
    CHECK(!test::verify(s_credentials.certificate_pem, std::string("sysmaker-claim:") + kDevice + ":other",
                        test::base64_decode(signature)));
}

TEST(z05_status_page)
{
    const std::string page = http_get(s_http_port, "/");
    CHECK(page.find("HTTP/1.1 200") == 0);
    CHECK(page.find("House number") != std::string::npos);
    CHECK(page.find(kDevice) != std::string::npos);
    CHECK(page.find("104 &lt;b&gt;") != std::string::npos);  // the device's row, escaped
    CHECK(http_get(s_http_port, "/nothing").find("HTTP/1.1 404") == 0);
}

TEST(z06_restart_says_goodbye_first)
{
    CHECK_EQ(s_restarts.load(), 0);
    s_broker.deliver(std::string(kBase) + "cmd/restart", "");
    CHECK(test::wait_until([] { return s_restarts.load() == 1; }, 8000));
    const std::vector<Json> goodbye = events_of_type("offline.restart");
    CHECK_EQ(goodbye.size(), size_t(1));
    if (!goodbye.empty()) {
        CHECK_EQ(goodbye[0]["data"]["reason"].as_string(), std::string("restart command"));
    }
    CHECK(s_broker.disconnected);
    bool unconfirmed = false;
    for (const std::string &line : host::log_lines()) {
        unconfirmed = unconfirmed || line.find("didn't confirm") != std::string::npos;
    }
    CHECK(!unconfirmed);  // it waited for the broker's PUBACK, not the time-out
}
