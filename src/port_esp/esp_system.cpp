// ESP-IDF port: the system (clock, restart, tasks, memory, the running
// firmware) and the log (esp_log, with a hook that hands every line to the
// core's debug log).
#include "port_esp/esp_port.h"

#if defined(ESP_PLATFORM)

#include <atomic>
#include <cinttypes>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <sys/time.h>

#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_memory_utils.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "sdkconfig.h"
#include "soc/soc_caps.h"
#if SOC_TEMP_SENSOR_SUPPORTED
#include "driver/temperature_sensor.h"
#endif

// The OS's Kconfig options (components/sysmaker_os/Kconfig). Arduino builds
// have no Kconfig of their own: these are its defaults.
#ifndef CONFIG_NET_HOSTNAME
#define CONFIG_NET_HOSTNAME "sysmaker-device"
#endif
#ifndef CONFIG_NET_AP_SSID_PREFIX
#define CONFIG_NET_AP_SSID_PREFIX "SysMaker"
#endif
#ifndef CONFIG_NET_AP_PASSWORD
#define CONFIG_NET_AP_PASSWORD "sysmaker"
#endif
#ifndef CONFIG_NET_SETUP_TIMEOUT_MIN
#define CONFIG_NET_SETUP_TIMEOUT_MIN 5
#endif
#ifndef CONFIG_NET_RESET_GPIO
#define CONFIG_NET_RESET_GPIO 0
#endif
#ifndef CONFIG_NET_MQTT_URI
#define CONFIG_NET_MQTT_URI "mqtts://mqtt.sysmakerca.com:8883"
#endif
#ifndef CONFIG_NET_TELEMETRY_SECONDS
#define CONFIG_NET_TELEMETRY_SECONDS 60
#endif

namespace sysmaker::esp {

namespace {

TickType_t ticks(uint32_t ms)
{
    if (ms == UINT32_MAX) {
        return portMAX_DELAY;
    }
    const uint64_t count = (static_cast<uint64_t>(ms) * configTICK_RATE_HZ + 999) / 1000;
    return count >= portMAX_DELAY ? portMAX_DELAY - 1 : static_cast<TickType_t>(count);
}

class EspSignal : public port::Signal {
public:
    EspSignal() : semaphore_(xSemaphoreCreateBinary()) {}
    ~EspSignal() override
    {
        if (semaphore_ != nullptr) {
            vSemaphoreDelete(semaphore_);
        }
    }
    bool ok() const { return semaphore_ != nullptr; }
    void notify() override { xSemaphoreGive(semaphore_); }
    bool wait(uint32_t ms) override { return xSemaphoreTake(semaphore_, ticks(ms)) == pdTRUE; }

private:
    SemaphoreHandle_t semaphore_;
};

struct TaskStart {
    void (*run)(void *);
    void *arg;
};

void task_trampoline(void *start_arg)
{
    TaskStart start = *static_cast<TaskStart *>(start_arg);
    delete static_cast<TaskStart *>(start_arg);
    start.run(start.arg);
    vTaskDelete(nullptr);
}

class EspSystem : public port::System {
public:
    const char *name() override
    {
#if SYSMAKER_ARDUINO
        return "arduino-esp32";
#else
        return "esp-idf";
#endif
    }

    const char *chip() override { return CONFIG_IDF_TARGET; }

    Options options() override
    {
        Options options;
        options.hostname = CONFIG_NET_HOSTNAME;
        options.setup_network_prefix = CONFIG_NET_AP_SSID_PREFIX;
        options.setup_network_password = CONFIG_NET_AP_PASSWORD;
        options.setup_timeout_minutes = CONFIG_NET_SETUP_TIMEOUT_MIN;
        options.reset_button_gpio = CONFIG_NET_RESET_GPIO;
        options.mqtt_uri = CONFIG_NET_MQTT_URI;
        options.telemetry_seconds = CONFIG_NET_TELEMETRY_SECONDS;
        return options;
    }

    void init() override
    {
        // NVS holds the saved Wi-Fi network, the settings the portal sent and
        // the paired phones.
        esp_err_t err = nvs_flash_init();
        if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
            ESP_ERROR_CHECK(nvs_flash_erase());
            err = nvs_flash_init();
        }
        ESP_ERROR_CHECK(err);
    }

    int64_t uptime_us() override { return esp_timer_get_time(); }

    int64_t wall_us() override
    {
        timeval now = {};
        gettimeofday(&now, nullptr);
        return static_cast<int64_t>(now.tv_sec) * 1000000 + now.tv_usec;
    }

    [[noreturn]] void restart() override
    {
        esp_restart();
    }

    port::ResetReason reset_reason() override
    {
        switch (esp_reset_reason()) {
        case ESP_RST_POWERON: return port::ResetReason::PowerOn;
        case ESP_RST_EXT: return port::ResetReason::ResetPin;
        case ESP_RST_SW: return port::ResetReason::Software;
        case ESP_RST_PANIC: return port::ResetReason::Crash;
        case ESP_RST_INT_WDT: return port::ResetReason::InterruptWatchdog;
        case ESP_RST_TASK_WDT: return port::ResetReason::TaskWatchdog;
        case ESP_RST_WDT: return port::ResetReason::Watchdog;
        case ESP_RST_DEEPSLEEP: return port::ResetReason::DeepSleep;
        case ESP_RST_BROWNOUT: return port::ResetReason::Brownout;
        case ESP_RST_USB: return port::ResetReason::Usb;
        case ESP_RST_JTAG: return port::ResetReason::Jtag;
        default: return port::ResetReason::Unknown;
        }
    }

    port::Firmware firmware() override
    {
        const esp_app_desc_t *app = esp_app_get_description();
        port::Firmware firmware;
        firmware.version = std::string(app->version, strnlen(app->version, sizeof app->version));
        firmware.project = std::string(app->project_name, strnlen(app->project_name, sizeof app->project_name));
        firmware.date = std::string(app->date, strnlen(app->date, sizeof app->date));
        firmware.time = std::string(app->time, strnlen(app->time, sizeof app->time));
        return firmware;
    }

    port::Memory memory() override
    {
        port::Memory memory;
        memory.internal_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        memory.internal_min = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
        memory.psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
        return memory;
    }

    bool temperature_start() override
    {
#if SOC_TEMP_SENSOR_SUPPORTED
        temperature_sensor_config_t config = TEMPERATURE_SENSOR_CONFIG_DEFAULT(-10, 80);
        if (temperature_sensor_install(&config, &temperature_) != ESP_OK) {
            temperature_ = nullptr;
            return false;
        }
        if (temperature_sensor_enable(temperature_) != ESP_OK) {
            temperature_sensor_uninstall(temperature_);
            temperature_ = nullptr;
            return false;
        }
        return true;
#else
        return false;
#endif
    }

    std::optional<float> temperature() override
    {
#if SOC_TEMP_SENSOR_SUPPORTED
        float celsius = 0;
        if (temperature_ != nullptr && temperature_sensor_get_celsius(temperature_, &celsius) == ESP_OK) {
            return celsius;
        }
#endif
        return std::nullopt;
    }

    std::string app_slot() override
    {
        const esp_partition_t *slot = esp_ota_get_running_partition();
        return slot != nullptr ? slot->label : "";
    }

    std::array<uint8_t, 6> chip_mac() override
    {
        std::array<uint8_t, 6> mac{};
        esp_efuse_mac_get_default(mac.data());
        return mac;
    }

    bool start_task(const char *name, uint32_t stack_bytes, int priority, void (*run)(void *), void *arg) override
    {
        auto *start = new TaskStart{run, arg};
        if (xTaskCreate(task_trampoline, name, stack_bytes, start, static_cast<UBaseType_t>(priority), nullptr) != pdPASS) {
            delete start;
            return false;
        }
        return true;
    }

    port::TaskId current_task() override
    {
        return reinterpret_cast<port::TaskId>(xTaskGetCurrentTaskHandle());
    }

    void sleep_ms(uint32_t ms) override { vTaskDelay(ms == 0 ? 1 : ticks(ms)); }

    std::unique_ptr<port::Signal> make_signal() override
    {
        auto signal = std::make_unique<EspSignal>();
        if (!signal->ok()) {
            return nullptr;
        }
        return signal;
    }

    void *alloc_large(size_t size) override
    {
        void *memory = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        return memory != nullptr ? memory : heap_caps_malloc(size, MALLOC_CAP_8BIT);
    }

    void release(void *memory) override { heap_caps_free(memory); }

    // The firmware's constants (the manifest the build embeds) are in flash.
    bool is_read_only(const void *data) override { return esp_ptr_in_drom(data); }

private:
#if SOC_TEMP_SENSOR_SUPPORTED
    temperature_sensor_handle_t temperature_ = nullptr;
#endif
};

// --- Log ------------------------------------------------------------------------

constexpr size_t kMaxTag = 31;
constexpr size_t kIgnoredTasks = 4;

vprintf_like_t s_serial = nullptr;  // what printed the log before: the serial port
std::atomic<port::LogSink *> s_sink{nullptr};
std::atomic<int> s_capture{0};  // LogLevel
std::atomic<port::TaskId> s_ignored[kIgnoredTasks];
std::atomic<bool> s_hooked{false};

LogLevel level_of(char letter)
{
    switch (letter) {
    case 'E': return LogLevel::Error;
    case 'W': return LogLevel::Warn;
    case 'I': return LogLevel::Info;
    case 'D': return LogLevel::Debug;
    case 'V': return LogLevel::Verbose;
    default: return LogLevel::None;
    }
}

// Skips a colour code ("\033[0;33m").
const char *skip_colour(const char *text)
{
    if (*text != '\033') {
        return text;
    }
    const char *end = strchr(text, 'm');
    return end != nullptr ? end + 1 : text;
}

bool ignored(port::TaskId task)
{
    for (const auto &slot : s_ignored) {
        if (slot.load(std::memory_order_relaxed) == task) {
            return true;
        }
    }
    return false;
}

void capture(const char *format, va_list args)
{
    const int max_level = s_capture.load(std::memory_order_relaxed);
    port::LogSink *sink = s_sink.load(std::memory_order_relaxed);
    if (max_level == 0 || sink == nullptr) {
        return;
    }
    if (ignored(reinterpret_cast<port::TaskId>(xTaskGetCurrentTaskHandle()))) {
        return;
    }
    // ESP_LOGx formats start with the level letter, so most lines below the
    // level are skipped before they are formatted.
    const LogLevel format_level = level_of(*skip_colour(format));
    if (static_cast<int>(format_level) > max_level) {
        return;
    }
    char text[256];
    vsnprintf(text, sizeof text, format, args);
    LogLevel level = LogLevel::None;
    char *tag = nullptr;
    char *message = nullptr;
    if (!parse_log_line(text, level, tag, message) || static_cast<int>(level) > max_level) {
        return;
    }
    sink->line(level, tag, message);
}

int hook(const char *format, va_list args)
{
    va_list copy;
    va_copy(copy, args);
    const int written = (s_serial != nullptr ? s_serial : &vprintf)(format, args);
    capture(format, copy);
    va_end(copy);
    return written;
}

void serial(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    (s_serial != nullptr ? s_serial : &vprintf)(format, args);
    va_end(args);
}

class EspLog : public port::Log {
public:
    void write(LogLevel level, const char *tag, const char *message) override
    {
#if SYSMAKER_ARDUINO
        // Arduino's ESP_LOGx are its own (log_x); esp_log_write still goes
        // through the hook.
        if (level == LogLevel::None || level > tag_level(tag)) {
            return;
        }
        static constexpr char kLetters[] = "?EWIDV";
        esp_log_write(static_cast<esp_log_level_t>(level), tag, "%c (%" PRIu32 ") %s: %s\n",
                      kLetters[static_cast<int>(level)], esp_log_timestamp(), tag, message);
#else
        switch (level) {
        case LogLevel::Error: ESP_LOGE(tag, "%s", message); break;
        case LogLevel::Warn: ESP_LOGW(tag, "%s", message); break;
        case LogLevel::Info: ESP_LOGI(tag, "%s", message); break;
        case LogLevel::Debug: ESP_LOGD(tag, "%s", message); break;
        case LogLevel::Verbose: ESP_LOGV(tag, "%s", message); break;
        default: break;
        }
#endif
    }

    void print(LogLevel level, const char *tag, const char *message) override
    {
        static constexpr char kLetters[] = "?EWIDV";
        const int index = static_cast<int>(level) <= 5 ? static_cast<int>(level) : 0;
        serial("%c (%" PRIu32 ") %s: %s\n", kLetters[index], esp_log_timestamp(), tag, message);
    }

    void set_sink(port::LogSink *sink) override
    {
        s_sink = sink;
        if (!s_hooked.exchange(true)) {
            s_serial = esp_log_set_vprintf(&hook);
        }
    }

    void set_capture_level(LogLevel level) override { s_capture = static_cast<int>(level); }

    void set_level(LogLevel level) override { esp_log_level_set("*", static_cast<esp_log_level_t>(level)); }

    void set_tag_level(const char *tag, LogLevel level) override
    {
        esp_log_level_set(tag, static_cast<esp_log_level_t>(level));
    }

    LogLevel tag_level(const char *tag) override
    {
        return static_cast<LogLevel>(esp_log_level_get(tag));
    }

    void ignore_task(port::TaskId task) override
    {
        for (auto &slot : s_ignored) {
            port::TaskId empty = 0;
            if (slot.load() == task || slot.compare_exchange_strong(empty, task)) {
                return;
            }
        }
    }

    LogLevel default_level() override { return static_cast<LogLevel>(CONFIG_LOG_DEFAULT_LEVEL); }
};

}  // namespace

// "W (1234) mqtt: message\n" (with colour codes or a clock time in the
// brackets too): finds the level, and cuts the text into tag and message.
bool parse_log_line(char *text, LogLevel &level, char *&tag, char *&message)
{
    char *start = const_cast<char *>(skip_colour(text));
    level = level_of(start[0]);
    if (level == LogLevel::None || start[1] != ' ' || start[2] != '(') {
        return false;
    }
    char *close = strstr(start + 3, ") ");
    if (close == nullptr) {
        return false;
    }
    tag = close + 2;
    char *colon = strchr(tag, ':');
    if (colon == nullptr || colon == tag || static_cast<size_t>(colon - tag) > kMaxTag) {
        return false;
    }
    *colon = '\0';
    message = colon + 1;
    if (*message == ' ') {
        message++;
    }
    char *end = message + strlen(message);
    while (end > message && (end[-1] == '\n' || end[-1] == '\r')) {
        end--;
    }
    if (end - message >= 4 && memcmp(end - 4, "\033[0m", 4) == 0) {
        end -= 4;
    }
    *end = '\0';
    return true;
}

port::System *system()
{
    static EspSystem system;
    return &system;
}

port::Log *log()
{
    static EspLog log;
    return &log;
}

}  // namespace sysmaker::esp

#endif  // ESP_PLATFORM
