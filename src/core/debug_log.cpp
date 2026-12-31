// The debug log: when the portal turns it on (cmd/config), the board's log
// lines at or above the chosen level also go to the portal, on .../debug as
//   {"level":"warn","tag":"mqtt","message":"…","value":12.5,"ts":…}
// ("value" only from log::report, "ts" once the clock is set). Every line
// still goes to the serial port. At most 60 lines a minute are sent, plus one
// "dropped N lines" when there were more. Lines from the MQTT/TLS/transport
// stack, from the MQTT client's task and from the sending task itself are
// never sent, so sending a line can't make more lines.
//
// The port hands every line to this file's sink, which never blocks: a line
// that doesn't fit in the queue is counted, and reported in the next
// "dropped N lines". A task of its own sends them.
#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <iterator>

#include "core/internal.h"

namespace sysmaker::core {

namespace {

constexpr const char *TAG = "debug_log";
constexpr size_t kQueueDepth = 16;
constexpr int kLinesPerMinute = 60;
constexpr int64_t kMinuteUs = 60LL * 1000 * 1000;
constexpr uint32_t kOfflineRetryMs = 1000;
constexpr size_t kMaxTag = 31;

// The MQTT, TLS and transport stack (tag prefixes): sending a line logs there.
constexpr const char *kStackTags[] = {"mqtt_", "mqtt5", "outbox", "platform", "transport", "esp-tls", "esp_tls",
                                      "esp-x509", "mbedtls"};
constexpr const char *kLevelNames[] = {"off", "error", "warn", "info", "debug", "verbose"};  // by LogLevel

// One line: `text` holds the tag and the message, each ending in a zero.
struct Line {
    int64_t ts;
    double value;
    uint32_t generation;
    uint8_t level;
    bool has_value;
    uint8_t message_start;
    char text[217];
};

std::atomic<int> s_level{0};            // LogLevel; None: off
std::atomic<uint32_t> s_generation{0};  // changes when the log is turned off or on: older lines aren't sent
std::atomic<uint32_t> s_overflow{0};    // lines that didn't fit in the queue
std::atomic<DebugSink> s_sink{nullptr};

// The queue: a ring of kQueueDepth lines (in PSRAM when there is some).
std::mutex s_mutex;
Line *s_lines = nullptr;
size_t s_head = 0;
size_t s_count = 0;
std::unique_ptr<port::Signal> s_ready;

bool stack_tag(const char *tag)
{
    return std::any_of(std::begin(kStackTags), std::end(kStackTags),
                       [&](const char *prefix) { return strncmp(tag, prefix, strlen(prefix)) == 0; });
}

void enqueue(const Line &line)
{
    bool queued = false;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_lines != nullptr && s_count < kQueueDepth) {
            s_lines[(s_head + s_count) % kQueueDepth] = line;
            s_count++;
            queued = true;
        }
    }
    if (queued) {
        s_ready->notify();
    } else {
        s_overflow.fetch_add(1, std::memory_order_relaxed);
    }
}

bool dequeue(Line &line)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_count == 0) {
        return false;
    }
    line = s_lines[s_head];
    s_head = (s_head + 1) % kQueueDepth;
    s_count--;
    return true;
}

void clear_queue()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    s_head = 0;
    s_count = 0;
}

void fill(Line &line, LogLevel level, const char *tag, const char *message)
{
    const size_t tag_length = std::min(strlen(tag), kMaxTag);
    memcpy(line.text, tag, tag_length);
    line.text[tag_length] = '\0';
    snprintf(line.text + tag_length + 1, sizeof line.text - tag_length - 1, "%s", message);
    line.message_start = static_cast<uint8_t>(tag_length + 1);
    line.level = static_cast<uint8_t>(level);
    line.ts = board_time();
    line.value = 0;
    line.has_value = false;
    line.generation = s_generation.load(std::memory_order_relaxed);
}

class Sink : public port::LogSink {
public:
    void line(LogLevel level, const char *tag, const char *message) override
    {
        const int max_level = s_level.load(std::memory_order_relaxed);
        if (max_level == 0 || static_cast<int>(level) > max_level || level == LogLevel::None || stack_tag(tag)) {
            return;
        }
        Line line;
        fill(line, level, tag, message);
        enqueue(line);
    }
};

Sink s_capture;

bool send(LogLevel level, const char *tag, const char *message, const double *value, int64_t ts)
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
    return send(LogLevel::Warn, TAG, message, &value, board_time());
}

// Sends what the sink queued: at most kLinesPerMinute a minute, then one
// "dropped N lines" when the minute is over. While the board is offline it
// keeps the line it holds and tries again; the queue meanwhile fills up.
void publisher(void *)
{
    P().log->ignore_task(P().system->current_task());
    Line line;
    bool holding = false;
    int sent = 0;
    uint32_t dropped = 0;
    uint32_t generation = s_generation;
    int64_t window_start = uptime_us();
    while (true) {
        if (s_generation != generation) {
            generation = s_generation;
            holding = false;
            dropped = 0;
        }
        const int64_t now = uptime_us();
        if (now - window_start >= kMinuteUs) {
            window_start = now;
            sent = 0;
            dropped += s_overflow.exchange(0);
            if (dropped > 0 && send_dropped(dropped)) {
                dropped = 0;
            }
        }
        if (!holding) {
            if (!dequeue(line)) {
                const int64_t left_ms = std::max<int64_t>(0, (kMinuteUs - (uptime_us() - window_start)) / 1000);
                s_ready->wait(s_level == 0 ? UINT32_MAX : static_cast<uint32_t>(left_ms) + 1);
                continue;
            }
            if (line.generation != s_generation) {
                continue;
            }
            holding = true;
        }
        if (sent >= kLinesPerMinute) {
            dropped++;
            holding = false;
            continue;
        }
        if (send(static_cast<LogLevel>(line.level), line.text, line.text + line.message_start,
                 line.has_value ? &line.value : nullptr, line.ts)) {
            sent++;
            holding = false;
        } else {
            P().system->sleep_ms(kOfflineRetryMs);
        }
    }
}

}  // namespace

const char *debug_level_name(LogLevel level)
{
    return static_cast<size_t>(level) < std::size(kLevelNames) ? kLevelNames[static_cast<size_t>(level)] : "off";
}

void debug_log_start()
{
    if (s_lines != nullptr) {
        return;
    }
    // About 4 KB, in PSRAM when there is some: only tasks touch it.
    s_lines = static_cast<Line *>(P().system->alloc_large(sizeof(Line) * kQueueDepth));
    s_ready = P().system->make_signal();
    if (s_lines == nullptr || s_ready == nullptr ||
        !P().system->start_task("debug_log", 4096, 2, publisher, nullptr)) {
        SM_LOGE(TAG, "no memory for the debug log");
        return;
    }
    P().log->set_sink(&s_capture);
}

void debug_log_set_level(LogLevel level)
{
    const int previous = s_level.exchange(static_cast<int>(level));
    if (previous == static_cast<int>(level)) {
        return;
    }
    if (previous == 0 || level == LogLevel::None) {
        // Turned off or on: nothing queued before is sent.
        s_generation++;
        s_overflow = 0;
        clear_queue();
    }
    P().log->set_capture_level(level);
    // Debug and verbose lines are only made when the log level lets them.
    const int normal = static_cast<int>(P().log->default_level());
    const int wanted = std::max<int>(static_cast<int>(level), normal);
    if (wanted != std::max(previous, normal)) {
        P().log->set_level(static_cast<LogLevel>(wanted));
    }
    SM_LOGI(TAG, "debug log %s", level == LogLevel::None ? "off" : debug_level_name(level));
}

void debug_log_set_sink(DebugSink sink)
{
    s_sink = sink;
}

void debug_report(LogLevel level, const char *tag, const char *message, std::optional<double> value)
{
    if (level == LogLevel::None || level > LogLevel::Verbose || tag == nullptr || message == nullptr) {
        return;
    }
    if (level <= P().log->tag_level(tag)) {
        if (value) {
            char text[256];
            snprintf(text, sizeof text, "%s (%g)", message, *value);
            P().log->print(level, tag, text);
        } else {
            P().log->print(level, tag, message);
        }
    }
    const int max_level = s_level.load();
    if (max_level == 0 || static_cast<int>(level) > max_level || s_lines == nullptr) {
        return;
    }
    Line line;
    fill(line, level, tag, message);
    line.has_value = value.has_value();
    line.value = value.value_or(0);
    enqueue(line);
}

}  // namespace sysmaker::core
