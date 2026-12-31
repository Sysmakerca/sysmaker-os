#pragma once

// Inside SysMaker OS's core: what its parts give each other. Nothing here is
// for products (they use sysmaker/os.h), and nothing here depends on a port's
// SDK: the core reaches the board only through sysmaker::port (port.h).
//
// The parts, and what each does (one .cpp each):
//   runtime      start(), the product's handlers, options, logging, the clock
//   timers       the OS's timer task and the app task's timers
//   events       the event queue, and events kept over a restart
//   debug_log    log lines to the portal's debug log
//   identity     the factory data: device ID, certificate; the factory network
//   board_config what the portal set (cmd/config)
//   commands     every command's one path
//   claim        signing a claim nonce
//   crash        crash reports
//   device_info  the board's info and the device's state, as JSON
//   link         the MQTT broker: topics, online, telemetry, health, restarts
//   net          Wi-Fi, setup mode, the BOOT button
//   portal       the setup page and its JSON API (also over Bluetooth)
//   web          the status page, and the pages' shared parts
//   dns          the setup network's captive DNS answers
//   ota          firmware updates
//   bluetooth    paired phones (GATT service, pairing window, setup)
//   provision    serial provisioning
//   settings, hw the product's Settings and hardware layer

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/json_lib.h"
#include "sysmaker/os.h"
#include "sysmaker/port.h"

namespace sysmaker::core {

// --- Runtime ------------------------------------------------------------------------

port::Platform &P();
// Restarts the board now (the port's restart never returns).
[[noreturn]] inline void restart_now()
{
    P().system->restart();
    __builtin_unreachable();
}

// The options in force: the device's, else the port's.
const Options &options();

// Logs one line through the port (the debug log hears of it too).
void logf(LogLevel level, const char *tag, const char *format, ...) __attribute__((format(printf, 3, 4)));

#define SM_LOGE(tag, ...) ::sysmaker::core::logf(::sysmaker::LogLevel::Error, tag, __VA_ARGS__)
#define SM_LOGW(tag, ...) ::sysmaker::core::logf(::sysmaker::LogLevel::Warn, tag, __VA_ARGS__)
#define SM_LOGI(tag, ...) ::sysmaker::core::logf(::sysmaker::LogLevel::Info, tag, __VA_ARGS__)
#define SM_LOGD(tag, ...) ::sysmaker::core::logf(::sysmaker::LogLevel::Debug, tag, __VA_ARGS__)

int64_t uptime_us();
// UTC seconds once SNTP has set the clock (2026 or later), else 0.
int64_t board_time();
// Adds "ts" (board_time) to a JSON object, when the clock is set.
void add_board_time(cJSON *json);
// Prints and deletes `json`; "{}" when it can't.
std::string print(cJSON *json);
// "192.168.1.20" (IPv4, network byte order).
std::string ip_text(uint32_t ip);
std::string mac_text(const std::array<uint8_t, 6> &mac);
// The running firmware's version and project (port::System::firmware()).
const port::Firmware &firmware();

// The product's hooks, as registered before start().
struct TelemetrySource {
    std::string name;
    std::function<Json()> read;  // empty: filled in by a collector
};

struct Registry {
    std::string name = "SysMaker device";
    // Minified JSON, or "": the device's own text when it is in flash
    // (System::is_read_only), else manifest_copy's.
    const char *manifest = "";
    std::string manifest_copy;
    std::function<void()> start;
    std::function<void(std::vector<PageRow> &)> page;
    std::vector<std::pair<std::string, CommandHandler>> commands;
    CommandHandler other_commands;
    std::function<void()> identify;
    std::vector<std::function<void()>> connected;
    std::vector<std::function<void(Json &)>> reporters;
    std::vector<TelemetrySource> telemetry;
    std::vector<std::function<void(Json &)>> collectors;
};
Registry &registry();
// The state keys the product set (state::set), under their own lock.
void copy_state_keys(cJSON *target);

// --- Timers ---------------------------------------------------------------------------

// Timers on a task of their own, one at a time.
class TimerService {
public:
    TimerService(const char *name, uint32_t stack, int priority);
    uint32_t add(uint32_t delay_ms, uint32_t period_ms, std::function<void()> run);
    void cancel(uint32_t id);
    // Whether this is the service's own task.
    bool on_task() const;

private:
    struct Entry {
        uint32_t id;
        int64_t due_us;
        uint32_t period_ms;
        std::function<void()> run;
    };
    static void task(void *self);
    void loop();
    bool ensure_started();

    const char *name_;
    uint32_t stack_;
    int priority_;
    std::mutex mutex_;
    std::unique_ptr<port::Signal> wake_;
    std::vector<Entry> entries_;
    uint32_t next_id_ = 1;
    uint32_t running_id_ = 0;
    bool cancel_running_ = false;
    bool started_ = false;
    std::atomic<port::TaskId> task_id_{0};
};

// The OS's own timers ("sysmaker" task).
TimerService &os_timers();
// The product's (timer::every, timer::after, buttons): the app task.
TimerService &app_timers();

// --- Identity -------------------------------------------------------------------------

struct DeviceIdentity {
    std::string device_id;          // "HNUM-000001-5", empty when not provisioned
    std::string product;            // "HNUM"
    std::string hardware_revision;  // "rev 1"
    std::string channel;            // as provisioned; the platform decides the channel now
    std::string mqtt_certificate;   // PEM, from the SysMaker Device CA
    std::string mqtt_key;

    bool provisioned() const { return !device_id.empty(); }
    bool has_mqtt_credentials() const { return provisioned() && !mqtt_certificate.empty() && !mqtt_key.empty(); }
};

// Reads the factory data. Once, before anything uses identity().
void identity_load();
const DeviceIdentity &identity();
// Same check digit as the platform's DeviceId: letters become 10 to 35, then
// Luhn mod 10 over the digits.
int check_digit(std::string_view characters);
// CODE-NNNNNN-C for `product`.
bool device_id_valid(std::string_view id, std::string_view product);
bool is_pem(const std::string &text, const char *label);

// The factory network (tools/provision.sh --wifi), main storage "factory_wifi".
bool factory_wifi_get(std::string &ssid, std::string &password);
void factory_wifi_erase();

// --- Board config ---------------------------------------------------------------------

// The OS's telemetry fields, a bit each, then the device's own.
enum TelemetryField : int { kUptime, kRssi, kHeap, kHeapMin, kPsram, kTemperature, kOsTelemetryFieldCount };
constexpr int kMaxTelemetryFields = 32;

int telemetry_field_count();
uint32_t all_telemetry_fields();
const char *telemetry_field_name(int field);
int telemetry_field_index(const char *name);
bool telemetry_field_wanted(const char *name);

struct BoardConfig {
    int telemetry_interval = 60;  // seconds, 10-3600 (options().telemetry_seconds by default)
    uint32_t telemetry_fields = 0xFFFFFFFF;
    LogLevel debug_level = LogLevel::None;
    bool bluetooth_enabled = true;
};

void board_config_load();
BoardConfig board_config_get();
// A cmd/config payload; false (nothing changes) when it isn't JSON.
bool board_config_apply(std::string_view payload);

// --- Events ----------------------------------------------------------------------------

void events_init();
// `data` (may be null) is taken over.
void event_raise(const char *type, const char *message = nullptr, cJSON *data = nullptr);
void event_raise_after_restart(const char *type, const char *message = nullptr, cJSON *data = nullptr);
void events_raise_saved();
std::string event_json(const char *type, const char *message, cJSON *data);
// Waits up to `wait_ms` for an event or a wake-up; the events go into `out`.
void events_wait(uint32_t wait_ms, std::vector<std::string> &out);
// Takes what is queued now.
void events_take(std::vector<std::string> &out);
void events_wake();

// --- Debug log ---------------------------------------------------------------------------

using DebugSink = bool (*)(const char *json);
void debug_log_start();
void debug_log_set_level(LogLevel level);
void debug_log_set_sink(DebugSink sink);
void debug_report(LogLevel level, const char *tag, const char *message, std::optional<double> value);
const char *debug_level_name(LogLevel level);

// --- Crash reports --------------------------------------------------------------------------

void crash_report_load();
std::string crash_report_json();
void crash_report_erase();
void crash_report_note_time();
[[noreturn]] void crash_report_test_fault();

// --- Commands ----------------------------------------------------------------------------

enum class CommandResult {
    Done,
    NotAllowed,  // a portal-only command from elsewhere
    Unknown,     // nobody knows it
};
CommandResult command_run(Source source, std::string_view name, std::string_view payload, bool retained);

// --- Claims ------------------------------------------------------------------------------

bool claim_nonce_valid(std::string_view nonce);
std::string claim_signature(std::string_view nonce);
std::string base64_encode(const uint8_t *data, size_t length);

// --- Device info ---------------------------------------------------------------------------

std::string device_info_json();
std::string device_state_json();
// The device's state keys (state::set, then the on_report hooks) into `target`.
void fill_state(cJSON *target);

// --- MQTT link ---------------------------------------------------------------------------

void link_start();
std::string link_state();
void link_firmware(std::string_view payload);
void link_settings_changed();
void link_state_changed();
bool link_connected();
// Every deliberate restart (see restart()). `last_step` runs right before it.
void restart_board(const char *reason, void (*last_step)() = nullptr);

// --- Network ------------------------------------------------------------------------------

void net_start();
std::string setup_network_name();
bool net_wifi_saved();
std::string net_ip_text();     // the station's address
std::string net_network_text();  // "Home (-61 dBm)" (HTML-escaped), or "not connected"
std::optional<int> net_rssi();

// --- Setup portal and pages ------------------------------------------------------------------

void portal_start(const std::string &failure);
constexpr size_t kSetupAnswerMax = 512;
// Runs a setup request (README, "Setting up over Bluetooth") on the portal's
// task, then `done` there with the answer. False when not in setup mode.
bool portal_setup_request(std::string request, std::function<void(std::string answer)> done);

void web_start();
std::string html_escape(std::string_view text);
std::string form_value(std::string_view body, std::string_view key);
port::HttpResponse page_response(std::string_view title, std::string_view body_html, int refresh_seconds = 0);
port::HttpResponse redirect_response(const std::string &location);
port::HttpResponse json_response(const char *status, std::string_view json);
port::HttpResponse json_response(const char *status, cJSON *json);  // takes `json` over
port::HttpResponse json_error(const char *status, const char *message);

// The captive DNS: the reply to `query` (every A lookup answered with `ip`),
// or 0 for none. Logs each lookup.
size_t captive_dns_answer(uint32_t ip, const uint8_t *query, size_t length, uint8_t *reply, size_t size);

// --- Firmware updates ---------------------------------------------------------------------------

struct OtaRequest {
    int64_t update = 0;
    std::string version;
    std::string url;
    size_t size = 0;
    std::string sha256;
};
using OtaReporter = void (*)(const OtaRequest &request, const char *state, int progress, const std::string &error);
void ota_set_reporter(OtaReporter reporter);
bool ota_install(const OtaRequest &request);
bool ota_running();
std::string ota_status();

// --- Bluetooth --------------------------------------------------------------------------------

void bluetooth_start();
void bluetooth_settings_changed();
void bluetooth_open_pairing();
void bluetooth_setup_mode(bool wifi_saved);
int bluetooth_connections();
void bluetooth_forget();
void bluetooth_state_changed();
bool bluetooth_enabled();
int bluetooth_paired();

// --- Serial provisioning --------------------------------------------------------------------------

// On a board without its credentials and with a serial line: a task that
// answers a provisioning tool (provision.cpp), and restarts the board once
// it is provisioned.
void provision_listen();
// The protocol itself, one request line at a time (for the host port's tests).
std::string provision_answer(const std::string &line);

// --- Hardware ---------------------------------------------------------------------------------

// Buttons register with the app task (hw.cpp).
void buttons_poll();

}  // namespace sysmaker::core
