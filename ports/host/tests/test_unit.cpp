// Unit tests of the core's parts, without sysmaker::start().
#include <atomic>
#include <cstring>
#include <fstream>
#include <sstream>

#include "core/internal.h"
#include "host_port.h"
#include "support.h"
#include "sysmaker/sysmaker.h"
#include "test.h"

using namespace sysmaker;

namespace {

std::string read_file(const std::string &path)
{
    std::ifstream in(path, std::ios::binary);
    std::stringstream text;
    text << in.rdbuf();
    return text.str();
}

std::string trimmed(std::string text)
{
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) {
        text.pop_back();
    }
    return text;
}

Json parse(const std::string &text)
{
    return Json::parse(text);
}

}  // namespace

// --- The release's facts ---------------------------------------------------------

TEST(a01_version_is_the_version_file)
{
    CHECK_EQ(std::string(version()), trimmed(read_file(std::string(SYSMAKER_ROOT) + "/VERSION")));
    CHECK_EQ(std::string(port_name()), std::string("host"));
}

TEST(a02_device_ca_is_the_component_s_pem)
{
    const std::string pem = read_file(std::string(SYSMAKER_ROOT) + "/components/sysmaker_os/certs/sysmaker-device-ca.pem");
    CHECK(!pem.empty());
    CHECK_EQ(trimmed(std::string(port::device_ca_pem())), trimmed(pem));
}

// --- Json ----------------------------------------------------------------------------

TEST(b01_json_builds_and_reads)
{
    Json json = Json::object();
    json.set("name", "house").set("count", 3).set("on", true).set("ratio", 0.5);
    Json list = Json::array();
    list.push(1).push("two");
    json.set("list", list);
    CHECK_EQ(json.dump(), std::string(R"({"name":"house","count":3,"on":true,"ratio":0.5,"list":[1,"two"]})"));
    CHECK_EQ(json["name"].as_string(), std::string("house"));
    CHECK_EQ(json["count"].as_int(), 3);
    CHECK(json["on"].as_bool());
    CHECK_EQ(json["list"][1].as_string(), std::string("two"));
    CHECK_EQ(json["list"].size(), size_t(2));
    CHECK(!json["missing"].exists());
    CHECK_EQ(json["missing"].as_int(7), 7);
    CHECK(json.remove("ratio"));
    CHECK(!json.has("ratio"));
}

TEST(b02_json_parses_and_copies)
{
    Json json;
    CHECK(!Json::parse("{bad", json));
    CHECK(Json::parse(R"({"a":{"b":[true,null]}})", json));
    CHECK(json["a"]["b"][0].as_bool());
    CHECK(json["a"]["b"][1].is_null());
    Json copy = json["a"].copy();
    json.remove("a");
    CHECK_EQ(copy.dump(), std::string(R"({"b":[true,null]})"));
    Json moved = std::move(copy);
    CHECK(moved.is_object());
    int keys = 0;
    for (JsonView item : parse(R"({"x":1,"y":2})")) {
        keys += item.as_int();
    }
    CHECK_EQ(keys, 3);
}

// --- Settings ---------------------------------------------------------------------------

TEST(c01_settings_keep_values)
{
    Settings display("display");
    CHECK(display.usable());
    CHECK(display.get_bool("power", true));
    CHECK(display.set_bool("power", false));
    CHECK(!display.get_bool("power", true));
    CHECK(display.set_u32("colour", 0xFF8800));
    CHECK_EQ(display.get_u32("colour", 0), uint32_t(0xFF8800));
    CHECK(display.set_i64("big", -1234567890123LL));
    CHECK_EQ(display.get_i64("big", 0), int64_t(-1234567890123LL));
    CHECK(display.set_string("text", "104"));
    CHECK_EQ(display.get_string("text"), std::string("104"));
    const uint8_t blob[] = {1, 2, 3};
    CHECK(display.set_blob("blob", blob, sizeof blob));
    std::vector<uint8_t> out;
    CHECK(display.get_blob("blob", out));
    CHECK_EQ(out.size(), size_t(3));
    CHECK(display.has("text"));
    CHECK(display.erase("text"));
    CHECK(!display.has("text"));
    CHECK_EQ(display.get_string("text", "none"), std::string("none"));
    CHECK(display.erase_all());
    CHECK(!display.has("power"));
}

TEST(c02_settings_refuse_the_os_s_spaces)
{
    for (const char *space : {"board_config", "events", "factory_wifi", "nimble_bond"}) {
        Settings settings(space);
        CHECK(!settings.usable());
        CHECK(!settings.set_bool("x", true));
    }
    Settings too_long("a_name_that_is_too_long");
    CHECK(!too_long.usable());
}

// --- Identity ------------------------------------------------------------------------------

TEST(d01_device_ids_and_check_digits)
{
    CHECK(core::device_id_valid("HNUM-000001-5", "HNUM"));
    CHECK(!core::device_id_valid("HNUM-000001-4", "HNUM"));
    CHECK(!core::device_id_valid("HNUM-000001-5", "LAMP"));
    CHECK(!core::device_id_valid("HNUM-00001-5", "HNUM"));
    CHECK(!core::device_id_valid("", "HNUM"));
    CHECK_EQ(core::check_digit("HNUM000001"), 5);
}

// --- Pages -----------------------------------------------------------------------------------

TEST(e01_html_escape_and_form_values)
{
    CHECK_EQ(core::html_escape(R"(<a href="x">Tom & Jerry's</a>)"),
             std::string("&lt;a href=&quot;x&quot;&gt;Tom &amp; Jerry&#39;s&lt;/a&gt;"));
    CHECK_EQ(core::form_value("ssid=My+Home%21&pass=a%26b", "ssid"), std::string("My Home!"));
    CHECK_EQ(core::form_value("ssid=My+Home%21&pass=a%26b", "pass"), std::string("a&b"));
    CHECK_EQ(core::form_value("ssid=x", "pass"), std::string(""));
    CHECK_EQ(core::form_value("passport=1&pass=2", "pass"), std::string("2"));
}

TEST(e02_captive_dns_answers_every_a_lookup)
{
    const uint8_t query[] = {0x12, 0x34, 0x01, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                             7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 3, 'c', 'o', 'm', 0,
                             0x00, 0x01, 0x00, 0x01};
    uint8_t reply[512];
    const size_t n = core::captive_dns_answer(0x01020304, query, sizeof query, reply, sizeof reply);
    CHECK(n > sizeof query);
    CHECK_EQ(int(reply[0]), 0x12);
    CHECK_EQ(int(reply[1]), 0x34);
    CHECK((reply[2] & 0x80) != 0);       // an answer
    CHECK_EQ(int(reply[7]), 1);          // one answer record
    CHECK_EQ(int(reply[n - 4]), 4);      // 4.3.2.1
    CHECK_EQ(int(reply[n - 1]), 1);
    CHECK_EQ(core::captive_dns_answer(0x01020304, query, 5, reply, sizeof reply), size_t(0));
}

// --- Events and claims ---------------------------------------------------------------------------

TEST(f01_event_json)
{
    cJSON *data = cJSON_CreateObject();
    cJSON_AddNumberToObject(data, "level", 3);
    const Json event = parse(core::event_json("display.changed", "now 104", data));
    CHECK_EQ(event["type"].as_string(), std::string("display.changed"));
    CHECK_EQ(event["message"].as_string(), std::string("now 104"));
    CHECK_EQ(event["data"]["level"].as_int(), 3);
    const Json bare = parse(core::event_json("online", nullptr, nullptr));
    CHECK_EQ(bare["type"].as_string(), std::string("online"));
    CHECK(!bare.has("message"));
}

TEST(f02_base64_and_nonces)
{
    const auto b64 = [](const char *text) {
        return core::base64_encode(reinterpret_cast<const uint8_t *>(text), strlen(text));
    };
    CHECK_EQ(b64(""), std::string(""));
    CHECK_EQ(b64("f"), std::string("Zg=="));
    CHECK_EQ(b64("fo"), std::string("Zm8="));
    CHECK_EQ(b64("foo"), std::string("Zm9v"));
    CHECK(core::claim_nonce_valid("abcdefghijklmnop"));
    CHECK(!core::claim_nonce_valid("short"));
    CHECK(!core::claim_nonce_valid("abcdefghijklmnop!"));
}

// --- Board config ------------------------------------------------------------------------------------

TEST(g01_board_config_from_the_portal)
{
    CHECK(!core::board_config_apply("not json"));
    CHECK(core::board_config_apply(
        R"({"telemetry":{"interval":5,"fields":["uptime","rssi"]},"debug":{"level":"warn"},"bluetooth":{"enabled":false}})"));
    core::BoardConfig config = core::board_config_get();
    CHECK_EQ(config.telemetry_interval, 10);  // at least 10 s
    CHECK(config.debug_level == LogLevel::Warn);
    CHECK(!config.bluetooth_enabled);
    CHECK(core::telemetry_field_wanted("uptime"));
    CHECK(!core::telemetry_field_wanted("heap"));
    CHECK(core::board_config_apply(R"({"telemetry":{"interval":99999}})"));
    config = core::board_config_get();
    CHECK_EQ(config.telemetry_interval, 3600);
    CHECK(config.bluetooth_enabled);
    CHECK(config.debug_level == LogLevel::None);
}

// --- Commands --------------------------------------------------------------------------------------------

TEST(h01_portal_only_commands)
{
    using core::CommandResult;
    for (const char *name : {"firmware", "config", "restart", "crash", "bluetooth_forget"}) {
        CHECK(core::command_run(Source::Bluetooth, name, "", false) == CommandResult::NotAllowed);
        CHECK(core::command_run(Source::Local, name, "", false) == CommandResult::NotAllowed);
    }
    // A retained crash command never runs (it would on every connect).
    CHECK(core::command_run(Source::Portal, "crash", "", true) == CommandResult::Done);
}

TEST(h02_device_commands)
{
    using core::CommandResult;
    CHECK(core::command_run(Source::Portal, "identify", "", false) == CommandResult::Unknown);
    std::atomic<int> identified{0};
    on_identify([&] { identified++; });
    CHECK(core::command_run(Source::Bluetooth, "identify", "", false) == CommandResult::Done);
    CHECK_EQ(identified.load(), 1);

    std::string got;
    Source source = Source::Portal;
    on_command("display", [&](const Command &command) {
        got = command.json()["text"].as_string();
        source = command.source;
        return true;
    });
    CHECK(core::command_run(Source::Bluetooth, "display", R"({"text":"104"})", false) == CommandResult::Done);
    CHECK_EQ(got, std::string("104"));
    CHECK(source == Source::Bluetooth);
    CHECK(run_command("display", R"({"text":"12"})"));
    CHECK_EQ(got, std::string("12"));
    CHECK(source == Source::Local);

    CHECK(core::command_run(Source::Portal, "dance", "", false) == CommandResult::Unknown);
    on_other_commands([](const Command &command) { return command.name == "dance"; });
    CHECK(core::command_run(Source::Portal, "dance", "", false) == CommandResult::Done);
    CHECK(core::command_run(Source::Portal, "sing", "", false) == CommandResult::Unknown);
}

// --- Serial provisioning ------------------------------------------------------------------------------------

TEST(i01_serial_provisioning)
{
    const auto ask = [](const std::string &json) { return parse(core::provision_answer("SYSMAKER " + json)); };
    CHECK(core::provision_answer("I (123) boot: hello").empty());  // not for us

    Json hello = ask(R"({"op":"hello"})");
    CHECK_EQ(hello["op"].as_string(), std::string("hello"));
    CHECK_EQ(hello["protocol"].as_int(), 1);
    CHECK_EQ(hello["mac"].as_string(), std::string("02:53:4D:00:00:01"));
    CHECK_EQ(hello["os"].as_string(), std::string(version()));
    CHECK_EQ(hello["port"].as_string(), std::string("host"));
    CHECK(!hello["provisioned"].as_bool(true));

    CHECK_EQ(ask(R"({"nope":1})")["code"].as_string(), std::string("invalid"));
    CHECK_EQ(ask(R"({"op":"dance"})")["code"].as_string(), std::string("unknown"));
    CHECK_EQ(ask(R"({"op":"csr","device_id":"HNUM-000001-4"})")["code"].as_string(), std::string("invalid"));

    // provision before csr: no key yet.
    const test::Credentials other = test::make_credentials("HNUM-000001-5");
    Json provision = Json::object();
    provision.set("op", "provision").set("device_id", "HNUM-000001-5").set("hardware", "rev 1").set("channel", "stable");
    provision.set("certificate", other.certificate_pem);
    CHECK_EQ(ask(provision.dump())["code"].as_string(), std::string("no_key"));

    Json csr = ask(R"({"op":"csr","device_id":"HNUM-000001-5"})");
    CHECK_EQ(csr["device_id"].as_string(), std::string("HNUM-000001-5"));
    const std::string request = csr["csr"].as_string();
    CHECK(request.find("-----BEGIN CERTIFICATE REQUEST-----") == 0);

    // A certificate for another key.
    CHECK_EQ(ask(provision.dump())["code"].as_string(), std::string("mismatch"));
    // A certificate for this key but another device.
    std::string seven;
    for (char digit = '0'; digit <= '9' && seven.empty(); digit++) {
        if (core::device_id_valid(std::string("HNUM-000007-") + digit, "HNUM")) {
            seven = std::string("HNUM-000007-") + digit;
        }
    }
    Json csr7 = ask(R"({"op":"csr","device_id":")" + seven + R"("})");
    const std::string for_seven = test::sign_request(csr7["csr"].as_string());
    CHECK(!for_seven.empty());
    csr = ask(R"({"op":"csr","device_id":"HNUM-000001-5"})");
    const std::string certificate = test::sign_request(csr["csr"].as_string());
    CHECK(!certificate.empty());
    provision.set("certificate", for_seven);
    CHECK_EQ(ask(provision.dump())["code"].as_string(), std::string("mismatch"));

    provision.set("certificate", certificate);
    Json wifi = Json::object();
    wifi.set("ssid", "Factory").set("password", "secret123");
    provision.set("wifi", wifi);
    Json done = ask(provision.dump());
    CHECK(done["ok"].as_bool());
    CHECK_EQ(done["device_id"].as_string(), std::string("HNUM-000001-5"));

    port::FactoryData factory;
    CHECK(host::storage()->read_factory(factory) == port::FactoryRead::Ok);
    CHECK_EQ(factory.device_id, std::string("HNUM-000001-5"));
    CHECK_EQ(factory.product, std::string("HNUM"));
    CHECK_EQ(factory.hardware_revision, std::string("rev 1"));
    CHECK_EQ(factory.channel, std::string("stable"));
    CHECK_EQ(factory.mqtt_certificate, certificate);
    CHECK(factory.mqtt_key.find("PRIVATE KEY-----") != std::string::npos);
    std::string ssid;
    std::string password;
    CHECK(core::factory_wifi_get(ssid, password));
    CHECK_EQ(ssid, std::string("Factory"));
    CHECK_EQ(password, std::string("secret123"));
    core::factory_wifi_erase();

    // Once provisioned, it only says hello.
    core::identity_load();
    CHECK(core::identity().has_mqtt_credentials());
    CHECK(ask(R"({"op":"hello"})")["provisioned"].as_bool());
    CHECK_EQ(ask(R"({"op":"csr","device_id":"HNUM-000001-5"})")["code"].as_string(), std::string("provisioned"));
    host::clear_factory();
    core::identity_load();
    CHECK(!core::identity().provisioned());
}

// --- Hardware -------------------------------------------------------------------------------------------------

namespace {

host::Pin pin_state(int number)
{
    for (const host::Pin &pin : host::pins()) {
        if (pin.number == number) {
            return pin;
        }
    }
    return {};
}

}  // namespace

TEST(j01_gpio_and_pwm)
{
    CHECK(hw::gpio::output(4, true));
    CHECK(pin_state(4).output);
    CHECK(pin_state(4).level);
    CHECK(hw::gpio::write(4, false));
    CHECK(!pin_state(4).level);
    CHECK(hw::gpio::input(5, hw::Pull::Down));
    host::set_input(5, true);
    CHECK(hw::gpio::read(5));

    hw::Pwm pwm;
    CHECK(pwm.begin(6, 5000, 10));
    CHECK(pwm.write(0.5f));
    CHECK_EQ(pin_state(6).pwm_duty, 512);  // round(0.5 * 1023)
    CHECK(pwm.write(2.0f));
    CHECK_EQ(pin_state(6).pwm_duty, 1023);
    hw::Pwm servo;
    CHECK(servo.begin(9, 50, 14));
    CHECK(servo.write_us(1500));  // 7.5 % of 20 ms
    CHECK_EQ(pin_state(9).pwm_duty, 1229);
    servo.end();
    CHECK(!servo.started());

    host::set_adc_mv(1, 1650);
    CHECK_EQ(hw::adc::read_mv(1), 1650);
}

TEST(j02_led_strip_sends_grb_with_brightness)
{
    hw::LedStrip strip;
    CHECK(strip.begin(8, 2));
    strip.set(0, 255, 0, 0);
    strip.set(1, 10, 20, 30);
    CHECK(strip.show());
    std::vector<uint8_t> bytes = host::strip_bytes(8);
    CHECK_EQ(bytes.size(), size_t(6));
    CHECK_EQ(int(bytes[0]), 0);    // green first
    CHECK_EQ(int(bytes[1]), 255);  // red
    CHECK_EQ(int(bytes[3]), 20);
    CHECK_EQ(int(bytes[4]), 10);
    strip.brightness(128);
    CHECK(strip.show());
    bytes = host::strip_bytes(8);
    CHECK_EQ(int(bytes[1]), 128);
    CHECK_EQ(int(bytes[5]), 15);  // 30 * 128 / 255, rounded

    hw::LedStrip rgbw;
    CHECK(rgbw.begin(10, 1, hw::LedChip::Sk6812Rgbw));
    rgbw.fill(1, 2, 3, 4);
    CHECK(rgbw.show());
    bytes = host::strip_bytes(10);
    CHECK_EQ(bytes.size(), size_t(4));
    CHECK_EQ(int(bytes[0]), 2);
    CHECK_EQ(int(bytes[3]), 4);
}

TEST(j03_button_debounces_and_long_presses)
{
    std::atomic<int> presses{0};
    std::atomic<int> releases{0};
    std::atomic<int> clicks{0};
    std::atomic<int> longs{0};
    hw::Button button(12);  // active low, pull-up
    button.on_press([&] { presses++; })
        .on_release([&] { releases++; })
        .on_click([&] { clicks++; })
        .on_long_press([&] { longs++; }, 300);
    CHECK(pin_state(12).pull == hw::Pull::Up);
    CHECK(!button.pressed());

    // A 10 ms glitch is no press.
    host::set_input(12, false);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    host::set_input(12, true);
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    CHECK_EQ(presses.load(), 0);

    host::set_input(12, false);
    CHECK(test::wait_until([&] { return presses.load() == 1; }));
    host::set_input(12, true);
    CHECK(test::wait_until([&] { return clicks.load() == 1; }));
    CHECK_EQ(releases.load(), 1);

    host::set_input(12, false);
    CHECK(test::wait_until([&] { return longs.load() == 1; }));
    host::set_input(12, true);
    CHECK(test::wait_until([&] { return releases.load() == 2; }));
    CHECK_EQ(clicks.load(), 1);  // a long press isn't a click
}
