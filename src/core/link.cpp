// The board's connection to the SysMaker MQTT broker (messaging v2). Topics,
// under sysmaker/<product>/<device ID>/:
//   events     QoS 1: everything the board reports, {"type","ts","message","data"}.
//              "online" on every connect (firmware, os, hardware, ip, reset,
//              uptime, bluetooth {enabled, paired}, the device's state keys,
//              telemetry_fields); "boot.<reason>" on the first connect after
//              each boot; Wi-Fi, IP and memory changes; bluetooth.paired /
//              bluetooth.forgotten; "offline.restart" before a deliberate
//              restart (restart_board). The last will is {"type":"offline"}.
//              Events raised while offline wait in the client's outbox.
//   manifest   QoS 1, retained: what the running firmware does,
//              {"firmware","os","manifest"} (the device's manifest, or null),
//              on every connect, before the online event.
//   state      QoS 1, retained: the device's state (device_info.cpp), right
//              after every online event and whenever the device changes it.
//   telemetry  QoS 0, only from its timer: the configured fields of uptime,
//              rssi, heap, heap_min, psram, temperature and the device's own.
//   debug      QoS 0: log lines, when the portal turns them on (debug_log.cpp).
//   crash      QoS 1: the last crash's summary (crash.cpp), once; the dump is
//              erased when the broker acknowledges it.
//   ota        firmware update progress: downloading, restarting, failed.
// Every cmd/<name> goes to command_run (commands.cpp), the path Bluetooth
// commands take too. The broker only lets this board use its own topics, and
// knows it by the device ID in its certificate.
//
// The MQTT client may hold its lock while it connects, so anything that would
// wait on it (events, telemetry, the minute's checks, the crash report) runs
// on this file's own task, "mqtt_link"; the client's task only runs commands.
#include <algorithm>
#include <cmath>
#include <cstdio>

#include "core/internal.h"
#include "core/json_access.h"

namespace sysmaker::core {

namespace {

constexpr const char *TAG = "mqtt";
constexpr const char *kLastWill = "{\"type\":\"offline\"}";
constexpr int64_t kCheckEveryUs = 60LL * 1000 * 1000;
constexpr uint32_t kOutboxLimit = 32 * 1024;  // queued events while offline; more are dropped
constexpr int kMaxCommandBytes = 3584;        // the largest command payload; the portal sends no larger
constexpr uint32_t kRestartAckWaitMs = 5000;
constexpr uint32_t kDisconnectWaitMs = 2000;

enum class State { NotStarted, NoCertificate, Connecting, Connected };

std::atomic<State> s_state{State::NotStarted};
std::mutex s_error_mutex;
std::string s_last_error;  // the port's name for the last connection error; "" for none
std::string s_events_topic;  // "sysmaker/HNUM/HNUM-000001-5/events"
std::string s_state_topic;
std::string s_manifest_topic;
std::string s_telemetry_topic;
std::string s_debug_topic;
std::string s_crash_topic;
std::string s_ota_topic;
std::string s_command_prefix;
std::atomic<int64_t> s_failed_update{0};  // not tried again in this boot
std::atomic<port::TaskId> s_mqtt_task{0};
bool s_temperature = false;
bool s_started = false;

// For the mqtt_link task, from other tasks (followed by events_wake()).
std::atomic<bool> s_connected{false};    // just connected: send online & co.
std::atomic<bool> s_reschedule{false};   // new settings: restart the telemetry timer
std::atomic<bool> s_state_dirty{false};  // the device's state changed: publish it
std::atomic<bool> s_crash_acked{false};  // the broker has the crash report
std::atomic<int> s_crash_msg_id{-1};

std::atomic<bool> s_restarting{false};
std::atomic<int> s_restart_msg_id{-1};
const char *s_restart_reason = "";
void (*s_restart_last_step)() = nullptr;
std::unique_ptr<port::Signal> s_restart_acked;  // the broker has offline.restart
std::unique_ptr<port::Signal> s_disconnected;

port::Mqtt &mqtt()
{
    return *P().mqtt;
}

double uptime_seconds()
{
    return static_cast<double>(uptime_us() / 1000000);
}

// Why the board last started, for telling crashes and power problems apart.
const char *reset_reason_text()
{
    switch (P().system->reset_reason()) {
    case port::ResetReason::PowerOn: return "power-on";
    case port::ResetReason::ResetPin: return "reset pin";
    case port::ResetReason::Software: return "software";
    case port::ResetReason::Crash: return "crash";
    case port::ResetReason::InterruptWatchdog: return "interrupt watchdog";
    case port::ResetReason::TaskWatchdog: return "task watchdog";
    case port::ResetReason::Watchdog: return "watchdog";
    case port::ResetReason::DeepSleep: return "deep sleep";
    case port::ResetReason::Brownout: return "brownout";
    case port::ResetReason::Usb: return "usb";
    case port::ResetReason::Jtag: return "jtag";
    default: return "unknown";
    }
}

const char *boot_event_type()
{
    switch (P().system->reset_reason()) {
    case port::ResetReason::PowerOn: return "boot.power_on";
    case port::ResetReason::Software: return "boot.software";
    case port::ResetReason::Crash: return "boot.crash";
    case port::ResetReason::InterruptWatchdog:
    case port::ResetReason::TaskWatchdog:
    case port::ResetReason::Watchdog: return "boot.watchdog";
    case port::ResetReason::Brownout: return "boot.brownout";
    default: return "boot.other";
    }
}

// Into the client's outbox: sent now when online, or once the board is back.
int enqueue(const std::string &topic, std::string_view text, int qos, bool retain = false)
{
    const int id = mqtt().enqueue(topic, text, qos, retain);
    if (id < 0) {
        SM_LOGW(TAG, "couldn't queue a message (%d), dropped it", id);
    }
    return id;
}

// Moves every raised event into the outbox.
void send_events()
{
    std::vector<std::string> events;
    events_take(events);
    for (const std::string &text : events) {
        enqueue(s_events_topic, text, 1);
    }
}

void start_temperature_sensor()
{
    s_temperature = P().system->temperature_start();
    if (!s_temperature) {
        SM_LOGW(TAG, "no temperature sensor; telemetry goes without it");
    }
}

bool can_send(int field)
{
    return field != kTemperature || s_temperature;
}

cJSON *online_data()
{
    const DeviceIdentity &device = identity();
    cJSON *data = cJSON_CreateObject();
    cJSON_AddStringToObject(data, "firmware", firmware().version.c_str());
    cJSON_AddStringToObject(data, "os", version());
    cJSON_AddStringToObject(data, "hardware", device.hardware_revision.c_str());
    cJSON_AddStringToObject(data, "ip", net_ip_text().c_str());
    cJSON_AddStringToObject(data, "reset", reset_reason_text());
    cJSON_AddNumberToObject(data, "uptime", uptime_seconds());
    cJSON *bluetooth = cJSON_AddObjectToObject(data, "bluetooth");
    cJSON_AddBoolToObject(bluetooth, "enabled", bluetooth_enabled());
    cJSON_AddNumberToObject(bluetooth, "paired", bluetooth_paired());
    fill_state(data);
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
    enqueue(s_state_topic, device_state_json(), 1, true);
}

// What the running firmware does on .../manifest, retained, for the portal:
// {"firmware":"0.8.0","os":"2.0.0","manifest":{...}}, or "manifest":null when
// the device has none.
void publish_manifest()
{
    cJSON *message = cJSON_CreateObject();
    cJSON_AddStringToObject(message, "firmware", firmware().version.c_str());
    cJSON_AddStringToObject(message, "os", version());
    const char *manifest = registry().manifest;
    if (manifest[0] != '\0') {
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
        s_crash_msg_id = enqueue(s_crash_topic, crash, 1);
    }

    for (const auto &handler : registry().connected) {
        handler();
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
    if (wanted(kRssi)) {
        if (const std::optional<int> rssi = net_rssi()) {
            cJSON_AddNumberToObject(telemetry, "rssi", *rssi);
        }
    }
    const port::Memory memory = P().system->memory();
    if (wanted(kHeap)) {
        cJSON_AddNumberToObject(telemetry, "heap", static_cast<double>(memory.internal_free));
    }
    if (wanted(kHeapMin)) {
        cJSON_AddNumberToObject(telemetry, "heap_min", static_cast<double>(memory.internal_min));
    }
    if (wanted(kPsram)) {
        cJSON_AddNumberToObject(telemetry, "psram", static_cast<double>(memory.psram_free));
    }
    if (wanted(kTemperature) && s_temperature) {
        if (const std::optional<float> celsius = P().system->temperature()) {
            cJSON_AddNumberToObject(telemetry, "temperature", std::round(*celsius * 10) / 10);
        }
    }
    const auto &sources = registry().telemetry;
    for (size_t i = 0; i < sources.size() && kOsTelemetryFieldCount + static_cast<int>(i) < kMaxTelemetryFields; i++) {
        if (!sources[i].read || !wanted(kOsTelemetryFieldCount + static_cast<int>(i))) {
            continue;
        }
        Json value = sources[i].read();
        if (value.view().exists() && !value.is_null()) {
            cJSON_AddItemToObject(telemetry, sources[i].name.c_str(), JsonAccess::take(value));
        }
    }
    for (const auto &collect : registry().collectors) {
        Json lent = JsonAccess::borrow(telemetry);
        collect(lent);
    }
    add_board_time(telemetry);
    char *text = cJSON_PrintUnformatted(telemetry);
    cJSON_Delete(telemetry);
    if (text != nullptr) {
        mqtt().publish(s_telemetry_topic, text, 0, false);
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
    if (const std::optional<int> rssi = net_rssi()) {
        const Condition::State change = s_wifi.sample(*rssi < kWeakWifiDbm, *rssi >= kWifiBackDbm);
        if (change != Condition::State::Unknown) {
            snprintf(message, sizeof message,
                     change == Condition::State::Bad ? "Weak Wi-Fi: %d dBm" : "Wi-Fi signal back to %d dBm", *rssi);
            report_change(change, "wifi.weak", "wifi.good", "rssi", *rssi, message);
        }
    }

    const int heap = static_cast<int>(P().system->memory().internal_free);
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
// minute's checks, and erasing the crash report once the broker has it.
void link_task(void *)
{
    int64_t next_check = uptime_us() + kCheckEveryUs;
    int64_t next_telemetry = uptime_us() + telemetry_interval_us();
    std::vector<std::string> events;
    while (true) {
        const int64_t now = uptime_us();
        const int64_t until = std::min(next_check, next_telemetry);
        const uint32_t wait_ms = until > now ? static_cast<uint32_t>((until - now + 999) / 1000) : 0;
        // So a crash, even in the first minute, knows the time (the panic handler can't ask).
        crash_report_note_time();
        events.clear();
        events_wait(wait_ms, events);
        for (const std::string &text : events) {
            enqueue(s_events_topic, text, 1);
        }
        if (s_connected.exchange(false)) {
            on_connected();
        }
        if (s_state_dirty) {
            publish_state();
        }
        if (s_reschedule.exchange(false)) {
            next_telemetry = uptime_us() + telemetry_interval_us();
        }
        if (s_crash_acked.exchange(false)) {
            crash_report_erase();
        }

        const int64_t later = uptime_us();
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
    return s_state == State::Connected && mqtt().publish(s_debug_topic, json, 0, false) >= 0;
}

[[noreturn]] void finish_restart()
{
    if (s_restart_last_step != nullptr) {
        s_restart_last_step();
    }
    restart_now();
}

// offline.restart, wait for the broker to have it, clean disconnect, restart.
void restart_task(void *)
{
    send_events();  // what was raised before goes first
    cJSON *data = cJSON_CreateObject();
    cJSON_AddStringToObject(data, "reason", s_restart_reason);
    const std::string text = event_json("offline.restart", nullptr, data);
    while (s_restart_acked->wait(0)) {
    }
    while (s_disconnected->wait(0)) {
    }
    s_restart_msg_id = !text.empty() ? enqueue(s_events_topic, text, 1) : -1;
    if (s_restart_msg_id > 0 && !s_restart_acked->wait(kRestartAckWaitMs)) {
        SM_LOGW(TAG, "the broker didn't confirm offline.restart; restarting anyway");
    }
    while (s_disconnected->wait(0)) {
    }
    mqtt().disconnect();
    s_disconnected->wait(kDisconnectWaitMs);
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

class Events : public port::MqttEvents {
public:
    void on_client_task() override
    {
        // This is the client's task: its log lines never go to .../debug.
        if (s_mqtt_task == 0) {
            s_mqtt_task = P().system->current_task();
            P().log->ignore_task(s_mqtt_task);
        }
    }

    void on_connected() override
    {
        SM_LOGI(TAG, "connected to the broker");
        s_state = State::Connected;
        {
            std::lock_guard<std::mutex> lock(s_error_mutex);
            s_last_error.clear();
        }
        mqtt().subscribe(s_command_prefix + "#", 1);
        s_connected = true;
        events_wake();
    }

    void on_disconnected() override
    {
        if (!s_restarting) {
            SM_LOGW(TAG, "disconnected, reconnecting");
        }
        s_state = State::Connecting;
        s_disconnected->notify();
    }

    void on_published(int message_id) override
    {
        if (message_id == s_crash_msg_id) {
            s_crash_acked = true;
            events_wake();
        }
        if (message_id == s_restart_msg_id) {
            s_restart_acked->notify();
        }
    }

    void on_message(std::string_view topic, std::string_view payload, bool retained) override
    {
        if (topic.substr(0, s_command_prefix.size()) == s_command_prefix) {
            command_run(Source::Portal, topic.substr(s_command_prefix.size()), payload, retained);
        }
    }

    void on_error(const std::string &error, int refused) override
    {
        if (refused != 0) {
            SM_LOGW(TAG, "the broker refused the connection (%d)", refused);
        } else {
            std::lock_guard<std::mutex> lock(s_error_mutex);
            s_last_error = error;  // "" when the transport had no error code
        }
    }
};

Events s_events;

std::string broker()
{
    const std::string &uri = options().mqtt_uri;
    const size_t scheme = uri.find("://");
    return scheme == std::string::npos ? uri : uri.substr(scheme + 3);
}

}  // namespace

// {"update":12,"version":"0.5.1","url":"https://…","size":1196208,"sha256":"…"};
// empty when the platform has nothing for this board.
void link_firmware(std::string_view payload)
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
        SM_LOGW(TAG, "firmware command isn't complete");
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

    if (request.version == firmware().version) {
        SM_LOGI(TAG, "already running %s", request.version.c_str());
    } else if (request.update == s_failed_update) {
        SM_LOGW(TAG, "update %lld failed already; waiting for the platform", static_cast<long long>(request.update));
    } else if (!ota_install(request)) {
        SM_LOGI(TAG, "an update is already running");
    }
}

void link_settings_changed()
{
    s_reschedule = true;
    events_wake();
}

void link_state_changed()
{
    s_state_dirty = true;
    events_wake();
}

bool link_connected()
{
    return s_state == State::Connected;
}

void link_start()
{
    if (s_started) {
        return;
    }
    s_started = true;
    const DeviceIdentity &device = identity();
    if (P().mqtt == nullptr) {
        SM_LOGW(TAG, "this port has no MQTT, so no portal");
        return;
    }
    if (!device.has_mqtt_credentials()) {
        s_state = State::NoCertificate;
        SM_LOGW(TAG, "no MQTT certificate on this board (tools/provision.sh), so no MQTT");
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
    s_restart_acked = P().system->make_signal();
    s_disconnected = P().system->make_signal();
    ota_set_reporter(report_ota);
    start_temperature_sensor();

    port::MqttConfig config;
    config.uri = options().mqtt_uri;
    // Pointers, not copies: the identity is loaded once, before this, and
    // kept until the board restarts.
    config.ca_pem = port::device_ca_pem();
    config.client_id = device.device_id;  // the broker uses the certificate's anyway
    config.certificate_pem = device.mqtt_certificate.c_str();
    config.key_pem = device.mqtt_key.c_str();
    config.keepalive_s = 30;  // the broker notices a vanished board within ~45 s
    config.will_topic = s_events_topic;
    config.will_payload = kLastWill;
    config.will_qos = 1;
    config.will_retain = false;
    config.reconnect_ms = 10000;
    config.task_stack = 6144;
    config.outbox_limit = kOutboxLimit;
    // A command arrives whole or not at all: room for one of up to
    // kMaxCommandBytes, with its topic. Larger outgoing messages (the
    // manifest) are sent in parts anyway.
    config.buffer_size = kMaxCommandBytes + 512;

    if (s_restart_acked == nullptr || s_disconnected == nullptr) {
        SM_LOGE(TAG, "couldn't create the MQTT client");
        return;
    }
    if (!P().system->start_task("mqtt_link", 5120, 4, link_task, nullptr)) {
        SM_LOGE(TAG, "couldn't start the mqtt_link task");
        return;
    }
    debug_log_set_sink(publish_debug);

    s_state = State::Connecting;
    SM_LOGI(TAG, "connecting to %s as %s", options().mqtt_uri.c_str(), device.device_id.c_str());
    if (!mqtt().start(config, &s_events)) {
        SM_LOGE(TAG, "couldn't create the MQTT client");
    }
}

std::string link_state()
{
    switch (s_state.load()) {
    case State::Connected:
        return "connected to " + broker();
    case State::Connecting: {
        std::lock_guard<std::mutex> lock(s_error_mutex);
        return !s_last_error.empty() ? "can't reach " + broker() + " (" + s_last_error + "), retrying"
                                     : "connecting to " + broker();
    }
    case State::NoCertificate:
        return "no certificate on this board (run tools/provision.sh)";
    case State::NotStarted:
    default:
        return "not started";
    }
}

void restart_board(const char *reason, void (*last_step)())
{
    const bool on_mqtt_task = s_mqtt_task != 0 && P().system->current_task() == s_mqtt_task.load();
    bool expected = false;
    if (s_restarting.compare_exchange_strong(expected, true)) {
        SM_LOGI(TAG, "restarting: %s", reason);
        s_restart_reason = reason;
        s_restart_last_step = last_step;
        // Offline there's nobody to tell: restart now.
        if (s_state != State::Connected || !P().system->start_task("restart", 4096, 6, restart_task, nullptr)) {
            finish_restart();
        }
    }
    if (on_mqtt_task) {
        return;  // the client's task has to keep running for the goodbye
    }
    while (true) {
        P().system->sleep_ms(UINT32_MAX);
    }
}

}  // namespace sysmaker::core
