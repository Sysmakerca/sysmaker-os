// Events the board raises. Events wait in a queue until the MQTT link moves
// them into the client's outbox, so raising one never waits on the network.
// Events raised right before a deliberate restart are kept in the "events"
// storage namespace instead, and raised after the next connect.
#include <deque>

#include "core/internal.h"

namespace sysmaker::core {

namespace {

constexpr const char *TAG = "events";
constexpr const char *NAMESPACE = "events";
constexpr const char *kSavedKey = "saved";  // a JSON array of events
constexpr size_t kQueueDepth = 32;
constexpr size_t kMaxSaved = 4000;

std::mutex s_queue_mutex;
std::deque<std::string> s_queue;
std::unique_ptr<port::Signal> s_wake;
std::mutex s_saved_mutex;

cJSON *event_object(const char *type, const char *message, cJSON *data)
{
    cJSON *event = cJSON_CreateObject();
    cJSON_AddStringToObject(event, "type", type);
    add_board_time(event);
    if (message != nullptr && message[0] != '\0') {
        cJSON_AddStringToObject(event, "message", message);
    }
    if (data != nullptr) {
        cJSON_AddItemToObject(event, "data", data);
    }
    return event;
}

void push(std::string text)
{
    if (text.empty()) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(s_queue_mutex);
        if (s_queue.size() < kQueueDepth) {
            s_queue.push_back(std::move(text));
            text.clear();
        }
    }
    if (!text.empty()) {
        SM_LOGW(TAG, "event queue full, dropped %s", text.c_str());
        return;
    }
    events_wake();
}

std::string read_saved()
{
    std::string text;
    if (!P().storage->get_string(NAMESPACE, kSavedKey, text, kMaxSaved)) {
        return {};
    }
    return text;
}

}  // namespace

void events_init()
{
    if (s_wake == nullptr) {
        s_wake = P().system->make_signal();
    }
}

std::string event_json(const char *type, const char *message, cJSON *data)
{
    cJSON *event = event_object(type, message, data);
    char *text = cJSON_PrintUnformatted(event);
    cJSON_Delete(event);
    std::string out = text != nullptr ? text : "";
    cJSON_free(text);
    return out;
}

void event_raise(const char *type, const char *message, cJSON *data)
{
    SM_LOGI(TAG, "%s%s%s", type, message != nullptr ? ": " : "", message != nullptr ? message : "");
    push(event_json(type, message, data));
}

void event_raise_after_restart(const char *type, const char *message, cJSON *data)
{
    std::lock_guard<std::mutex> lock(s_saved_mutex);
    cJSON *saved = cJSON_Parse(read_saved().c_str());
    if (!cJSON_IsArray(saved)) {
        cJSON_Delete(saved);
        saved = cJSON_CreateArray();
    }
    cJSON_AddItemToArray(saved, event_object(type, message, data));
    char *text = cJSON_PrintUnformatted(saved);
    cJSON_Delete(saved);
    if (text != nullptr && P().storage->set_string(NAMESPACE, kSavedKey, text)) {
        SM_LOGI(TAG, "%s kept for after the restart", type);
    } else {
        SM_LOGW(TAG, "can't keep %s for after the restart", type);
    }
    cJSON_free(text);
}

void events_raise_saved()
{
    std::lock_guard<std::mutex> lock(s_saved_mutex);
    const std::string text = read_saved();
    if (text.empty()) {
        return;  // nothing saved
    }
    cJSON *saved = cJSON_Parse(text.c_str());
    const cJSON *event = nullptr;
    cJSON_ArrayForEach(event, saved) {
        char *one = cJSON_PrintUnformatted(event);
        if (one != nullptr) {
            push(one);
            cJSON_free(one);
        }
    }
    cJSON_Delete(saved);
    P().storage->erase(NAMESPACE, kSavedKey);
}

void events_take(std::vector<std::string> &out)
{
    std::lock_guard<std::mutex> lock(s_queue_mutex);
    while (!s_queue.empty()) {
        out.push_back(std::move(s_queue.front()));
        s_queue.pop_front();
    }
}

void events_wait(uint32_t wait_ms, std::vector<std::string> &out)
{
    {
        std::lock_guard<std::mutex> lock(s_queue_mutex);
        if (!s_queue.empty()) {
            wait_ms = 0;
        }
    }
    if (wait_ms > 0 && s_wake != nullptr) {
        s_wake->wait(wait_ms);
    }
    events_take(out);
}

void events_wake()
{
    if (s_wake != nullptr) {
        s_wake->notify();
    }
}

}  // namespace sysmaker::core
