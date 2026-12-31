// ESP-IDF port: Wi-Fi station and setup network, SNTP, mDNS and the captive
// DNS of the setup network. The connection logic itself is in core/net.cpp.
#include "port_esp/esp_port.h"

#if defined(ESP_PLATFORM)

#include <algorithm>
#include <cerrno>
#include <cstring>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "mdns.h"

namespace sysmaker::esp {

namespace {

// Tolerates "already done": on Arduino the core may have set these up.
void check_init(esp_err_t err)
{
    if (err != ESP_ERR_INVALID_STATE) {
        ESP_ERROR_CHECK(err);
    }
}

class EspWifi : public port::Wifi {
public:
    bool init(const std::string &hostname, port::WifiEvents *events) override
    {
        events_ = events;
        check_init(esp_netif_init());
        check_init(esp_event_loop_create_default());
        sta_ = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        if (sta_ == nullptr) {
            sta_ = esp_netif_create_default_wifi_sta();
        }
        ap_ = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
        if (ap_ == nullptr) {
            ap_ = esp_netif_create_default_wifi_ap();
        }
        ESP_ERROR_CHECK(esp_netif_set_hostname(sta_, hostname.c_str()));

        wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
        ESP_ERROR_CHECK(esp_wifi_init(&init));
        ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, this, nullptr));
        ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, this, nullptr));
        return true;
    }

    std::string saved_ssid() override
    {
        wifi_config_t saved = {};
        ESP_ERROR_CHECK(esp_wifi_get_config(WIFI_IF_STA, &saved));
        return text(saved.sta.ssid, sizeof saved.sta.ssid);
    }

    bool use_temporary(const std::string &ssid, const std::string &password) override
    {
        ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
        wifi_config_t config = {};
        memcpy(config.sta.ssid, ssid.data(), std::min(ssid.size(), sizeof config.sta.ssid));
        memcpy(config.sta.password, password.data(), std::min(password.size(), sizeof config.sta.password));
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &config));
        return true;
    }

    bool start_station() override
    {
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
        ESP_ERROR_CHECK(esp_wifi_start());
        started_ = true;
        return true;
    }

    void connect() override { esp_wifi_connect(); }
    void disconnect() override { esp_wifi_disconnect(); }

    bool start_setup_network(const std::string &ssid, const std::string &password, uint32_t ip) override
    {
        wifi_config_t ap = {};
        const size_t ssid_len = std::min(ssid.size(), sizeof ap.ap.ssid);
        memcpy(ap.ap.ssid, ssid.data(), ssid_len);
        ap.ap.ssid_len = static_cast<uint8_t>(ssid_len);
        ap.ap.max_connection = 4;
        if (!password.empty()) {
            memcpy(ap.ap.password, password.data(), std::min(password.size(), sizeof ap.ap.password - 1));
            ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
        } else {
            ap.ap.authmode = WIFI_AUTH_OPEN;
        }

        // APSTA keeps the station side available for scanning networks.
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
        if (!started_) {
            ESP_ERROR_CHECK(esp_wifi_start());
            started_ = true;
        }

        // The setup network uses 4.3.2.1 instead of the default 192.168.4.1.
        // Android 11+ treats a connectivity-check host that resolves to a
        // private address as "no internet" and skips its HTTP check, so it
        // would never notice the portal. The setup network has no internet
        // anyway, so a public address hides nothing.
        esp_netif_ip_info_t info = {};
        info.ip.addr = ip;
        info.gw.addr = ip;
        IP4_ADDR(&info.netmask, 255, 255, 255, 0);
        esp_netif_dhcps_stop(ap_);
        ESP_ERROR_CHECK(esp_netif_set_ip_info(ap_, &info));
        ESP_ERROR_CHECK(esp_netif_dhcps_start(ap_));
        return true;
    }

    std::vector<port::WifiNetwork> scan() override
    {
        std::vector<port::WifiNetwork> networks;
        wifi_scan_config_t config = {};
        const esp_err_t err = esp_wifi_scan_start(&config, true);
        if (err != ESP_OK) {
            ESP_LOGW("portal", "scan failed: %s", esp_err_to_name(err));
            return networks;
        }
        uint16_t count = 0;
        esp_wifi_scan_get_ap_num(&count);
        std::vector<wifi_ap_record_t> records(count);
        if (count > 0) {
            esp_wifi_scan_get_ap_records(&count, records.data());
            records.resize(count);
        } else {
            esp_wifi_clear_ap_list();
        }
        networks.reserve(records.size());
        for (const wifi_ap_record_t &r : records) {
            networks.push_back({text(r.ssid, sizeof r.ssid), r.rssi, r.authmode == WIFI_AUTH_OPEN});
        }
        return networks;
    }

    std::string save(const std::string &ssid, const std::string &password) override
    {
        wifi_config_t config = {};
        memcpy(config.sta.ssid, ssid.data(), std::min(ssid.size(), sizeof config.sta.ssid));
        memcpy(config.sta.password, password.data(), std::min(password.size(), sizeof config.sta.password));
        // Never fall back to a weaker network with the same name.
        config.sta.threshold.authmode = password.empty() ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;
        config.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
        config.sta.pmf_cfg.capable = true;
        esp_wifi_set_storage(WIFI_STORAGE_FLASH);
        const esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &config);
        return err == ESP_OK ? std::string() : std::string(esp_err_to_name(err));
    }

    void forget() override { esp_wifi_restore(); }

    std::optional<int> rssi() override
    {
        wifi_ap_record_t ap = {};
        if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) {
            return std::nullopt;
        }
        return ap.rssi;
    }

    std::string ssid() override
    {
        wifi_ap_record_t ap = {};
        if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) {
            return {};
        }
        return text(ap.ssid, sizeof ap.ssid);
    }

    uint32_t ip() override
    {
        esp_netif_ip_info_t info = {};
        if (sta_ == nullptr || esp_netif_get_ip_info(sta_, &info) != ESP_OK) {
            return 0;
        }
        return info.ip.addr;
    }

    int setup_clients() override
    {
        wifi_sta_list_t clients = {};
        return esp_wifi_ap_get_sta_list(&clients) == ESP_OK ? clients.num : 0;
    }

    port::WifiFailure failure(int reason) override
    {
        switch (reason) {
        case WIFI_REASON_NO_AP_FOUND:
        case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
        case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
        case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
            return port::WifiFailure::NotFound;
        case WIFI_REASON_AUTH_FAIL:
        case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
        case WIFI_REASON_HANDSHAKE_TIMEOUT:
            return port::WifiFailure::PasswordRejected;
        default:
            return port::WifiFailure::Other;
        }
    }

    std::array<uint8_t, 6> mac(bool setup_network) override
    {
        std::array<uint8_t, 6> mac{};
        ESP_ERROR_CHECK(esp_read_mac(mac.data(), setup_network ? ESP_MAC_WIFI_SOFTAP : ESP_MAC_WIFI_STA));
        return mac;
    }

    void start_sntp(const char *server) override
    {
        if (sntp_started_) {
            return;
        }
        sntp_started_ = true;
        esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG(server);
        config.wait_for_sync = false;
        config.sync_cb = [](struct timeval *) {
            static bool logged = false;
            if (!logged) {
                logged = true;
                ESP_LOGI("events", "clock set by SNTP");
            }
        };
        const esp_err_t err = esp_netif_sntp_init(&config);
        if (err != ESP_OK) {
            ESP_LOGW("events", "SNTP didn't start (%s); events go without a time", esp_err_to_name(err));
        }
    }

    bool start_mdns(const std::string &hostname, const std::string &instance) override
    {
        if (mdns_init() != ESP_OK) {
            return false;
        }
        mdns_hostname_set(hostname.c_str());
        mdns_instance_name_set(instance.c_str());
        mdns_service_add(nullptr, "_http", "_tcp", 80, nullptr, 0);
        return true;
    }

    bool start_dns(DnsAnswer answer) override
    {
        dns_answer_ = std::move(answer);
        return xTaskCreate(dns_task, "captive_dns", 3072, this, 5, nullptr) == pdPASS;
    }

private:
    static std::string text(const uint8_t *raw, size_t max)
    {
        const auto *chars = reinterpret_cast<const char *>(raw);
        return std::string(chars, strnlen(chars, max));
    }

    static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
    {
        port::WifiEvents *events = static_cast<EspWifi *>(arg)->events_;
        if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
            events->on_station_started();
        } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
            events->on_disconnected(static_cast<const wifi_event_sta_disconnected_t *>(data)->reason);
        } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
            events->on_got_ip(static_cast<const ip_event_got_ip_t *>(data)->ip_info.ip.addr);
        } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
            events->on_setup_client(true);
        } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STADISCONNECTED) {
            events->on_setup_client(false);
        }
    }

    static void dns_task(void *arg)
    {
        auto *self = static_cast<EspWifi *>(arg);
        constexpr const char *TAG = "dns";
        const int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (sock < 0) {
            ESP_LOGE(TAG, "socket failed: errno %d", errno);
            vTaskDelete(nullptr);
            return;
        }
        sockaddr_in addr = {};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(53);
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(sock, reinterpret_cast<sockaddr *>(&addr), sizeof addr) < 0) {
            ESP_LOGE(TAG, "bind to port 53 failed: errno %d", errno);
            close(sock);
            vTaskDelete(nullptr);
            return;
        }
        ESP_LOGI(TAG, "answering lookups on port 53");

        static uint8_t query[512];
        static uint8_t reply[512];
        while (true) {
            sockaddr_in from = {};
            socklen_t from_len = sizeof from;
            const int len = recvfrom(sock, query, sizeof query, 0, reinterpret_cast<sockaddr *>(&from), &from_len);
            if (len <= 0) {
                vTaskDelay(pdMS_TO_TICKS(50));
                continue;
            }
            const size_t n = self->dns_answer_(query, static_cast<size_t>(len), reply, sizeof reply);
            if (n > 0) {
                sendto(sock, reply, n, 0, reinterpret_cast<sockaddr *>(&from), from_len);
            }
        }
    }

    port::WifiEvents *events_ = nullptr;
    esp_netif_t *sta_ = nullptr;
    esp_netif_t *ap_ = nullptr;
    bool started_ = false;
    bool sntp_started_ = false;
    DnsAnswer dns_answer_;
};

}  // namespace

port::Wifi *wifi()
{
    static EspWifi wifi;
    return &wifi;
}

}  // namespace sysmaker::esp

#endif  // ESP_PLATFORM
