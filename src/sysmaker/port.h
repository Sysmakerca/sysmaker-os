#pragma once

// The port layer: what a port (ESP-IDF, Arduino-ESP32, the host, later the
// Pico W or Zephyr) gives SysMaker OS's core. Products never use this.
// docs/porting.md walks through writing one.
//
// The core is plain C++17 and calls only these interfaces. A port defines
// sysmaker::port::platform() and fills a Platform; a piece it can't do is
// nullptr (no Bluetooth, no crash reports, no setup network, ...), and the
// core then leaves that feature out.
//
// Threads: the core runs on tasks it asks System::start_task for, and calls
// these from them. Callbacks into the core (the *Events interfaces) may come
// from any task the port uses, unless a comment says otherwise.

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "sysmaker/hw.h"
#include "sysmaker/os.h"

namespace sysmaker::port {

// --- System: clock, restart, tasks, memory, the running firmware -----------------

enum class ResetReason : uint8_t {
    PowerOn,
    ResetPin,
    Software,
    Crash,
    InterruptWatchdog,
    TaskWatchdog,
    Watchdog,
    DeepSleep,
    Brownout,
    Usb,
    Jtag,
    Unknown,
};

struct Firmware {
    std::string version;  // "0.12.0"
    std::string project;  // the build's project name (OTA images must match it)
    std::string date;     // when it was built, for the status page
    std::string time;
};

struct Memory {
    size_t internal_free = 0;  // bytes of internal RAM free now
    size_t internal_min = 0;   // ... the least since boot
    size_t psram_free = 0;     // 0 without PSRAM
};

using TaskId = uintptr_t;

// A one-slot wake-up: notify() from any task, wait() on one.
class Signal {
public:
    virtual ~Signal() = default;
    virtual void notify() = 0;
    // True when notified (the notification is used up), false after `ms`.
    // UINT32_MAX waits forever.
    virtual bool wait(uint32_t ms) = 0;
};

class System {
public:
    virtual ~System() = default;

    virtual const char *name() = 0;  // "esp-idf", "arduino-esp32", "host"
    virtual const char *chip() = 0;  // "esp32s3", "esp32", "esp32c3", "esp32c6", "host"
    // The port's defaults for Options (ESP-IDF: Kconfig). Every field set.
    virtual Options options() = 0;
    // Brings up what the rest needs: storage (NVS), the event loop, ...
    // Called once, first.
    virtual void init() = 0;

    virtual int64_t uptime_us() = 0;
    // Wall clock (gettimeofday), µs since 1970; whatever it is before SNTP.
    virtual int64_t wall_us() = 0;
    [[noreturn]] virtual void restart() = 0;
    virtual ResetReason reset_reason() = 0;
    virtual Firmware firmware() = 0;
    virtual Memory memory() = 0;
    // The chip's own temperature sensor: start it (false: there is none),
    // then read it (°C; nullopt when the read fails).
    virtual bool temperature_start() = 0;
    virtual std::optional<float> temperature() = 0;
    // The running app slot's name, for the status page ("" for none).
    virtual std::string app_slot() = 0;
    // The chip's factory MAC address (what esptool's read-mac prints).
    virtual std::array<uint8_t, 6> chip_mac() = 0;

    virtual bool start_task(const char *name, uint32_t stack_bytes, int priority, void (*run)(void *), void *arg) = 0;
    virtual TaskId current_task() = 0;
    virtual void sleep_ms(uint32_t ms) = 0;
    virtual std::unique_ptr<Signal> make_signal() = 0;
    // Memory for large buffers, PSRAM when there is some; free with release().
    virtual void *alloc_large(size_t size) = 0;
    virtual void release(void *memory) = 0;
    // Whether `data` is in the firmware's read-only data (flash on a chip),
    // which lasts as long as the board runs: the core then keeps a pointer to
    // it instead of a copy in RAM (the device's manifest). False, the default,
    // is always safe.
    virtual bool is_read_only(const void *data)
    {
        (void)data;
        return false;
    }
};

// --- Log ------------------------------------------------------------------------

// The core hears about every log line (its own and the product's, ESP_LOGx on
// ESP-IDF) through LogSink, so it can send them to the portal.
class LogSink {
public:
    virtual ~LogSink() = default;
    // One line, already printed on the serial port. Never blocks; may be
    // called from any task, but never from an interrupt.
    virtual void line(LogLevel level, const char *tag, const char *message) = 0;
};

class Log {
public:
    virtual ~Log() = default;
    // Prints one line the port's way (ESP-IDF: "I (1234) tag: message"),
    // when `tag` prints at `level`; the sink hears of it like any other line.
    virtual void write(LogLevel level, const char *tag, const char *message) = 0;
    // Prints one line on the serial port only (the sink doesn't get it).
    virtual void print(LogLevel level, const char *tag, const char *message) = 0;
    // Where lines go besides the serial port. Lines at or above the capture
    // level reach it; None (the start) sends none, so a port may skip the
    // work.
    virtual void set_sink(LogSink *sink) = 0;
    virtual void set_capture_level(LogLevel level) = 0;
    // The level every tag prints at (debug and verbose lines are only made
    // when it allows them).
    virtual void set_level(LogLevel level) = 0;
    virtual void set_tag_level(const char *tag, LogLevel level) = 0;
    virtual LogLevel tag_level(const char *tag) = 0;
    // Lines logged by this task never reach the sink (the MQTT client's, the
    // debug log's own). Up to four tasks.
    virtual void ignore_task(TaskId task) = 0;
    // The level the port prints at by default (ESP-IDF: CONFIG_LOG_DEFAULT_LEVEL).
    virtual LogLevel default_level() = 0;
};

// --- Storage --------------------------------------------------------------------

struct FactoryData {
    std::string device_id;          // "HNUM-000001-5"
    std::string product;            // "HNUM"
    std::string hardware_revision;  // "rev 1"
    std::string channel;
    std::string mqtt_certificate;   // PEM
    std::string mqtt_key;           // PEM
};

enum class FactoryRead : uint8_t {
    Ok,
    NoPartition,  // no factory partition (an old partition table)
    Blank,        // never provisioned
    Unreadable,   // can't be read
    NoNamespace,  // written, but not by provision.sh
};

// Key-value storage (ESP-IDF: NVS). `space` is up to 15 characters, `key` too.
// Each set commits. Strings longer than `max` read as missing.
class Storage {
public:
    virtual ~Storage() = default;
    virtual bool get_u8(const char *space, const char *key, uint8_t &value) = 0;
    virtual bool get_u16(const char *space, const char *key, uint16_t &value) = 0;
    virtual bool get_u32(const char *space, const char *key, uint32_t &value) = 0;
    virtual bool get_i32(const char *space, const char *key, int32_t &value) = 0;
    virtual bool get_i64(const char *space, const char *key, int64_t &value) = 0;
    virtual bool get_string(const char *space, const char *key, std::string &value, size_t max) = 0;
    virtual bool get_blob(const char *space, const char *key, std::vector<uint8_t> &value) = 0;
    virtual bool set_u8(const char *space, const char *key, uint8_t value) = 0;
    virtual bool set_u16(const char *space, const char *key, uint16_t value) = 0;
    virtual bool set_u32(const char *space, const char *key, uint32_t value) = 0;
    virtual bool set_i32(const char *space, const char *key, int32_t value) = 0;
    virtual bool set_i64(const char *space, const char *key, int64_t value) = 0;
    virtual bool set_string(const char *space, const char *key, std::string_view value) = 0;
    virtual bool set_blob(const char *space, const char *key, const void *data, size_t length) = 0;
    virtual bool erase(const char *space, const char *key) = 0;
    virtual bool erase_all(const char *space) = 0;

    // The factory data (ESP-IDF: the "fctry" NVS partition, namespace
    // "device"). The core checks what it reads.
    virtual FactoryRead read_factory(FactoryData &out) = 0;
    // Writes it all, replacing what is there (serial provisioning).
    virtual bool write_factory(const FactoryData &data) = 0;
};

// --- Wi-Fi ----------------------------------------------------------------------

struct WifiNetwork {
    std::string ssid;
    int rssi = 0;
    bool open = false;
};

// Why the station couldn't join, for the setup page.
enum class WifiFailure : uint8_t { NotFound, PasswordRejected, Other };

class WifiEvents {
public:
    virtual ~WifiEvents() = default;
    virtual void on_station_started() = 0;
    // `reason`: the port's own code; it goes to the portal as is.
    virtual void on_disconnected(int reason) = 0;
    virtual void on_got_ip(uint32_t ip) = 0;  // IPv4, network byte order
    virtual void on_setup_client(bool joined) = 0;
};

class Wifi {
public:
    virtual ~Wifi() = default;
    virtual bool init(const std::string &hostname, WifiEvents *events) = 0;
    // The network the station has saved, "" for none.
    virtual std::string saved_ssid() = 0;
    // Uses this network for this boot only (the factory network); never saved.
    virtual bool use_temporary(const std::string &ssid, const std::string &password) = 0;
    virtual bool start_station() = 0;
    virtual void connect() = 0;
    virtual void disconnect() = 0;
    // The setup network (station on too, for scans), with the board at `ip`
    // and DHCP for phones. `password` "" is an open network.
    virtual bool start_setup_network(const std::string &ssid, const std::string &password, uint32_t ip) = 0;
    // Nearby networks (blocking, about 3 s), as the radio reports them.
    virtual std::vector<WifiNetwork> scan() = 0;
    // Saves the customer's network as the station's; "" when saved, else what
    // went wrong (the port's error name).
    virtual std::string save(const std::string &ssid, const std::string &password) = 0;
    // Forgets the saved network (ESP-IDF: esp_wifi_restore).
    virtual void forget() = 0;
    virtual std::optional<int> rssi() = 0;  // the station's, when connected
    virtual std::string ssid() = 0;         // the network the station is on
    virtual uint32_t ip() = 0;              // the station's, 0 for none
    virtual int setup_clients() = 0;        // phones on the setup network
    virtual WifiFailure failure(int reason) = 0;
    virtual std::array<uint8_t, 6> mac(bool setup_network) = 0;
    virtual void start_sntp(const char *server) = 0;
    // http://<hostname>.local; false when mDNS didn't start.
    virtual bool start_mdns(const std::string &hostname, const std::string &instance) = 0;
    // A UDP server on port 53 that answers each query with `answer` (the
    // captive DNS of the setup network). `answer` returns the reply's length.
    using DnsAnswer = std::function<size_t(const uint8_t *query, size_t length, uint8_t *reply, size_t size)>;
    virtual bool start_dns(DnsAnswer answer) = 0;
};

// --- MQTT -----------------------------------------------------------------------

struct MqttConfig {
    std::string uri;
    // The broker's CA and the board's certificate and key, PEM text ending in
    // a zero. Not copies: they last as long as the board runs (the core passes
    // the Device CA's text and the board's identity), so a port may keep the
    // pointers for every reconnect.
    const char *ca_pem = "";
    const char *certificate_pem = "";
    const char *key_pem = "";
    std::string client_id;
    int keepalive_s = 30;
    std::string will_topic;
    std::string will_payload;
    int will_qos = 1;
    bool will_retain = false;
    int reconnect_ms = 10000;
    uint32_t outbox_limit = 32 * 1024;
    int buffer_size = 4096;
    uint32_t task_stack = 6144;
};

class MqttEvents {
public:
    virtual ~MqttEvents() = default;
    // The client's own task started (its lines never go to the debug log).
    virtual void on_client_task() = 0;
    virtual void on_connected() = 0;
    virtual void on_disconnected() = 0;
    virtual void on_published(int message_id) = 0;
    // A whole message (larger ones that come in parts are dropped by the port).
    virtual void on_message(std::string_view topic, std::string_view payload, bool retained) = 0;
    // A failed connection: `refused` is the broker's return code, or 0 for a
    // transport error, whose name (for the status page) is `error` ("" when
    // the transport had no error code). The port logs transport errors.
    virtual void on_error(const std::string &error, int refused) = 0;
};

class Mqtt {
public:
    virtual ~Mqtt() = default;
    virtual bool start(const MqttConfig &config, MqttEvents *events) = 0;
    // Into the outbox: sent now when connected, else once it is. Returns the
    // message ID (> 0 for QoS 1), or < 0 when it couldn't be queued.
    virtual int enqueue(const std::string &topic, std::string_view payload, int qos, bool retain) = 0;
    // Sent now, or not at all (offline).
    virtual int publish(const std::string &topic, std::string_view payload, int qos, bool retain) = 0;
    virtual void subscribe(const std::string &topic, int qos) = 0;
    virtual void disconnect() = 0;
};

// --- HTTP server ------------------------------------------------------------------

class HttpRequest {
public:
    virtual ~HttpRequest() = default;
    virtual std::string uri() = 0;
    virtual std::string header(const char *name) = 0;  // "" when missing
    virtual std::string query(const char *key) = 0;    // "" when missing
    // The whole body; false when longer than `max` or the read fails.
    virtual bool body(std::string &out, size_t max) = 0;
};

struct HttpResponse {
    std::string status = "200 OK";
    std::string content_type = "text/html; charset=utf-8";
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
};

enum class HttpMethod : uint8_t { Get, Post };
using HttpHandler = std::function<HttpResponse(HttpRequest &request)>;

struct HttpServerConfig {
    uint16_t port = 80;
    int max_sockets = 7;
    int max_handlers = 8;
    bool purge_oldest = true;
    uint32_t stack = 4096;
};

class HttpServer {
public:
    virtual ~HttpServer() = default;
    virtual void handle(HttpMethod method, const char *uri, HttpHandler handler) = 0;
    virtual void not_found(HttpHandler handler) = 0;
    // Runs `work` on the server's task (it handles requests one at a time).
    virtual bool queue_work(std::function<void()> work) = 0;
};

class Http {
public:
    virtual ~Http() = default;
    virtual std::unique_ptr<HttpServer> start_server(const HttpServerConfig &config) = 0;
};

// --- Firmware updates --------------------------------------------------------------

struct OtaResult {
    bool ok = true;
    bool damaged = false;  // the image didn't validate
    std::string error;     // the port's name for what failed
};

// One download into the slot that isn't running.
class OtaDownload {
public:
    virtual ~OtaDownload() = default;
    virtual OtaResult begin(const std::string &url, const std::vector<std::pair<std::string, std::string>> &headers,
                            int timeout_ms) = 0;
    // The image's description: false when it isn't firmware for this chip.
    virtual bool image(std::string &project, std::string &version) = 0;
    virtual int64_t image_size() = 0;  // -1 when the server didn't say
    // Writes the next part: true while there is more to do.
    virtual bool step(OtaResult &result) = 0;
    virtual size_t received() = 0;
    virtual bool complete() = 0;
    // Checks the image and makes it the boot slot.
    virtual OtaResult finish() = 0;
    virtual void abort() = 0;
};

class Ota {
public:
    virtual ~Ota() = default;
    virtual std::unique_ptr<OtaDownload> download() = 0;
    // SHA-256 (lower-case hex) of the first `size` bytes of the slot finish()
    // made the boot slot; "" when it can't be read.
    virtual std::string written_sha256(size_t size) = 0;
    // Boot the running firmware again (the written one didn't match).
    virtual void keep_running() = 0;
    // The running firmware works: no rollback. True when it was waiting to be
    // confirmed (its first boot).
    virtual bool confirm() = 0;
};

// --- Crypto ---------------------------------------------------------------------

class Crypto {
public:
    virtual ~Crypto() = default;
    virtual bool sha256(const void *data, size_t length, std::array<uint8_t, 32> &digest) = 0;
    // ECDSA P-256 over `digest` with the PEM key, DER-encoded. On failure,
    // false and `error` says why.
    virtual bool sign(const std::string &key_pem, const std::array<uint8_t, 32> &digest, std::vector<uint8_t> &der,
                      std::string &error) = 0;
    // A new EC P-256 key (PEM) and a certificate request for it, CN `name` (PEM).
    virtual bool make_key(const std::string &name, std::string &key_pem, std::string &csr_pem, std::string &error) = 0;
    // Whether `certificate_pem` is for `key_pem`'s public key; its CN in `name`.
    virtual bool certificate_matches(const std::string &key_pem, const std::string &certificate_pem, std::string &name,
                                     std::string &error) = 0;
    virtual void random(void *out, size_t length) = 0;
};

// --- Crash reports ------------------------------------------------------------------

struct CrashSummary {
    bool same_build = false;     // the running firmware made it
    std::string elf_sha256;
    std::string task;
    uint32_t pc = 0;
    uint32_t cause = 0;          // Xtensa EXCCAUSE or RISC-V mcause
    std::string cause_text;
    uint32_t vaddr = 0;          // the fault address (EXCVADDR or mtval)
    std::vector<uint32_t> backtrace;
    bool corrupted = false;
    std::string panic_reason;
    std::optional<int64_t> ts;      // UTC seconds when it crashed, when known
    std::optional<int64_t> uptime;  // seconds since boot then, when known
};

class Crash {
public:
    virtual ~Crash() = default;
    // The core dump from before this boot (a damaged one is erased).
    virtual std::optional<CrashSummary> load() = 0;
    virtual bool erase() = 0;
    // UTC minus uptime, in µs, so a crash can say when it happened.
    virtual void note_clock(int64_t offset_us) = 0;
    [[noreturn]] virtual void test_fault() = 0;
};

// --- Bluetooth --------------------------------------------------------------------

enum class BleCharacteristic : uint8_t { Info, State, Command, Setup };

struct BleEncryption {
    bool bonded = false;
    bool bond_found = false;           // the bond record could be read
    bool secure_connections = false;   // LE Secure Connections (not legacy pairing)
    bool new_bond = false;             // this pairing made a new bond (not a phone coming back)
};

// The core's side, called on the Bluetooth host's task only.
class BleEvents {
public:
    virtual ~BleEvents() = default;
    virtual void on_ready() = 0;  // the stack is up: advertising may start
    virtual void on_reset(int reason) = 0;
    virtual void on_advertising_done() = 0;  // advertising stopped by itself
    virtual void on_connect(uint16_t link) = 0;
    virtual void on_disconnect(uint16_t link) = 0;
    virtual void on_encrypted(uint16_t link, int status, const BleEncryption &encryption) = 0;
    // A phone that lost its bond pairs again: true lets it (the old bond goes).
    virtual bool on_repeat_pairing(uint16_t link) = 0;
    virtual void on_subscribe(uint16_t link, BleCharacteristic characteristic, bool on) = 0;
    // 0, or an ATT error.
    virtual int on_read(uint16_t link, BleCharacteristic characteristic, std::string &out) = 0;
    virtual int on_write(uint16_t link, BleCharacteristic characteristic, std::string_view data) = 0;
    virtual void on_timer(int timer) = 0;
};

class Ble {
public:
    virtual ~Ble() = default;
    // The GATT service (README, "Bluetooth"), advertised as `name` once
    // advertise() says so. False when the stack didn't start.
    virtual bool start(const std::string &name, BleEvents *events) = 0;
    // Runs `work` on the host task, from any task.
    virtual void post(std::function<void()> work) = 0;
    virtual void allow_pairing(bool allow) = 0;
    // Stops advertising, then starts again when `on` (quicker when `fast`).
    virtual void advertise(bool on, bool fast) = 0;
    virtual bool secure(uint16_t link) = 0;  // encrypted and bonded
    virtual uint16_t mtu(uint16_t link) = 0;
    virtual void notify(uint16_t link, BleCharacteristic characteristic, std::string_view data) = 0;
    virtual void drop(uint16_t link) = 0;
    virtual void unpair(uint16_t link) = 0;  // forgets the link's phone
    virtual void forget_peer(uint16_t link) = 0;  // deletes its old bond (repeat pairing)
    virtual int forget_all() = 0;  // every bond; returns how many
    virtual int bonds() = 0;
    virtual int max_links() = 0;
    // on_timer(timer) after `ms` on the host task; again replaces it.
    virtual void start_timer(int timer, uint32_t ms) = 0;
    virtual void stop_timer(int timer) = 0;
};

// --- Serial line (provisioning) ------------------------------------------------------

class Serial {
public:
    virtual ~Serial() = default;
    virtual bool start() = 0;
    // One line (without the newline); false after `ms` with none.
    virtual bool read_line(std::string &line, uint32_t ms) = 0;
    virtual void write_line(std::string_view line) = 0;
};

// --- Hardware -----------------------------------------------------------------------
//
// Free functions, not an interface: the linker keeps only the ones a firmware
// uses, so a product without PWM, analog input, I2C or LED strips carries none
// of their drivers. Each port defines all of them (a port without pins returns
// false / -1 and available() false).

namespace hardware {
bool available();
bool gpio_output(int pin, bool level);
bool gpio_input(int pin, hw::Pull pull);
bool gpio_write(int pin, bool level);
bool gpio_read(int pin);
// A PWM channel for `pin`, or -1.
int pwm_begin(int pin, uint32_t frequency_hz, uint8_t resolution_bits);
bool pwm_write(int channel, uint32_t duty);
void pwm_end(int channel);
int adc_read_mv(int pin);
int adc_read_raw(int pin);
int i2c_begin(int bus, int sda, int scl, uint32_t frequency_hz);
bool i2c_probe(int bus, uint8_t address);
bool i2c_transfer(int bus, uint8_t address, const uint8_t *out, size_t out_length, uint8_t *in, size_t in_length);
void i2c_end(int bus);
// A strip on `pin`; show() sends `bytes` (already in the chip's order).
int strip_begin(int pin, size_t bytes);
bool strip_show(int strip, const uint8_t *bytes, size_t length);
void strip_end(int strip);
}  // namespace hardware

// --- The platform -----------------------------------------------------------------

struct Platform {
    System *system = nullptr;    // required
    Log *log = nullptr;          // required
    Storage *storage = nullptr;  // required
    Wifi *wifi = nullptr;        // nullptr: a board on another network (the host's)
    Mqtt *mqtt = nullptr;        // required to reach the portal
    Http *http = nullptr;        // nullptr: no setup page or status page
    Ota *ota = nullptr;          // nullptr: cmd/firmware is reported failed
    Crypto *crypto = nullptr;    // required for claims and provisioning
    Crash *crash = nullptr;      // nullptr: no crash reports
    Ble *ble = nullptr;          // nullptr: no Bluetooth
    Serial *serial = nullptr;    // nullptr: no serial provisioning
};

// The port's platform. Each port defines it.
Platform &platform();

// The SysMaker Device CA (PEM), the only CA trusted for the broker. The core
// has it built in (core/device_ca.cpp, the same text as
// components/sysmaker_os/certs/sysmaker-device-ca.pem; a host test checks).
const char *device_ca_pem();

}  // namespace sysmaker::port
