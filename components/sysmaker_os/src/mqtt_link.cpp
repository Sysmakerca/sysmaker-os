// The board's connection to the SysMaker MQTT broker (messaging v2). Topics,
// under sysmaker/<product>/<device ID>/:
//   events     QoS 1: everything the board reports, {"type","ts","message","data"}
//              (sysmaker/events.h). "online" on every connect (firmware, os,
//              hardware, ip, reset, uptime, bluetooth {enabled, paired}, the
//              device's status hook, telemetry_fields); "boot.<reason>" on the
//              first connect after each boot; Wi-Fi, IP and memory changes;
//              bluetooth.paired / bluetooth.forgotten; "offline.restart"
//              before a deliberate restart (restart_board). The last will is
//              {"type":"offline"}. Events raised while offline wait in the
//              client's outbox.
//   manifest   QoS 1, retained: what the running firmware does,
//              {"firmware","os","manifest"} (the device's App::manifest, or
//              null), on every connect, before the online event.
//   state      QoS 1, retained: the device's state (device_info.h), right
//              after every online event and whenever the device calls
//              sysmaker::state_changed().
//   telemetry  QoS 0, only from its timer: the configured fields of uptime,
//              rssi, heap, heap_min, psram, temperature and the device's own.
//   debug      QoS 0: log lines, when the portal turns them on (debug_log.h).
//   crash      QoS 1: the last crash's core-dump summary (crash_report.h),
//              once; the dump is erased when the broker acknowledges it.
//   ota        firmware update progress: downloading, restarting, failed.
// Every cmd/<name> goes to command_run (commands.h), the path Bluetooth
// commands take too:
//   cmd/config (retained) telemetry interval and fields, debug level,
//              Bluetooth on or off (board_config.h), applied at once and kept
//              for the next boot.
//   cmd/restart, cmd/identify (the device's identify hook), cmd/firmware
//              (the release to install, retained; empty when there is none:
//              the board installs firmware only when the platform says so),
//              and any other cmd/<name> goes to the device's command hook
//              (e.g. the house number's retained cmd/display).
//   cmd/crash  a deliberate crash, for testing crash reports.
//   cmd/bluetooth_forget  forgets every paired phone (bluetooth.h).
// The broker only lets this board use its own topics (deploy/vps/mosquitto/acl
// in the platform), and knows it by the device ID in its certificate.
//
// The MQTT client holds its lock while it connects, so anything that would
// wait on it (events, telemetry, the minute's checks, the crash report) runs
// on this file's own task, "mqtt_link"; the client's task only runs commands.
#include "mqtt_link.h"
#include "sysmaker/app.h"

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cmath>
#include <string>
#include <string_view>

#include "cJSON.h"
#include "driver/temperature_sensor.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "mqtt_client.h"

#include "bluetooth.h"
#include "board_config.h"
#include "commands.h"
#include "crash_report.h"
#include "sysmaker/debug_log.h"
#include "device_identity.h"
#include "device_info.h"
#include "sysmaker/events.h"
#include "ota.h"

// The SysMaker Device CA (main/certs), the only CA trusted for the broker.
extern const char kDeviceCaPem[] asm("_binary_sysmaker_device_ca_pem_start");

namespace {

constexpr const char *TAG = "mqtt";
constexpr const char *kLastWill = "{\"type\":\"offline\"}";
constexpr int64_t kCheckEveryUs = 60LL * 1000 * 1000;
constexpr uint64_t kOutboxLimit = 32 * 1024;  // queued events while offline; more are dropped
constexpr int kMaxCommandBytes = 3584;        // the largest command payload; the portal sends no larger
constexpr TickType_t kRestartAckWait = pdMS_TO_TICKS(5000);
constexpr TickType_t kDisconnectWait = pdMS_TO_TICKS(2000);

constexpr EventBits_t kRestartAcked = BIT0;  // the broker has offline.restart
constexpr EventBits_t kDisconnected = BIT1;

enum class State { NotStarted, NoCertificate, Connecting, Connected };

std::atomic<State> s_state{State::NotStarted};
std::atomic<int> s_last_error{0};
esp_mqtt_client_handle_t s_client = nullptr;
std::string s_events_topic;  // "sysmaker/HNUM/HNUM-000001-5/events"
std::string s_state_topic;
std::string s_manifest_topic;
std::string s_telemetry_topic;
std::string s_debug_topic;
std::string s_crash_topic;
std::string s_ota_topic;
std::string s_command_prefix;
std::atomic<int64_t> s_failed_update{0};  // not tried again in this boot
std::atomic<TaskHandle_t> s_mqtt_task{nullptr};
temperature_sensor_handle_t s_temperature = nullptr;

// For the mqtt_link task, from other tasks (followed by events_wake()).
std::atomic<bool> s_connected{false};     // just connected: send online & co.
std::atomic<bool> s_reschedule{false};    // new settings: restart the telemetry timer
std::atomic<bool> s_state_dirty{false};   // the device's state changed: publish it
std::atomic<bool> s_crash_acked{false};   // the broker has the crash report
std::atomic<int> s_crash_msg_id{-1};

std::atomic<bool> s_restarting{false};
std::atomic<int> s_restart_msg_id{-1};
const char *s_restart_reason = "";
void (*s_restart_last_step)() = nullptr;
EventGroupHandle_t s_restart_bits = nullptr;

std::string ip_text()
{
    esp_netif_ip_info_t ip = {};
    esp_netif_get_ip_info(esp_netif_get_handle_from_ifkey("WIFI_STA_DEF"), &ip);
    char text[16];
    snprintf(text, sizeof text, IPSTR, IP2STR(&ip.ip));
    return text;
}

double uptime_seconds()
{
    return static_cast<double>(esp_timer_get_time() / 1000000);
}

// Why the board last started, for telling crashes and power problems apart.
const char *reset_reason_text()
{
    switch (esp_reset_reason()) {
    case ESP_RST_POWERON: return "power-on";
    case ESP_RST_EXT: return "reset pin";
    case ESP_RST_SW: return "software";
    case ESP_RST_PANIC: return "crash";
    case ESP_RST_INT_WDT: return "interrupt watchdog";
    case ESP_RST_TASK_WDT: return "task watchdog";
    case ESP_RST_WDT: return "watchdog";
    case ESP_RST_DEEPSLEEP: return "deep sleep";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_USB: return "usb";
    case ESP_RST_JTAG: return "jtag";
    default: return "unknown";
    }
}

const char *boot_event_type()
{
    switch (esp_reset_reason()) {
    case ESP_RST_POWERON: return "boot.power_on";
    case ESP_RST_SW: return "boot.software";
    case ESP_RST_PANIC: return "boot.crash";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT: return "boot.watchdog";
    case ESP_RST_BROWNOUT: return "boot.brownout";
    default: return "boot.other";
    }
}

// Into the client's outbox: sent now when online, or once the board is back.
int enqueue(const std::string &topic, const char *text, int qos, bool retain = false)
{
    const int id = esp_mqtt_client_enqueue(s_client, topic.c_str(), text, 0, qos, retain ? 1 : 0, true);
    if (id < 0) {
        ESP_LOGW(TAG, "couldn't queue a message (%d), dropped it", id);
    }
    return id;
}

// Moves every raised event into the outbox.
void send_events()
{
    char *text = nullptr;
    while (events_next(0, text)) {
        if (text != nullptr) {
            enqueue(s_events_topic, text, 1);
            cJSON_free(text);
        }
    }
}

void start_temperature_sensor()
{
    temperature_sensor_config_t config = TEMPERATURE_SENSOR_CONFIG_DEFAULT(-10, 80);
    if (temperature_sensor_install(&config, &s_temperature) != ESP_OK) {
        ESP_LOGW(TAG, "no temperature sensor; telemetry goes without it");
        s_temperature = nullptr;
    } else if (temperature_sensor_enable(s_temperature) != ESP_OK) {
        ESP_LOGW(TAG, "the temperature sensor didn't start; telemetry goes without it");
        temperature_sensor_uninstall(s_temperature);
        s_temperature = nullptr;
    }
}

bool can_send(int field)
{
    return field != kTemperature || s_temperature != nullptr;
}

cJSON *online_data()
{
    const DeviceIdentity &device = identity();
    cJSON *data = cJSON_CreateObject();
    cJSON_AddStringToObject(data, "firmware", esp_app_get_description()->version);
    cJSON_AddStringToObject(data, "os", sysmaker::version());
    cJSON_AddStringToObject(data, "hardware", device.hardware_revision.c_str());
    cJSON_AddStringToObject(data, "ip", ip_text().c_str());
    cJSON_AddStringToObject(data, "reset", reset_reason_text());
    cJSON_AddNumberToObject(data, "uptime", uptime_seconds());
    cJSON *bluetooth = cJSON_AddObjectToObject(data, "bluetooth");
    cJSON_AddBoolToObject(bluetooth, "enabled", bluetooth_enabled());
    cJSON_AddNumberToObject(bluetooth, "paired", bluetooth_paired());
    if (sysmaker::app().status != nullptr) {
        sysmaker::app().status(data);
    }
    cJSON *fields = cJSON_AddArrayToObject(data, "telemetry_fields");
    for (int field = 0; field < telemetry_field_count(); field++) {
        if (can_send(field)) {
            cJSON_AddItemToArray(fields, cJSON_CreateString(telemetry_field_name(field)));
        }
    }
    return data;
}

// The device's state on .../state, retained, when connected; after a connect
// on_connected sends it anyway.
void publish_state()
{
    s_state_dirty = false;
    if (s_state != State::Connected) {
        return;
    }
    enqueue(s_state_topic, device_state_json().c_str(), 1, true);
}

// What the running firmware does on .../manifest, retained, for the portal:
// {"firmware":"0.8.0","os":"1.2.0","manifest":{...}}, or "manifest":null when
// the device has none (App::manifest).
void publish_manifest()
{
    cJSON *message = cJSON_CreateObject();
    cJSON_AddStringToObject(message, "firmware", esp_app_get_description()->version);
    cJSON_AddStringToObject(message, "os", sysmaker::version());
    const char *manifest = sysmaker::app().manifest;
    if (manifest != nullptr && manifest[0] != '\0') {
        cJSON_AddRawToObject(message, "manifest", manifest);  // checked when it was built in
    } else {
        cJSON_AddNullToObject(message, "manifest");
    }
    char *text = cJSON_PrintUnformatted(message);
    cJSON_Delete(message);
    if (text != nullptr) {
        enqueue(s_manifest_topic, text, 1, true);
        cJSON_free(text);
    }
}

// After every connect: the manifest, online and the device's state (the
// portal reads the state by the manifest); after the first one in this boot
// also the boot reason, the events kept over the restart, and the crash report.
void on_connected()
{
    static bool first = true;
    publish_manifest();
    event_raise("online", nullptr, online_data());
    send_events();  // older events, then online, then the state
    publish_state();
    if (first) {
        first = false;
        cJSON *data = cJSON_CreateObject();
        cJSON_AddStringToObject(data, "reason", reset_reason_text());
        event_raise(boot_event_type(), nullptr, data);
        events_raise_saved();
    }
    send_events();

    // Once per boot: until the broker acknowledges it, the outbox resends it.
    const std::string crash = crash_report_json();
    if (!crash.empty() && s_crash_msg_id < 0) {
        s_crash_msg_id = enqueue(s_crash_topic, crash.c_str(), 1);
    }
}

void publish_telemetry()
{
    if (s_state != State::Connected) {
        return;
    }
    const uint32_t fields = board_config_get().telemetry_fields;
    const auto wanted = [&](int field) { return (fields & (1u << field)) != 0; };

    cJSON *telemetry = cJSON_CreateObject();
    if (wanted(kUptime)) {
        cJSON_AddNumberToObject(telemetry, "uptime", uptime_seconds());
    }
    wifi_ap_record_t ap = {};
    if (wanted(kRssi) && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        cJSON_AddNumberToObject(telemetry, "rssi", ap.rssi);
    }
    if (wanted(kHeap)) {
        cJSON_AddNumberToObject(telemetry, "heap", heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    }
    if (wanted(kHeapMin)) {
        cJSON_AddNumberToObject(telemetry, "heap_min", heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
    }
    if (wanted(kPsram)) {
        cJSON_AddNumberToObject(telemetry, "psram", heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    }
    float celsius = 0;
    if (wanted(kTemperature) && s_temperature != nullptr && temperature_sensor_get_celsius(s_temperature, &celsius) == ESP_OK) {
        cJSON_AddNumberToObject(telemetry, "temperature", std::round(celsius * 10) / 10);
    }
    if (sysmaker::app().telemetry != nullptr) {
        sysmaker::app().telemetry(telemetry, [](const char *field) {
            const int index = telemetry_field_index(field);
            return index >= 0 && (board_config_get().telemetry_fields & (1u << index)) != 0;
        });
    }
    add_board_time(telemetry);
    char *text = cJSON_PrintUnformatted(telemetry);
    cJSON_Delete(telemetry);
    if (text != nullptr) {
        esp_mqtt_client_publish(s_client, s_telemetry_topic.c_str(), text, 0, 0, 0);
        cJSON_free(text);
    }
}

// A condition checked every minute. It turns bad once it has been past its
// bad threshold for `samples` checks in a row, and good once it has been past
// its (gentler) good threshold as long, so a value hovering near one threshold
// doesn't flap. Until the first change the state is unknown; being good from
// the start isn't news. Only the mqtt_link task touches these.
struct Condition {
    enum class State { Unknown, Good, Bad };

    int samples;
    State state = State::Unknown;
    State pending = State::Unknown;
    int run = 0;

    // The new state when there is news, else Unknown. `bad` and `good` are
    // the value past each threshold; neither means in between.
    State sample(bool bad, bool good)
    {
        const State seen = bad ? State::Bad : good ? State::Good : State::Unknown;
        if (seen == State::Unknown || seen == state) {
            run = 0;
            return State::Unknown;
        }
        run = seen == pending ? run + 1 : 1;
        pending = seen;
        if (run < samples) {
            return State::Unknown;
        }
        const State before = state;
        state = seen;
        run = 0;
        return before == State::Unknown && seen == State::Good ? State::Unknown : seen;
    }
};

constexpr int kWeakWifiDbm = -80;  // weak below this ...
constexpr int kWifiBackDbm = -75;  // ... good again at or above this
constexpr int kLowHeapBytes = 40 * 1024;
constexpr int kHeapBackBytes = 60 * 1024;

Condition s_wifi{3};
Condition s_memory{2};

void report_change(Condition::State change, const char *bad_type, const char *good_type, const char *key, int value,
                   const char *message)
{
    cJSON *data = cJSON_CreateObject();
    cJSON_AddNumberToObject(data, key, value);
    event_raise(change == Condition::State::Bad ? bad_type : good_type, message, data);
}

void check_health()
{
    char message[48];
    wifi_ap_record_t ap = {};
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        const Condition::State change = s_wifi.sample(ap.rssi < kWeakWifiDbm, ap.rssi >= kWifiBackDbm);
        if (change != Condition::State::Unknown) {
            snprintf(message, sizeof message,
                     change == Condition::State::Bad ? "Weak Wi-Fi: %d dBm" : "Wi-Fi signal back to %d dBm", ap.rssi);
            report_change(change, "wifi.weak", "wifi.good", "rssi", ap.rssi, message);
        }
    }

    const int heap = static_cast<int>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    const Condition::State change = s_memory.sample(heap < kLowHeapBytes, heap >= kHeapBackBytes);
    if (change != Condition::State::Unknown) {
        snprintf(message, sizeof message,
                 change == Condition::State::Bad ? "Low memory: %d KB free" : "Memory back to %d KB free", heap / 1024);
        report_change(change, "memory.low", "memory.ok", "heap", heap, message);
    }
}

int64_t telemetry_interval_us()
{
    return board_config_get().telemetry_interval * 1000000LL;
}

// Events into the outbox, the connect messages, telemetry by its timer, the
// minute's checks, and erasing the core dump once the broker has the report.
void link_task(void *)
{
    int64_t next_check = esp_timer_get_time() + kCheckEveryUs;
    int64_t next_telemetry = esp_timer_get_time() + telemetry_interval_us();
    while (true) {
        const int64_t now = esp_timer_get_time();
        const int64_t until = std::min(next_check, next_telemetry);
        const TickType_t wait = until > now ? pdMS_TO_TICKS((until - now + 999) / 1000) : 0;
        // So a crash, even in the first minute, knows the time (the panic handler can't ask).
        crash_report_note_time();
        char *text = nullptr;
        if (events_next(wait, text) && text != nullptr) {
            enqueue(s_events_topic, text, 1);
            cJSON_free(text);
        }
        if (s_connected.exchange(false)) {
            on_connected();
        }
        if (s_state_dirty) {
            publish_state();
        }
        if (s_reschedule.exchange(false)) {
            next_telemetry = esp_timer_get_time() + telemetry_interval_us();
        }
        if (s_crash_acked.exchange(false)) {
            crash_report_erase();
        }

        const int64_t later = esp_timer_get_time();
        if (later >= next_check) {
            check_health();
            crash_report_note_time();
            next_check = later + kCheckEveryUs;
        }
        if (later >= next_telemetry) {
            publish_telemetry();
            next_telemetry += telemetry_interval_us();
            if (next_telemetry <= later) {
                next_telemetry = later + telemetry_interval_us();
            }
        }
    }
}

bool publish_debug(const char *json)
{
    return s_state == State::Connected && esp_mqtt_client_publish(s_client, s_debug_topic.c_str(), json, 0, 0, 0) >= 0;
}

[[noreturn]] void finish_restart()
{
    if (s_restart_last_step != nullptr) {
        s_restart_last_step();
    }
    esp_restart();
}

// offline.restart, wait for the broker to have it, clean disconnect, restart.
void restart_task(void *)
{
    send_events();  // what was raised before goes first
    cJSON *data = cJSON_CreateObject();
    cJSON_AddStringToObject(data, "reason", s_restart_reason);
    char *text = event_json("offline.restart", nullptr, data);
    xEventGroupClearBits(s_restart_bits, kRestartAcked | kDisconnected);
    s_restart_msg_id = text != nullptr ? enqueue(s_events_topic, text, 1) : -1;
    cJSON_free(text);
    if (s_restart_msg_id > 0 &&
        (xEventGroupWaitBits(s_restart_bits, kRestartAcked, pdFALSE, pdTRUE, kRestartAckWait) & kRestartAcked) == 0) {
        ESP_LOGW(TAG, "the broker didn't confirm offline.restart; restarting anyway");
    }
    xEventGroupClearBits(s_restart_bits, kDisconnected);
    esp_mqtt_client_disconnect(s_client);
    xEventGroupWaitBits(s_restart_bits, kDisconnected, pdFALSE, pdTRUE, kDisconnectWait);
    finish_restart();
}

// Publishes how an update is going, on .../ota (OtaReporter).
void report_ota(const OtaRequest &request, const char *state, int progress, const std::string &error)
{
    if (std::string_view(state) == "failed") {
        s_failed_update = request.update;
    }
    cJSON *report = cJSON_CreateObject();
    cJSON_AddNumberToObject(report, "update", static_cast<double>(request.update));
    cJSON_AddStringToObject(report, "version", request.version.c_str());
    cJSON_AddStringToObject(report, "state", state);
    cJSON_AddNumberToObject(report, "progress", progress);
    if (!error.empty()) {
        cJSON_AddStringToObject(report, "error", error.c_str());
    }
    // Queued: the outcome must reach the platform even if the download broke
    // the connection too.
    char *text = cJSON_PrintUnformatted(report);
    cJSON_Delete(report);
    if (text != nullptr) {
        enqueue(s_ota_topic, text, 1);
        cJSON_free(text);
    }
}

}  // namespace

// {"update":12,"version":"0.5.1","url":"https://…","size":1196208,"sha256":"…"};
// empty when the platform has nothing for this board.
void mqtt_link_firmware(std::string_view payload)
{
    if (payload.empty()) {
        return;
    }
    cJSON *json = cJSON_ParseWithLength(payload.data(), payload.size());
    const cJSON *update = cJSON_GetObjectItemCaseSensitive(json, "update");
    const cJSON *version = cJSON_GetObjectItemCaseSensitive(json, "version");
    const cJSON *url = cJSON_GetObjectItemCaseSensitive(json, "url");
    const cJSON *size = cJSON_GetObjectItemCaseSensitive(json, "size");
    const cJSON *sha256 = cJSON_GetObjectItemCaseSensitive(json, "sha256");
    if (!cJSON_IsNumber(update) || !cJSON_IsString(version) || !cJSON_IsString(url) || !cJSON_IsNumber(size) ||
        !cJSON_IsString(sha256)) {
        ESP_LOGW(TAG, "firmware command isn't complete");
        cJSON_Delete(json);
        return;
    }
    OtaRequest request;
    request.update = static_cast<int64_t>(update->valuedouble);
    request.version = version->valuestring;
    request.url = url->valuestring;
    request.size = static_cast<size_t>(size->valuedouble);
    request.sha256 = sha256->valuestring;
    cJSON_Delete(json);

    if (request.version == esp_app_get_description()->version) {
        ESP_LOGI(TAG, "already running %s", request.version.c_str());
    } else if (request.update == s_failed_update) {
        ESP_LOGW(TAG, "update %lld failed already; waiting for the platform", static_cast<long long>(request.update));
    } else if (!ota_install(request)) {
        ESP_LOGI(TAG, "an update is already running");
    }
}

void mqtt_link_settings_changed()
{
    s_reschedule = true;
    events_wake();
}

void mqtt_link_state_changed()
{
    s_state_dirty = true;
    events_wake();
}

namespace {

void on_event(void *, esp_event_base_t, int32_t id, void *data)
{
    const auto *event = static_cast<esp_mqtt_event_handle_t>(data);
    switch (static_cast<esp_mqtt_event_id_t>(id)) {
    case MQTT_EVENT_BEFORE_CONNECT:
        // This is the client's task: its log lines never go to .../debug.
        if (s_mqtt_task == nullptr) {
            s_mqtt_task = xTaskGetCurrentTaskHandle();
            debug_log_ignore_task(s_mqtt_task);
        }
        break;
    case MQTT_EVENT_CONNECTED:
        ESP_LOGI(TAG, "connected to the broker");
        s_state = State::Connected;
        s_last_error = 0;
        esp_mqtt_client_subscribe(s_client, (s_command_prefix + "#").c_str(), 1);
        s_connected = true;
        events_wake();
        break;
    case MQTT_EVENT_DISCONNECTED:
        if (!s_restarting) {
            ESP_LOGW(TAG, "disconnected, reconnecting");
        }
        s_state = State::Connecting;
        xEventGroupSetBits(s_restart_bits, kDisconnected);
        break;
    case MQTT_EVENT_PUBLISHED:
        if (event->msg_id == s_crash_msg_id) {
            s_crash_acked = true;
            events_wake();
        }
        if (event->msg_id == s_restart_msg_id) {
            xEventGroupSetBits(s_restart_bits, kRestartAcked);
        }
        break;
    case MQTT_EVENT_DATA: {
        // Commands are small; a message split over several events isn't one of ours.
        if (event->current_data_offset != 0 || event->data_len != event->total_data_len) {
            break;
        }
        const std::string_view topic(event->topic, event->topic_len);
        if (topic.starts_with(s_command_prefix)) {
            command_run(CommandSource::Portal, topic.substr(s_command_prefix.size()),
                        std::string_view(event->data, event->data_len), event->retain);
        }
        break;
    }
    case MQTT_EVENT_ERROR:
        if (event->error_handle->error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT) {
            s_last_error = event->error_handle->esp_tls_last_esp_err;
            ESP_LOGW(TAG, "connection failed: %s (TLS 0x%x)", esp_err_to_name(event->error_handle->esp_tls_last_esp_err),
                     event->error_handle->esp_tls_stack_err);
        } else if (event->error_handle->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
            ESP_LOGW(TAG, "the broker refused the connection (%d)", event->error_handle->connect_return_code);
        }
        break;
    default:
        break;
    }
}

}  // namespace

void mqtt_link_start()
{
    if (s_state != State::NotStarted) {
        return;
    }
    const DeviceIdentity &device = identity();
    if (!device.has_mqtt_credentials()) {
        s_state = State::NoCertificate;
        ESP_LOGW(TAG, "no MQTT certificate on this board (tools/provision.sh), so no MQTT");
        return;
    }

    const std::string base = "sysmaker/" + device.product + "/" + device.device_id + "/";
    s_events_topic = base + "events";
    s_state_topic = base + "state";
    s_manifest_topic = base + "manifest";
    s_telemetry_topic = base + "telemetry";
    s_debug_topic = base + "debug";
    s_crash_topic = base + "crash";
    s_ota_topic = base + "ota";
    s_command_prefix = base + "cmd/";
    s_restart_bits = xEventGroupCreate();
    ota_set_reporter(report_ota);
    start_temperature_sensor();

    esp_mqtt_client_config_t config = {};
    config.broker.address.uri = CONFIG_NET_MQTT_URI;
    config.broker.verification.certificate = kDeviceCaPem;
    config.credentials.client_id = device.device_id.c_str();  // the broker uses the certificate's anyway
    config.credentials.authentication.certificate = device.mqtt_certificate.c_str();
    config.credentials.authentication.key = device.mqtt_key.c_str();
    config.session.keepalive = 30;  // the broker notices a vanished board within ~45 s
    config.session.last_will.topic = s_events_topic.c_str();
    config.session.last_will.msg = kLastWill;
    config.session.last_will.qos = 1;
    config.session.last_will.retain = 0;
    config.network.reconnect_timeout_ms = 10000;
    config.task.stack_size = 6144;
    config.outbox.limit = kOutboxLimit;
    // A command arrives whole or not at all (MQTT_EVENT_DATA): room for one of
    // up to kMaxCommandBytes, with its topic. Larger outgoing messages (the
    // manifest) are sent in parts anyway.
    config.buffer.size = kMaxCommandBytes + 512;

    s_client = esp_mqtt_client_init(&config);
    if (s_client == nullptr || s_restart_bits == nullptr) {
        ESP_LOGE(TAG, "couldn't create the MQTT client");
        return;
    }
    esp_mqtt_client_register_event(s_client, MQTT_EVENT_ANY, on_event, nullptr);
    if (xTaskCreate(link_task, "mqtt_link", 5120, nullptr, 4, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "couldn't start the mqtt_link task");
        return;
    }
    debug_log_set_sink(publish_debug);

    s_state = State::Connecting;
    ESP_LOGI(TAG, "connecting to %s as %s", CONFIG_NET_MQTT_URI, device.device_id.c_str());
    esp_mqtt_client_start(s_client);
}

std::string mqtt_link_state()
{
    const std::string broker = std::string(CONFIG_NET_MQTT_URI).substr(std::string_view(CONFIG_NET_MQTT_URI).find("://") + 3);
    switch (s_state.load()) {
    case State::Connected:
        return "connected to " + broker;
    case State::Connecting:
        return s_last_error != 0 ? std::string("can't reach ") + broker + " (" + esp_err_to_name(s_last_error) + "), retrying"
                                 : "connecting to " + broker;
    case State::NoCertificate:
        return "no certificate on this board (run tools/provision.sh)";
    case State::NotStarted:
    default:
        return "not started";
    }
}

void restart_board(const char *reason, void (*last_step)())
{
    const bool on_mqtt_task = xTaskGetCurrentTaskHandle() == s_mqtt_task.load();
    bool expected = false;
    if (s_restarting.compare_exchange_strong(expected, true)) {
        ESP_LOGI(TAG, "restarting: %s", reason);
        s_restart_reason = reason;
        s_restart_last_step = last_step;
        // Offline there's nobody to tell: restart now.
        if (s_client == nullptr || s_state != State::Connected ||
            xTaskCreate(restart_task, "restart", 4096, nullptr, 6, nullptr) != pdPASS) {
            finish_restart();
        }
    }
    if (on_mqtt_task) {
        return;  // the client's task has to keep running for the goodbye
    }
    while (true) {
        vTaskDelay(portMAX_DELAY);
    }
}
