// Events the board raises (events.h), and the board's clock for their "ts".
// Events wait in a FreeRTOS queue until mqtt_link moves them into the MQTT
// client's outbox (esp_mqtt_client_enqueue with store), so raising one never
// waits on the network. Events raised right before a deliberate restart are
// kept in the "events" NVS namespace instead, and raised after the next connect.
#include "sysmaker/events.h"

#include <ctime>
#include <mutex>
#include <string>

#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "freertos/queue.h"
#include "nvs.h"

namespace {

constexpr const char *TAG = "events";
constexpr const char *NAMESPACE = "events";
constexpr const char *kSavedKey = "saved";  // a JSON array of events
constexpr int kQueueDepth = 32;
constexpr time_t kClockSetAfter = 1767225600;  // 2026-01-01T00:00:00Z: earlier means SNTP hasn't set it yet

QueueHandle_t s_queue = nullptr;  // char * (JSON text), or nullptr to wake the reader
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

void push(char *text)
{
    if (text == nullptr) {
        return;
    }
    if (s_queue == nullptr || xQueueSend(s_queue, &text, 0) != pdTRUE) {
        ESP_LOGW(TAG, "event queue full, dropped %s", text);
        cJSON_free(text);
    }
}

std::string read_saved(nvs_handle_t handle)
{
    size_t length = 0;
    if (nvs_get_str(handle, kSavedKey, nullptr, &length) != ESP_OK || length == 0) {
        return {};
    }
    std::string text(length, '\0');
    if (nvs_get_str(handle, kSavedKey, text.data(), &length) != ESP_OK) {
        return {};
    }
    text.resize(length - 1);  // without the terminating zero
    return text;
}

}  // namespace

void events_init()
{
    if (s_queue == nullptr) {
        s_queue = xQueueCreate(kQueueDepth, sizeof(char *));
    }
}

char *event_json(const char *type, const char *message, cJSON *data)
{
    cJSON *event = event_object(type, message, data);
    char *text = cJSON_PrintUnformatted(event);
    cJSON_Delete(event);
    return text;
}

void event_raise(const char *type, const char *message, cJSON *data)
{
    ESP_LOGI(TAG, "%s%s%s", type, message != nullptr ? ": " : "", message != nullptr ? message : "");
    push(event_json(type, message, data));
}

void event_raise_after_restart(const char *type, const char *message, cJSON *data)
{
    std::lock_guard<std::mutex> lock(s_saved_mutex);
    nvs_handle_t handle = 0;
    if (nvs_open(NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) {
        ESP_LOGW(TAG, "can't keep %s for after the restart", type);
        cJSON_Delete(data);
        return;
    }
    cJSON *saved = cJSON_Parse(read_saved(handle).c_str());
    if (!cJSON_IsArray(saved)) {
        cJSON_Delete(saved);
        saved = cJSON_CreateArray();
    }
    cJSON_AddItemToArray(saved, event_object(type, message, data));
    char *text = cJSON_PrintUnformatted(saved);
    cJSON_Delete(saved);
    if (text != nullptr && nvs_set_str(handle, kSavedKey, text) == ESP_OK && nvs_commit(handle) == ESP_OK) {
        ESP_LOGI(TAG, "%s kept for after the restart", type);
    } else {
        ESP_LOGW(TAG, "can't keep %s for after the restart", type);
    }
    cJSON_free(text);
    nvs_close(handle);
}

void events_raise_saved()
{
    std::lock_guard<std::mutex> lock(s_saved_mutex);
    nvs_handle_t handle = 0;
    if (nvs_open(NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) {
        return;  // nothing saved yet
    }
    const std::string text = read_saved(handle);
    if (!text.empty()) {
        cJSON *saved = cJSON_Parse(text.c_str());
        const cJSON *event = nullptr;
        cJSON_ArrayForEach(event, saved) {
            push(cJSON_PrintUnformatted(event));
        }
        cJSON_Delete(saved);
        nvs_erase_key(handle, kSavedKey);
        nvs_commit(handle);
    }
    nvs_close(handle);
}

bool events_next(TickType_t wait, char *&text)
{
    text = nullptr;
    return s_queue != nullptr && xQueueReceive(s_queue, &text, wait) == pdTRUE;
}

void events_wake()
{
    char *nothing = nullptr;
    if (s_queue != nullptr) {
        xQueueSend(s_queue, &nothing, 0);
    }
}

void board_clock_start()
{
    static bool started = false;
    if (started) {
        return;
    }
    started = true;
    esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    config.wait_for_sync = false;
    config.sync_cb = [](struct timeval *) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            ESP_LOGI(TAG, "clock set by SNTP");
        }
    };
    const esp_err_t err = esp_netif_sntp_init(&config);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "SNTP didn't start (%s); events go without a time", esp_err_to_name(err));
    }
}

int64_t board_time()
{
    const time_t now = time(nullptr);
    return now >= kClockSetAfter ? static_cast<int64_t>(now) : 0;
}

void add_board_time(cJSON *json)
{
    const int64_t now = board_time();
    if (now != 0) {
        cJSON_AddNumberToObject(json, "ts", static_cast<double>(now));
    }
}
