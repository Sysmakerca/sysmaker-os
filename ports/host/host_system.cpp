// Host port: system (threads, clocks, restart), log and storage.
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>
#include <variant>

#include "cJSON.h"
#include "host_port.h"

namespace sysmaker::host {

namespace {

using Clock = std::chrono::steady_clock;
const Clock::time_point s_boot = Clock::now();

std::mutex s_restart_mutex;
std::function<void()> s_restart;

class HostSignal : public port::Signal {
public:
    void notify() override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        notified_ = true;
        cv_.notify_one();
    }

    bool wait(uint32_t ms) override
    {
        std::unique_lock<std::mutex> lock(mutex_);
        if (ms == UINT32_MAX) {
            cv_.wait(lock, [this] { return notified_; });
        } else if (!cv_.wait_for(lock, std::chrono::milliseconds(ms), [this] { return notified_; })) {
            return false;
        }
        notified_ = false;
        return true;
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    bool notified_ = false;
};

class HostSystem : public port::System {
public:
    const char *name() override { return "host"; }
    const char *chip() override { return "host"; }

    Options options() override
    {
        Options o;
        o.hostname = "sysmaker-sim";
        o.setup_network_prefix = "SysMakerSim";
        o.setup_network_password = "";
        o.setup_timeout_minutes = 5;
        o.reset_button_gpio = -1;
        o.mqtt_uri = "mqtts://mqtt.sysmakerca.com:8883";
        o.telemetry_seconds = 60;
        return o;
    }

    void init() override {}

    int64_t uptime_us() override
    {
        return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - s_boot).count();
    }

    int64_t wall_us() override
    {
        return std::chrono::duration_cast<std::chrono::microseconds>(
                   std::chrono::system_clock::now().time_since_epoch())
            .count();
    }

    [[noreturn]] void restart() override
    {
        std::function<void()> handler;
        {
            std::lock_guard<std::mutex> lock(s_restart_mutex);
            handler = s_restart;
        }
        if (handler) {
            handler();
            // A handler that returns (the tests): this task stops here.
            while (true) {
                std::this_thread::sleep_for(std::chrono::hours(1));
            }
        }
        fflush(stdout);
        char path[4096];
        const ssize_t n = readlink("/proc/self/exe", path, sizeof path - 1);
        if (n > 0) {
            path[n] = '\0';
            std::ifstream cmdline("/proc/self/cmdline", std::ios::binary);
            std::vector<std::string> args;
            std::string arg;
            while (std::getline(cmdline, arg, '\0')) {
                args.push_back(arg);
            }
            std::vector<char *> argv;
            for (std::string &a : args) {
                argv.push_back(a.data());
            }
            argv.push_back(nullptr);
            setenv("SYSMAKER_RESTARTED", "1", 1);  // reset_reason(): Software
            execv(path, argv.data());
        }
        std::_Exit(0);
    }

    port::ResetReason reset_reason() override
    {
        return getenv("SYSMAKER_RESTARTED") != nullptr ? port::ResetReason::Software : port::ResetReason::PowerOn;
    }

    port::Firmware firmware() override
    {
        port::Firmware f;
        f.version = config().firmware_version;
        f.project = config().project;
        f.date = __DATE__;
        f.time = __TIME__;
        return f;
    }

    port::Memory memory() override
    {
        // Nothing like a board's heap: steady numbers, so the health checks stay quiet.
        port::Memory m;
        m.internal_free = 256 * 1024;
        m.internal_min = 240 * 1024;
        return m;
    }

    bool temperature_start() override { return false; }
    std::optional<float> temperature() override { return std::nullopt; }
    std::string app_slot() override { return ""; }
    std::array<uint8_t, 6> chip_mac() override { return config().mac; }

    bool start_task(const char *, uint32_t, int, void (*run)(void *), void *arg) override
    {
        try {
            std::thread(run, arg).detach();
            return true;
        } catch (...) {
            return false;
        }
    }

    port::TaskId current_task() override
    {
        return static_cast<port::TaskId>(std::hash<std::thread::id>{}(std::this_thread::get_id()));
    }

    void sleep_ms(uint32_t ms) override { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
    std::unique_ptr<port::Signal> make_signal() override { return std::make_unique<HostSignal>(); }
    void *alloc_large(size_t size) override { return calloc(1, size); }
    void release(void *memory) override { free(memory); }
};

// --- Log ------------------------------------------------------------------------

char level_letter(LogLevel level)
{
    switch (level) {
    case LogLevel::Error: return 'E';
    case LogLevel::Warn: return 'W';
    case LogLevel::Info: return 'I';
    case LogLevel::Debug: return 'D';
    case LogLevel::Verbose: return 'V';
    default: return '?';
    }
}

class HostLog : public port::Log {
public:
    void write(LogLevel level, const char *tag, const char *message) override
    {
        if (level == LogLevel::None || static_cast<int>(level) > static_cast<int>(tag_level(tag))) {
            return;
        }
        print(level, tag, message);
        port::LogSink *sink = sink_.load();
        if (sink != nullptr && static_cast<int>(level) <= static_cast<int>(capture_.load()) && !ignored()) {
            sink->line(level, tag, message);
        }
    }

    void print(LogLevel level, const char *tag, const char *message) override
    {
        char line[600];
        snprintf(line, sizeof line, "%c (%lld) %s: %s", level_letter(level),
                 static_cast<long long>(system()->uptime_us() / 1000), tag, message);
        std::lock_guard<std::mutex> lock(mutex_);
        lines_.emplace_back(line);
        if (lines_.size() > 2000) {
            lines_.pop_front();
        }
        if (!config().quiet) {
            puts(line);
            fflush(stdout);
        }
    }

    void set_sink(port::LogSink *sink) override { sink_ = sink; }
    void set_capture_level(LogLevel level) override { capture_ = level; }

    void set_level(LogLevel level) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        level_ = level;
        tags_.clear();
    }

    void set_tag_level(const char *tag, LogLevel level) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        tags_[tag] = level;
    }

    LogLevel tag_level(const char *tag) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto found = tags_.find(tag);
        return found != tags_.end() ? found->second : level_;
    }

    void ignore_task(port::TaskId task) override
    {
        for (std::atomic<port::TaskId> &slot : ignored_) {
            port::TaskId empty = 0;
            if (slot.compare_exchange_strong(empty, task) || empty == task) {
                return;
            }
        }
    }

    LogLevel default_level() override { return LogLevel::Info; }

    std::vector<std::string> lines()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return {lines_.begin(), lines_.end()};
    }

    void clear()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        lines_.clear();
    }

private:
    bool ignored()
    {
        const port::TaskId me = system()->current_task();
        for (const std::atomic<port::TaskId> &slot : ignored_) {
            if (slot.load() == me) {
                return true;
            }
        }
        return false;
    }

    std::mutex mutex_;
    LogLevel level_ = LogLevel::Info;
    std::map<std::string, LogLevel> tags_;
    std::atomic<port::LogSink *> sink_{nullptr};
    std::atomic<LogLevel> capture_{LogLevel::None};
    std::array<std::atomic<port::TaskId>, 4> ignored_{};
    std::deque<std::string> lines_;
};

HostLog s_log;

// --- Storage --------------------------------------------------------------------

using Value = std::variant<int64_t, std::string, std::vector<uint8_t>>;

class HostStorage : public port::Storage {
public:
    template <typename T> bool get_int(const char *space, const char *key, T &value)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        load();
        const Value *v = find(space, key);
        if (v == nullptr || !std::holds_alternative<int64_t>(*v)) {
            return false;
        }
        value = static_cast<T>(std::get<int64_t>(*v));
        return true;
    }

    bool set_value(const char *space, const char *key, Value value)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        load();
        spaces_[space][key] = std::move(value);
        save();
        return true;
    }

    bool get_u8(const char *s, const char *k, uint8_t &v) override { return get_int(s, k, v); }
    bool get_u16(const char *s, const char *k, uint16_t &v) override { return get_int(s, k, v); }
    bool get_u32(const char *s, const char *k, uint32_t &v) override { return get_int(s, k, v); }
    bool get_i32(const char *s, const char *k, int32_t &v) override { return get_int(s, k, v); }
    bool get_i64(const char *s, const char *k, int64_t &v) override { return get_int(s, k, v); }
    bool set_u8(const char *s, const char *k, uint8_t v) override { return set_value(s, k, int64_t{v}); }
    bool set_u16(const char *s, const char *k, uint16_t v) override { return set_value(s, k, int64_t{v}); }
    bool set_u32(const char *s, const char *k, uint32_t v) override { return set_value(s, k, int64_t{v}); }
    bool set_i32(const char *s, const char *k, int32_t v) override { return set_value(s, k, int64_t{v}); }
    bool set_i64(const char *s, const char *k, int64_t v) override { return set_value(s, k, v); }

    bool get_string(const char *space, const char *key, std::string &value, size_t max) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        load();
        const Value *v = find(space, key);
        if (v == nullptr || !std::holds_alternative<std::string>(*v)) {
            return false;
        }
        const std::string &text = std::get<std::string>(*v);
        if (text.size() > max) {
            return false;
        }
        value = text;
        return true;
    }

    bool get_blob(const char *space, const char *key, std::vector<uint8_t> &value) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        load();
        const Value *v = find(space, key);
        if (v == nullptr || !std::holds_alternative<std::vector<uint8_t>>(*v)) {
            return false;
        }
        value = std::get<std::vector<uint8_t>>(*v);
        return true;
    }

    bool set_string(const char *space, const char *key, std::string_view value) override
    {
        return set_value(space, key, std::string(value));
    }

    bool set_blob(const char *space, const char *key, const void *data, size_t length) override
    {
        const auto *bytes = static_cast<const uint8_t *>(data);
        return set_value(space, key, std::vector<uint8_t>(bytes, bytes + length));
    }

    bool erase(const char *space, const char *key) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        load();
        const auto s = spaces_.find(space);
        if (s == spaces_.end() || s->second.erase(key) == 0) {
            return false;
        }
        save();
        return true;
    }

    bool erase_all(const char *space) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        load();
        spaces_.erase(space);
        save();
        return true;
    }

    port::FactoryRead read_factory(port::FactoryData &out) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        load();
        if (!factory_) {
            return port::FactoryRead::Blank;
        }
        out = *factory_;
        return port::FactoryRead::Ok;
    }

    bool write_factory(const port::FactoryData &data) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        load();
        factory_ = data;
        save();
        return true;
    }

    void clear_factory()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        load();
        factory_.reset();
        save();
    }

private:
    const Value *find(const char *space, const char *key)
    {
        const auto s = spaces_.find(space);
        if (s == spaces_.end()) {
            return nullptr;
        }
        const auto k = s->second.find(key);
        return k != s->second.end() ? &k->second : nullptr;
    }

    // The state file: {"spaces":{"<space>":{"<key>":{"i":1}|{"s":"…"}|{"b":[…]}}},"factory":{…}}
    void load()
    {
        if (loaded_) {
            return;
        }
        loaded_ = true;
        const std::string &path = config().state_file;
        if (path.empty()) {
            return;
        }
        std::ifstream in(path);
        if (!in) {
            return;
        }
        std::stringstream text;
        text << in.rdbuf();
        cJSON *root = cJSON_Parse(text.str().c_str());
        const cJSON *spaces = cJSON_GetObjectItemCaseSensitive(root, "spaces");
        const cJSON *space = nullptr;
        cJSON_ArrayForEach(space, spaces)
        {
            const cJSON *entry = nullptr;
            cJSON_ArrayForEach(entry, space)
            {
                const cJSON *i = cJSON_GetObjectItemCaseSensitive(entry, "i");
                const cJSON *s = cJSON_GetObjectItemCaseSensitive(entry, "s");
                const cJSON *b = cJSON_GetObjectItemCaseSensitive(entry, "b");
                if (cJSON_IsNumber(i)) {
                    spaces_[space->string][entry->string] = static_cast<int64_t>(i->valuedouble);
                } else if (cJSON_IsString(s)) {
                    spaces_[space->string][entry->string] = std::string(s->valuestring);
                } else if (cJSON_IsArray(b)) {
                    std::vector<uint8_t> bytes;
                    const cJSON *byte = nullptr;
                    cJSON_ArrayForEach(byte, b)
                    {
                        bytes.push_back(static_cast<uint8_t>(byte->valueint));
                    }
                    spaces_[space->string][entry->string] = bytes;
                }
            }
        }
        const cJSON *factory = cJSON_GetObjectItemCaseSensitive(root, "factory");
        if (cJSON_IsObject(factory)) {
            const auto field = [&](const char *key) {
                const cJSON *item = cJSON_GetObjectItemCaseSensitive(factory, key);
                return cJSON_IsString(item) ? std::string(item->valuestring) : std::string();
            };
            port::FactoryData data;
            data.device_id = field("id");
            data.product = field("product");
            data.hardware_revision = field("hw_rev");
            data.channel = field("channel");
            data.mqtt_certificate = field("mqtt_cert");
            data.mqtt_key = field("mqtt_key");
            factory_ = data;
        }
        cJSON_Delete(root);
    }

    void save()
    {
        const std::string &path = config().state_file;
        if (path.empty()) {
            return;
        }
        cJSON *root = cJSON_CreateObject();
        cJSON *spaces = cJSON_AddObjectToObject(root, "spaces");
        for (const auto &[space_name, entries] : spaces_) {
            cJSON *space = cJSON_AddObjectToObject(spaces, space_name.c_str());
            for (const auto &[key, value] : entries) {
                cJSON *entry = cJSON_AddObjectToObject(space, key.c_str());
                if (const auto *i = std::get_if<int64_t>(&value)) {
                    cJSON_AddNumberToObject(entry, "i", static_cast<double>(*i));
                } else if (const auto *s = std::get_if<std::string>(&value)) {
                    cJSON_AddStringToObject(entry, "s", s->c_str());
                } else if (const auto *b = std::get_if<std::vector<uint8_t>>(&value)) {
                    cJSON *bytes = cJSON_AddArrayToObject(entry, "b");
                    for (const uint8_t byte : *b) {
                        cJSON_AddItemToArray(bytes, cJSON_CreateNumber(byte));
                    }
                }
            }
        }
        if (factory_) {
            cJSON *factory = cJSON_AddObjectToObject(root, "factory");
            cJSON_AddStringToObject(factory, "id", factory_->device_id.c_str());
            cJSON_AddStringToObject(factory, "product", factory_->product.c_str());
            cJSON_AddStringToObject(factory, "hw_rev", factory_->hardware_revision.c_str());
            cJSON_AddStringToObject(factory, "channel", factory_->channel.c_str());
            cJSON_AddStringToObject(factory, "mqtt_cert", factory_->mqtt_certificate.c_str());
            cJSON_AddStringToObject(factory, "mqtt_key", factory_->mqtt_key.c_str());
        }
        char *text = cJSON_Print(root);
        cJSON_Delete(root);
        if (text != nullptr) {
            const std::string temp = path + ".tmp";
            {
                std::ofstream out(temp, std::ios::trunc);
                out << text;
            }
            std::rename(temp.c_str(), path.c_str());
            cJSON_free(text);
        }
    }

    std::mutex mutex_;
    bool loaded_ = false;
    std::map<std::string, std::map<std::string, Value>> spaces_;
    std::optional<port::FactoryData> factory_;
};

HostStorage s_storage;

}  // namespace

Config &config()
{
    static Config config;
    return config;
}

void on_restart(std::function<void()> handler)
{
    std::lock_guard<std::mutex> lock(s_restart_mutex);
    s_restart = std::move(handler);
}

void set_factory(const port::FactoryData &data)
{
    s_storage.write_factory(data);
}

void clear_factory()
{
    s_storage.clear_factory();
}

std::vector<std::string> log_lines()
{
    return s_log.lines();
}

void clear_log_lines()
{
    s_log.clear();
}

port::System *system()
{
    static HostSystem system;
    return &system;
}

port::Log *log()
{
    return &s_log;
}

port::Storage *storage()
{
    return &s_storage;
}

}  // namespace sysmaker::host
