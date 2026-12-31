// Serial provisioning: a board without its credentials talks to a
// provisioning tool (the browser's Web Serial page, or tools/provision.py)
// over its USB serial port, one JSON object per line. The board makes its own
// key, so the private key never leaves it:
//
//   tool  -> SYSMAKER {"op":"hello"}
//   board <- SYSMAKER {"op":"hello","protocol":1,"mac":"AA:BB:CC:DD:EE:FF","chip":"esp32s3",
//                      "firmware":"0.12.0","os":"2.0.0","port":"esp-idf","provisioned":false}
//            (the tool registers the board with the platform by its MAC and
//             gets its device ID)
//   tool  -> SYSMAKER {"op":"csr","device_id":"HNUM-000001-5"}
//   board <- SYSMAKER {"op":"csr","device_id":"HNUM-000001-5","csr":"-----BEGIN CERTIFICATE REQUEST-----…"}
//            (a new EC P-256 key, kept in RAM; CN = the device ID; the tool
//             has the platform sign it)
//   tool  -> SYSMAKER {"op":"provision","device_id":"HNUM-000001-5","hardware":"rev 1",
//                      "channel":"stable","certificate":"-----BEGIN CERTIFICATE-----…",
//                      "wifi":{"ssid":"Factory","password":"…"}}      ("wifi" optional)
//   board <- SYSMAKER {"op":"provision","ok":true,"device_id":"HNUM-000001-5"}
//            and restarts a second later, provisioned.
// Anything wrong gets {"op":…,"error":"<what>","code":"<word>"}. Lines
// without the "SYSMAKER " prefix (the board's log, the tool's noise) are
// ignored. The board only listens while it has no MQTT credentials.
#include <cstring>

#include "core/internal.h"

namespace sysmaker::core {

namespace {

constexpr const char *TAG = "provision";
constexpr const char *kPrefix = "SYSMAKER ";
constexpr int kProtocol = 1;
constexpr size_t kMaxLine = 6000;

// The key made for the last csr request (RAM only), and its device ID.
std::mutex s_mutex;
std::string s_key_pem;
std::string s_key_device_id;

std::string error_answer(const char *op, const char *code, const std::string &message)
{
    cJSON *answer = cJSON_CreateObject();
    cJSON_AddStringToObject(answer, "op", op);
    cJSON_AddStringToObject(answer, "error", message.c_str());
    cJSON_AddStringToObject(answer, "code", code);
    return print(answer);
}

std::string string_of(const cJSON *json, const char *key)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(json, key);
    return cJSON_IsString(item) && item->valuestring != nullptr ? item->valuestring : "";
}

std::string product_of(const std::string &device_id)
{
    const size_t dash = device_id.find('-');
    return dash == std::string::npos ? std::string() : device_id.substr(0, dash);
}

std::string hello()
{
    const std::array<uint8_t, 6> mac = P().system->chip_mac();
    cJSON *answer = cJSON_CreateObject();
    cJSON_AddStringToObject(answer, "op", "hello");
    cJSON_AddNumberToObject(answer, "protocol", kProtocol);
    cJSON_AddStringToObject(answer, "mac", mac_text(mac).c_str());
    cJSON_AddStringToObject(answer, "chip", P().system->chip());
    cJSON_AddStringToObject(answer, "firmware", firmware().version.c_str());
    cJSON_AddStringToObject(answer, "os", version());
    cJSON_AddStringToObject(answer, "port", P().system->name());
    cJSON_AddBoolToObject(answer, "provisioned", identity().has_mqtt_credentials());
    return print(answer);
}

std::string make_csr(const cJSON *request)
{
    const std::string device_id = string_of(request, "device_id");
    if (!device_id_valid(device_id, product_of(device_id))) {
        return error_answer("csr", "invalid", "device_id must be a SysMaker device ID (CODE-NNNNNN-C).");
    }
    if (P().crypto == nullptr) {
        return error_answer("csr", "unsupported", "This port can't make keys.");
    }
    std::string key_pem;
    std::string csr_pem;
    std::string error;
    if (!P().crypto->make_key(device_id, key_pem, csr_pem, error)) {
        SM_LOGE(TAG, "couldn't make a key (%s)", error.c_str());
        return error_answer("csr", "failed", "The board couldn't make a key: " + error);
    }
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_key_pem = std::move(key_pem);
        s_key_device_id = device_id;
    }
    SM_LOGI(TAG, "made a key and a certificate request for %s", device_id.c_str());
    cJSON *answer = cJSON_CreateObject();
    cJSON_AddStringToObject(answer, "op", "csr");
    cJSON_AddStringToObject(answer, "device_id", device_id.c_str());
    cJSON_AddStringToObject(answer, "csr", csr_pem.c_str());
    return print(answer);
}

std::string provision(const cJSON *request, bool &done)
{
    const std::string device_id = string_of(request, "device_id");
    std::string product = string_of(request, "product");
    if (product.empty()) {
        product = product_of(device_id);
    }
    if (!device_id_valid(device_id, product)) {
        return error_answer("provision", "invalid", "device_id must be a SysMaker device ID of the product.");
    }
    const std::string certificate = string_of(request, "certificate");
    const std::string hardware = string_of(request, "hardware");
    const std::string channel = string_of(request, "channel");
    if (hardware.empty() || hardware.size() > 64 || channel.size() > 64) {
        return error_answer("provision", "invalid", "hardware (1 to 64 characters) is missing.");
    }
    if (!is_pem(certificate, "CERTIFICATE") || certificate.size() > 4000) {
        return error_answer("provision", "invalid", "certificate must be a PEM certificate.");
    }
    std::string key_pem;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_key_device_id != device_id || s_key_pem.empty()) {
            return error_answer("provision", "no_key", "Ask for a certificate request (op csr) for this device ID first.");
        }
        key_pem = s_key_pem;
    }
    std::string name;
    std::string error;
    if (!P().crypto->certificate_matches(key_pem, certificate, name, error)) {
        return error_answer("provision", "mismatch", "The certificate isn't for this board's key: " + error);
    }
    if (name != device_id) {
        return error_answer("provision", "mismatch", "The certificate is for \"" + name + "\", not " + device_id + ".");
    }

    port::FactoryData data;
    data.device_id = device_id;
    data.product = product;
    data.hardware_revision = hardware;
    data.channel = channel;
    data.mqtt_certificate = certificate;
    data.mqtt_key = key_pem;
    if (!P().storage->write_factory(data)) {
        return error_answer("provision", "failed", "The board couldn't write its factory data.");
    }
    const cJSON *wifi = cJSON_GetObjectItemCaseSensitive(request, "wifi");
    const std::string ssid = string_of(wifi, "ssid");
    if (!ssid.empty() && ssid.size() <= 32) {
        const std::string password = string_of(wifi, "password");
        P().storage->set_string("factory_wifi", "ssid", ssid);
        if (!password.empty()) {
            P().storage->set_string("factory_wifi", "pass", password);
        }
    }
    SM_LOGI(TAG, "provisioned as %s (hardware %s); restarting", device_id.c_str(), hardware.c_str());
    done = true;
    cJSON *answer = cJSON_CreateObject();
    cJSON_AddStringToObject(answer, "op", "provision");
    cJSON_AddTrueToObject(answer, "ok");
    cJSON_AddStringToObject(answer, "device_id", device_id.c_str());
    return print(answer);
}

std::string answer_for(const std::string &line, bool &done)
{
    done = false;
    std::string_view text(line);
    if (text.substr(0, strlen(kPrefix)) != kPrefix) {
        return {};
    }
    text.remove_prefix(strlen(kPrefix));
    cJSON *request = cJSON_ParseWithLength(text.data(), text.size());
    const std::string op = string_of(request, "op");
    std::string answer;
    if (!cJSON_IsObject(request) || op.empty()) {
        answer = error_answer("", "invalid", R"(A request is {"op":"hello"|"csr"|"provision", …}.)");
    } else if (identity().has_mqtt_credentials() && op != "hello") {
        answer = error_answer(op.c_str(), "provisioned", "This board is provisioned already.");
    } else if (op == "hello") {
        answer = hello();
    } else if (op == "csr") {
        answer = make_csr(request);
    } else if (op == "provision") {
        answer = provision(request, done);
    } else {
        answer = error_answer(op.c_str(), "unknown", "This board doesn't know that request.");
    }
    cJSON_Delete(request);
    return answer;
}

void provision_task(void *)
{
    port::Serial &serial = *P().serial;
    std::string line;
    serial.write_line(std::string(kPrefix) + hello());
    while (true) {
        if (!serial.read_line(line, 1000)) {
            continue;
        }
        if (line.size() > kMaxLine) {
            continue;
        }
        bool done = false;
        const std::string answer = answer_for(line, done);
        if (!answer.empty()) {
            serial.write_line(std::string(kPrefix) + answer);
        }
        if (done) {
            P().system->sleep_ms(1000);  // the answer goes out first
            restart_now();
        }
    }
}

}  // namespace

std::string provision_answer(const std::string &line)
{
    bool done = false;
    return answer_for(line, done);
}

void provision_listen()
{
    if (P().serial == nullptr || identity().has_mqtt_credentials()) {
        return;
    }
    if (!P().serial->start()) {
        SM_LOGW(TAG, "the serial port didn't start: no serial provisioning");
        return;
    }
    // Key generation and the certificate request need a large stack.
    if (!P().system->start_task("provision", 8192, 2, provision_task, nullptr)) {
        SM_LOGW(TAG, "couldn't start serial provisioning");
        return;
    }
    SM_LOGI(TAG, "waiting for a provisioning tool on the serial port");
}

}  // namespace sysmaker::core
