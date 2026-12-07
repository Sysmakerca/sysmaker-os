// Wi-Fi connection logic.
//
//   no saved network            -> setup mode (board's own network + setup page)
//   saved network, can't join   -> setup mode, page says why; reboots to retry
//                                  after CONFIG_NET_SETUP_TIMEOUT_MIN idle minutes
//   joined once, then dropped   -> keeps retrying (router reboot), no setup mode
//   BOOT held for 5 s           -> forgets the network and restarts into setup
//   BOOT pressed (under 1 s)    -> opens Bluetooth pairing for 2 minutes (bluetooth.h)
//
// It also tells the portal (events.h): wifi.lost {reason} and wifi.back
// {down_seconds} around a dropped connection, ip_changed {from, to} when the
// router hands out another address, and button.wifi_reset after a BOOT hold.
// Deliberate restarts go through restart_board (mqtt_link.h). SNTP starts
// once the station has an address.
#include "net.h"
#include "sysmaker/app.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

#include "driver/gpio.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "cJSON.h"
#include "mdns.h"

#include "bluetooth.h"
#include "sysmaker/events.h"
#include "factory_wifi.h"
#include "mqtt_link.h"
#include "portal.h"
#include "web.h"

namespace {

constexpr const char *TAG = "net";

constexpr int kBootAttempts = 4;              // tries before falling back to setup mode
constexpr int kBootTimeoutMs = 45 * 1000;     // overall limit for those tries
constexpr int kRetryDelayUs = 2 * 1000 * 1000;
constexpr int kReconnectDelayUs = 5 * 1000 * 1000;
constexpr int kResetHoldMs = 5000;
constexpr int kButtonPollMs = 50;
constexpr int kShortPressMinMs = 100;   // shorter is a bounce
constexpr int kShortPressMaxMs = 1000;  // from here on it's a hold

constexpr EventBits_t kGotIp = BIT0;
constexpr EventBits_t kGaveUp = BIT1;

EventGroupHandle_t s_events;
esp_timer_handle_t s_retry_timer;
std::atomic<bool> s_setup_mode{false};
std::atomic<bool> s_ever_connected{false};
std::atomic<int> s_attempts{0};
std::atomic<int> s_last_reason{0};
std::atomic<bool> s_wifi_saved{false};
bool s_wifi_started = false;  // only used from net_start's task
// Only the event loop's task touches these.
int64_t s_lost_at = 0;   // when the connection dropped; 0 while connected
uint32_t s_last_ip = 0;  // the station's address, once it had one

std::string ssid_string(const uint8_t *raw, size_t max_len)
{
    return std::string(reinterpret_cast<const char *>(raw), strnlen(reinterpret_cast<const char *>(raw), max_len));
}

std::string reason_text(int reason)
{
    switch (reason) {
    case WIFI_REASON_NO_AP_FOUND:
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
    case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
        return "network not found. It may be out of range, or 5 GHz only (this board needs 2.4 GHz).";
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
        return "the password was rejected.";
    case 0:
        return "no address from the router (DHCP).";
    default:
        return "Wi-Fi error " + std::to_string(reason) + ".";
    }
}

std::string ip_string(const esp_ip4_addr_t &ip)
{
    char text[16];
    snprintf(text, sizeof text, IPSTR, IP2STR(&ip));
    return text;
}

// wifi.lost, once per outage.
void report_lost(int reason)
{
    if (s_lost_at != 0) {
        return;
    }
    s_lost_at = esp_timer_get_time();
    char message[48];
    snprintf(message, sizeof message, "Wi-Fi connection lost (reason %d)", reason);
    cJSON *data = cJSON_CreateObject();
    cJSON_AddNumberToObject(data, "reason", reason);
    event_raise("wifi.lost", message, data);
}

// wifi.back after an outage, ip_changed when the address isn't the last one.
void report_connected(const esp_ip4_addr_t &ip)
{
    char message[64];
    if (s_lost_at != 0) {
        const int64_t down = (esp_timer_get_time() - s_lost_at) / 1000000;
        s_lost_at = 0;
        snprintf(message, sizeof message, "Wi-Fi back after %lld s", static_cast<long long>(down));
        cJSON *data = cJSON_CreateObject();
        cJSON_AddNumberToObject(data, "down_seconds", static_cast<double>(down));
        event_raise("wifi.back", message, data);
    }
    if (s_last_ip != 0 && s_last_ip != ip.addr) {
        esp_ip4_addr_t from = {};
        from.addr = s_last_ip;
        const std::string from_text = ip_string(from);
        const std::string to_text = ip_string(ip);
        snprintf(message, sizeof message, "IP address %s, was %s", to_text.c_str(), from_text.c_str());
        cJSON *data = cJSON_CreateObject();
        cJSON_AddStringToObject(data, "from", from_text.c_str());
        cJSON_AddStringToObject(data, "to", to_text.c_str());
        event_raise("ip_changed", message, data);
    }
    s_last_ip = ip.addr;
}

void retry_connect(void *)
{
    if (!s_setup_mode) {
        esp_wifi_connect();
    }
}

void on_wifi_event(void *, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (!s_setup_mode) {
            esp_wifi_connect();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        if (s_setup_mode) {
            return;
        }
        const auto *event = static_cast<const wifi_event_sta_disconnected_t *>(data);
        s_last_reason = event->reason;
        if (s_ever_connected) {
            ESP_LOGW(TAG, "connection lost (reason %d), retrying in 5 s", event->reason);
            report_lost(event->reason);
            esp_timer_start_once(s_retry_timer, kReconnectDelayUs);
        } else if (++s_attempts < kBootAttempts) {
            ESP_LOGW(TAG, "couldn't connect (reason %d), attempt %d of %d", event->reason,
                     s_attempts.load(), kBootAttempts);
            esp_timer_start_once(s_retry_timer, kRetryDelayUs);
        } else {
            xEventGroupSetBits(s_events, kGaveUp);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const auto *event = static_cast<const ip_event_got_ip_t *>(data);
        ESP_LOGI(TAG, "connected, IP " IPSTR, IP2STR(&event->ip_info.ip));
        report_connected(event->ip_info.ip);
        s_ever_connected = true;
        s_attempts = 0;
        xEventGroupSetBits(s_events, kGotIp);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        ESP_LOGI(TAG, "a device joined the setup network");
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STADISCONNECTED) {
        ESP_LOGI(TAG, "a device left the setup network");
    }
}

// With rollback enabled, a freshly installed firmware must say it works,
// otherwise the bootloader returns to the previous one on the next reset.
// Reaching a working network (or the setup portal) is our proof.
void confirm_firmware()
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(running, &state) == ESP_OK && state == ESP_OTA_IMG_PENDING_VERIFY) {
        ESP_ERROR_CHECK(esp_ota_mark_app_valid_cancel_rollback());
        ESP_LOGI(TAG, "new firmware confirmed, rollback cancelled");
    }
}

void start_mdns()
{
    if (mdns_init() != ESP_OK) {
        ESP_LOGW(TAG, "mDNS failed to start; use the IP address instead");
        return;
    }
    mdns_hostname_set(CONFIG_NET_HOSTNAME);
    mdns_instance_name_set(sysmaker::app().name);
    mdns_service_add(nullptr, "_http", "_tcp", 80, nullptr, 0);
    ESP_LOGI(TAG, "page: http://%s.local", CONFIG_NET_HOSTNAME);
}

// Restarts the board when setup mode has sat unused for a while, so a saved
// network that was only temporarily down gets another try.
void setup_idle_check(void *)
{
    static int idle_minutes = 0;
    wifi_sta_list_t clients = {};
    if ((esp_wifi_ap_get_sta_list(&clients) == ESP_OK && clients.num > 0) || bluetooth_connections() > 0) {
        idle_minutes = 0;
        return;
    }
    if (++idle_minutes >= CONFIG_NET_SETUP_TIMEOUT_MIN) {
        ESP_LOGI(TAG, "setup mode unused for %d min, restarting to retry the saved network", idle_minutes);
        restart_board("setup timeout");
    }
}

void start_setup_mode(const std::string &failure, bool has_saved_network)
{
    s_setup_mode = true;
    esp_timer_stop(s_retry_timer);
    esp_wifi_disconnect();

    const std::string name = setup_network_name();
    const char *ssid = name.c_str();

    wifi_config_t ap = {};
    const size_t ssid_len = std::min(name.size(), sizeof ap.ap.ssid);
    memcpy(ap.ap.ssid, ssid, ssid_len);
    ap.ap.ssid_len = static_cast<uint8_t>(ssid_len);
    ap.ap.max_connection = 4;

    const char *password = CONFIG_NET_AP_PASSWORD;
    const size_t password_len = strlen(password);
    if (password_len >= 8 && password_len <= 63) {
        memcpy(ap.ap.password, password, password_len);
        ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
    } else {
        if (password_len > 0) {
            ESP_LOGW(TAG, "setup network password must be 8-63 characters; using an open network");
        }
        password = "";
        ap.ap.authmode = WIFI_AUTH_OPEN;
    }

    // APSTA keeps the station side available for scanning networks.
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
    if (!s_wifi_started) {
        ESP_ERROR_CHECK(esp_wifi_start());
        s_wifi_started = true;
    }

    // The portal logs the page address once it has set the network up.
    if (password[0] != '\0') {
        ESP_LOGI(TAG, "SETUP MODE: join Wi-Fi \"%s\" (password \"%s\")", ssid, password);
    } else {
        ESP_LOGI(TAG, "SETUP MODE: join Wi-Fi \"%s\" (open)", ssid);
    }

    confirm_firmware();
    portal_start(failure);
    // After the portal: Bluetooth hands its setup requests to it.
    bluetooth_setup_mode(has_saved_network);

    if (has_saved_network) {
        esp_timer_create_args_t args = {};
        args.callback = setup_idle_check;
        args.name = "setup_idle";
        esp_timer_handle_t timer = nullptr;
        ESP_ERROR_CHECK(esp_timer_create(&args, &timer));
        ESP_ERROR_CHECK(esp_timer_start_periodic(timer, 60LL * 1000 * 1000));
    }
}

void reset_button_task(void *)
{
    const auto pin = static_cast<gpio_num_t>(CONFIG_NET_RESET_GPIO);
    gpio_config_t io = {};
    io.pin_bit_mask = 1ULL << pin;
    io.mode = GPIO_MODE_INPUT;
    io.pull_up_en = GPIO_PULLUP_ENABLE;
    ESP_ERROR_CHECK(gpio_config(&io));

    int held_ms = 0;
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(kButtonPollMs));
        if (gpio_get_level(pin) != 0) {
            // Released: a short press opens Bluetooth pairing.
            if (held_ms >= kShortPressMinMs && held_ms < kShortPressMaxMs) {
                bluetooth_open_pairing();
            }
            held_ms = 0;
            continue;
        }
        held_ms += kButtonPollMs;
        if (held_ms == kShortPressMaxMs) {
            ESP_LOGI(TAG, "keep holding the button to forget Wi-Fi");
        }
        if (held_ms >= kResetHoldMs) {
            ESP_LOGW(TAG, "forgetting the saved Wi-Fi network");
            event_raise_after_restart("button.wifi_reset", "BOOT held for 5 s: Wi-Fi network forgotten");
            factory_wifi_erase();
            // The station settings go last, once the board has said goodbye
            // over that network.
            restart_board("wifi reset", [] { esp_wifi_restore(); });
        }
    }
}

}  // namespace

std::string setup_network_name()
{
    uint8_t mac[6] = {};
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP));
    char name[33];
    snprintf(name, sizeof name, "%s-%02X%02X", CONFIG_NET_AP_SSID_PREFIX, mac[4], mac[5]);
    return name;
}

bool net_wifi_saved()
{
    return s_wifi_saved;
}

void net_start()
{
    s_events = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_t *sta = esp_netif_create_default_wifi_sta();
    esp_netif_create_default_wifi_ap();
    ESP_ERROR_CHECK(esp_netif_set_hostname(sta, CONFIG_NET_HOSTNAME));

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, nullptr, nullptr));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi_event, nullptr, nullptr));

    esp_timer_create_args_t retry = {};
    retry.callback = retry_connect;
    retry.name = "wifi_retry";
    ESP_ERROR_CHECK(esp_timer_create(&retry, &s_retry_timer));

    xTaskCreate(reset_button_task, "reset_btn", 3072, nullptr, 2, nullptr);

    // The Wi-Fi driver keeps the station settings in NVS.
    wifi_config_t saved = {};
    ESP_ERROR_CHECK(esp_wifi_get_config(WIFI_IF_STA, &saved));
    std::string ssid = ssid_string(saved.sta.ssid, sizeof saved.sta.ssid);
    s_wifi_saved = !ssid.empty();
    std::string factory_password;
    if (ssid.empty() && factory_wifi_get(ssid, factory_password)) {
        // The factory network, for this boot only: it is never saved as the
        // board's network, and the setup page erases it.
        ESP_LOGI(TAG, "no saved Wi-Fi network; using the factory network");
        ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
        wifi_config_t factory = {};
        memcpy(factory.sta.ssid, ssid.data(), std::min(ssid.size(), sizeof factory.sta.ssid));
        memcpy(factory.sta.password, factory_password.data(), std::min(factory_password.size(), sizeof factory.sta.password));
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &factory));
    }
    if (ssid.empty()) {
        ESP_LOGI(TAG, "no saved Wi-Fi network");
        start_setup_mode("", false);
        return;
    }

    ESP_LOGI(TAG, "connecting to \"%s\"", ssid.c_str());
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
    s_wifi_started = true;

    const EventBits_t bits = xEventGroupWaitBits(s_events, kGotIp | kGaveUp, pdFALSE, pdFALSE,
                                                 pdMS_TO_TICKS(kBootTimeoutMs));
    if (bits & kGotIp) {
        confirm_firmware();
        board_clock_start();  // SNTP, for the time on events
        start_mdns();
        web_start();
        mqtt_link_start();  // reconnects by itself whenever Wi-Fi comes back
        return;
    }
    ESP_LOGW(TAG, "giving up on \"%s\", opening setup mode", ssid.c_str());
    start_setup_mode("Couldn't connect to \"" + ssid + "\": " + reason_text(s_last_reason), true);
}
