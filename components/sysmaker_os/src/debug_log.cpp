// The debug log (debug_log.h): a hook on esp_log copies lines at or above the
// portal's level into a queue, and a task of its own sends them on .../debug.
// The hook never blocks and never allocates: a line that doesn't fit in the
// queue is counted, and reported in the next "dropped N lines".
#include "sysmaker/debug_log.h"

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "sdkconfig.h"

#include "board_config.h"
#include "sysmaker/events.h"

namespace {

constexpr const char *TAG = "debug_log";
constexpr int kQueueDepth = 16;
constexpr int kLinesPerMinute = 60;
constexpr int64_t kMinuteUs = 60LL * 1000 * 1000;
constexpr TickType_t kOfflineRetry = pdMS_TO_TICKS(1000);
constexpr size_t kMaxTag = 31;

// The MQTT, TLS and transport stack (tag prefixes): sending a line logs there.
constexpr const char *kStackTags[] = {"mqtt_", "mqtt5", "outbox", "platform", "transport", "esp-tls", "esp_tls",
                                      "esp-x509", "mbedtls"};

// One line: `text` holds the tag and the message, each ending in a zero.
struct Line {
    int64_t ts;
    double value;
    uint32_t generation;
    uint8_t level;
    bool has_value;
    uint8_t tag_start;
    uint8_t message_start;
    char text[216];
};

vprintf_like_t s_serial = nullptr;  // what printed the log before: the serial port
std::atomic<int> s_level{ESP_LOG_NONE};
std::atomic<uint32_t> s_generation{0};  // changes when the log is turned off or on: older lines aren't sent
std::atomic<uint32_t> s_overflow{0};    // lines that didn't fit in the queue
std::atomic<TaskHandle_t> s_ignored_task{nullptr};
std::atomic<DebugSink> s_sink{nullptr};
TaskHandle_t s_task = nullptr;
QueueHandle_t s_queue = nullptr;

int level_of(char letter)
{
    switch (letter) {
    case 'E': return ESP_LOG_ERROR;
    case 'W': return ESP_LOG_WARN;
    case 'I': return ESP_LOG_INFO;
    case 'D': return ESP_LOG_DEBUG;
    case 'V': return ESP_LOG_VERBOSE;
    default: return ESP_LOG_NONE;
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

// "W (1234) mqtt: message\n" (with colour codes or a clock time in the
// brackets too): finds the level, and cuts the text into tag and message.
bool parse(Line &line)
{
    char *start = const_cast<char *>(skip_colour(line.text));
    const int level = level_of(start[0]);
    if (level == ESP_LOG_NONE || start[1] != ' ' || start[2] != '(') {
        return false;
    }
    char *close = strstr(start + 3, ") ");
    if (close == nullptr) {
        return false;
    }
    char *tag = close + 2;
    char *colon = strchr(tag, ':');
    if (colon == nullptr || colon == tag || static_cast<size_t>(colon - tag) > kMaxTag) {
        return false;
    }
    *colon = '\0';
    char *message = colon + 1;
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
    line.level = static_cast<uint8_t>(level);
    line.tag_start = static_cast<uint8_t>(tag - line.text);
    line.message_start = static_cast<uint8_t>(message - line.text);
    return true;
}

bool stack_tag(const char *tag)
{
    return std::any_of(std::begin(kStackTags), std::end(kStackTags),
                       [&](const char *prefix) { return strncmp(tag, prefix, strlen(prefix)) == 0; });
}

void capture(const char *format, va_list args)
{
    const int max_level = s_level.load(std::memory_order_relaxed);
    if (max_level == ESP_LOG_NONE || s_queue == nullptr) {
        return;
    }
    const TaskHandle_t self = xTaskGetCurrentTaskHandle();
    if (self == s_task || self == s_ignored_task.load(std::memory_order_relaxed)) {
        return;
    }
    // ESP_LOGx formats start with the level letter, so most lines below the
    // level are skipped before they are formatted.
    const int format_level = level_of(*skip_colour(format));
    if (format_level > max_level) {
        return;
    }
    Line line;
    vsnprintf(line.text, sizeof line.text, format, args);
    if (!parse(line) || line.level > max_level || stack_tag(line.text + line.tag_start)) {
        return;
    }
    line.ts = board_time();
    line.value = 0;
    line.has_value = false;
    line.generation = s_generation.load(std::memory_order_relaxed);
    if (xQueueSend(s_queue, &line, 0) != pdTRUE) {
        s_overflow.fetch_add(1, std::memory_order_relaxed);
    }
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

__attribute__((format(printf, 1, 2))) void serial(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    (s_serial != nullptr ? s_serial : &vprintf)(format, args);
    va_end(args);
}

bool send(esp_log_level_t level, const char *tag, const char *message, const double *value, int64_t ts)
{
    const DebugSink sink = s_sink.load();
    if (sink == nullptr) {
        return false;
    }
    cJSON *json = cJSON_CreateObject();
    cJSON_AddStringToObject(json, "level", debug_level_name(level));
    cJSON_AddStringToObject(json, "tag", tag);
    cJSON_AddStringToObject(json, "message", message);
    if (value != nullptr) {
        cJSON_AddNumberToObject(json, "value", *value);
    }
    if (ts != 0) {
        cJSON_AddNumberToObject(json, "ts", static_cast<double>(ts));
    }
    char *text = cJSON_PrintUnformatted(json);
    cJSON_Delete(json);
    const bool sent = text != nullptr && sink(text);
    cJSON_free(text);
    return sent;
}

bool send_dropped(uint32_t dropped)
{
    char message[48];
    snprintf(message, sizeof message, "dropped %" PRIu32 " lines", dropped);
    const double value = dropped;
    return send(ESP_LOG_WARN, TAG, message, &value, board_time());
}

// Sends what the hook queued: at most kLinesPerMinute a minute, then one
// "dropped N lines" when the minute is over. While the board is offline it
// keeps the line it holds and tries again; the queue meanwhile fills up.
void publisher(void *)
{
    Line line;
    bool holding = false;
    int sent = 0;
    uint32_t dropped = 0;
    uint32_t generation = s_generation;
    int64_t window_start = esp_timer_get_time();
    while (true) {
        if (s_generation != generation) {
            generation = s_generation;
            holding = false;
            dropped = 0;
        }
        const int64_t now = esp_timer_get_time();
        if (now - window_start >= kMinuteUs) {
            window_start = now;
            sent = 0;
            dropped += s_overflow.exchange(0);
            if (dropped > 0 && send_dropped(dropped)) {
                dropped = 0;
            }
        }
        if (!holding) {
            const int64_t left_ms = std::max<int64_t>(0, (kMinuteUs - (esp_timer_get_time() - window_start)) / 1000);
            const TickType_t wait = s_level == ESP_LOG_NONE ? portMAX_DELAY : pdMS_TO_TICKS(left_ms) + 1;
            if (xQueueReceive(s_queue, &line, wait) != pdTRUE || line.generation != s_generation) {
                continue;
            }
            holding = true;
        }
        if (sent >= kLinesPerMinute) {
            dropped++;
            holding = false;
            continue;
        }
        if (send(static_cast<esp_log_level_t>(line.level), line.text + line.tag_start, line.text + line.message_start,
                 line.has_value ? &line.value : nullptr, line.ts)) {
            sent++;
            holding = false;
        } else {
            vTaskDelay(kOfflineRetry);
        }
    }
}

}  // namespace

void debug_log_start()
{
    if (s_queue != nullptr) {
        return;
    }
    // In PSRAM: the queue is about 4 KB, and only tasks touch it.
    s_queue = xQueueCreateWithCaps(kQueueDepth, sizeof(Line), MALLOC_CAP_SPIRAM);
    if (s_queue == nullptr) {
        s_queue = xQueueCreate(kQueueDepth, sizeof(Line));
    }
    if (s_queue == nullptr || xTaskCreate(publisher, "debug_log", 4096, nullptr, 2, &s_task) != pdPASS) {
        ESP_LOGE(TAG, "no memory for the debug log");
        return;
    }
    s_serial = esp_log_set_vprintf(&hook);
}

void debug_log_set_level(esp_log_level_t level)
{
    const int previous = s_level.exchange(level);
    if (previous == level) {
        return;
    }
    if (previous == ESP_LOG_NONE || level == ESP_LOG_NONE) {
        // Turned off or on: nothing queued before is sent.
        s_generation++;
        s_overflow = 0;
        if (s_queue != nullptr) {
            xQueueReset(s_queue);
        }
    }
    // Debug and verbose lines are only made when the log level lets them.
    const int normal = CONFIG_LOG_DEFAULT_LEVEL;
    const int wanted = std::max<int>(level, normal);
    if (wanted != std::max(previous, normal)) {
        esp_log_level_set("*", static_cast<esp_log_level_t>(wanted));
    }
    ESP_LOGI(TAG, "debug log %s", level == ESP_LOG_NONE ? "off" : debug_level_name(level));
}

void debug_log_set_sink(DebugSink sink)
{
    s_sink = sink;
}

void debug_log_ignore_task(TaskHandle_t task)
{
    s_ignored_task = task;
}

void debug_report(esp_log_level_t level, const char *tag, const char *message, std::optional<double> value)
{
    if (level <= ESP_LOG_NONE || level > ESP_LOG_VERBOSE) {
        return;
    }
    constexpr char kLetters[] = "?EWIDV";
    if (level <= esp_log_level_get(tag)) {
        if (value) {
            serial("%c (%" PRIu32 ") %s: %s (%g)\n", kLetters[level], esp_log_timestamp(), tag, message, *value);
        } else {
            serial("%c (%" PRIu32 ") %s: %s\n", kLetters[level], esp_log_timestamp(), tag, message);
        }
    }
    const int max_level = s_level.load();
    if (max_level == ESP_LOG_NONE || level > max_level || s_queue == nullptr) {
        return;
    }
    Line line;
    const size_t tag_length = std::min(strlen(tag), kMaxTag);
    memcpy(line.text, tag, tag_length);
    line.text[tag_length] = '\0';
    strlcpy(line.text + tag_length + 1, message, sizeof line.text - tag_length - 1);
    line.tag_start = 0;
    line.message_start = static_cast<uint8_t>(tag_length + 1);
    line.level = static_cast<uint8_t>(level);
    line.ts = board_time();
    line.has_value = value.has_value();
    line.value = value.value_or(0);
    line.generation = s_generation;
    if (xQueueSend(s_queue, &line, 0) != pdTRUE) {
        s_overflow.fetch_add(1);
    }
}
