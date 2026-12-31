// Wi-Fi connection logic.
//
//   no saved network            -> setup mode (board's own network + setup page)
//   saved network, can't join   -> setup mode, page says why; reboots to retry
//                                  after Options::setup_timeout_minutes idle
//   joined once, then dropped   -> keeps retrying (router reboot), no setup mode
//   BOOT held for 5 s           -> forgets the network and restarts into setup
//   BOOT pressed (under 1 s)    -> opens Bluetooth pairing for 2 minutes
//
// It also tells the portal: wifi.lost {reason} and wifi.back {down_seconds}
// around a dropped connection, ip_changed {from, to} when the router hands out
// another address, and button.wifi_reset after a BOOT hold. Deliberate
// restarts go through restart_board (link.cpp). SNTP starts once the station
// has an address.
//
// A port without Wi-Fi (the host's) is on its network already: the board goes
// straight to the MQTT link.
#include <cstdio>

#include "core/internal.h"

namespace sysmaker::core {

namespace {

constexpr const char *TAG = "net";

constexpr int kBootAttempts = 4;            // tries before falling back to setup mode
constexpr uint32_t kBootTimeoutMs = 45 * 1000;  // overall limit for those tries
constexpr uint32_t kRetryDelayMs = 2 * 1000;
constexpr uint32_t kReconnectDelayMs = 5 * 1000;
constexpr int kResetHoldMs = 5000;
constexpr uint32_t kButtonPollMs = 50;
constexpr int kShortPressMinMs = 100;   // shorter is a bounce
constexpr int kShortPressMaxMs = 1000;  // from here on it's a hold
constexpr uint32_t kSetupIp = 0x01020304;  // 4.3.2.1, network byte order

std::unique_ptr<port::Signal> s_settled;  // got an IP address, or gave up
std::atomic<bool> s_got_ip{false};
std::atomic<bool> s_gave_up{false};
std::atomic<bool> s_setup_mode{false};
std::atomic<bool> s_ever_connected{false};
std::atomic<int> s_attempts{0};
std::atomic<int> s_last_reason{0};
std::atomic<bool> s_wifi_saved{false};
std::atomic<uint32_t> s_retry_timer{0};
bool s_wifi_started = false;  // only used from net_start's task
// Only the Wi-Fi events touch these.
int64_t s_lost_at = 0;   // when the connection dropped; 0 while connected
uint32_t s_last_ip = 0;  // the station's address, once it had one

std::string reason_text(int reason)
{
    if (reason == 0) {
        return "no address from the router (DHCP).";
    }
    switch (P().wifi->failure(reason)) {
    case port::WifiFailure::NotFound:
        return "network not found. It may be out of range, or 5 GHz only (this board needs 2.4 GHz).";
    case port::WifiFailure::PasswordRejected:
        return "the password was rejected.";
    case port::WifiFailure::Other:
    default:
        return "Wi-Fi error " + std::to_string(reason) + ".";
    }
}

// wifi.lost, once per outage.
void report_lost(int reason)
{
    if (s_lost_at != 0) {
        return;
    }
    s_lost_at = uptime_us();
    char message[48];
    snprintf(message, sizeof message, "Wi-Fi connection lost (reason %d)", reason);
    cJSON *data = cJSON_CreateObject();
    cJSON_AddNumberToObject(data, "reason", reason);
    event_raise("wifi.lost", message, data);
}

// wifi.back after an outage, ip_changed when the address isn't the last one.
void report_connected(uint32_t ip)
{
    char message[64];
    if (s_lost_at != 0) {
        const int64_t down = (uptime_us() - s_lost_at) / 1000000;
        s_lost_at = 0;
        snprintf(message, sizeof message, "Wi-Fi back after %lld s", static_cast<long long>(down));
        cJSON *data = cJSON_CreateObject();
        cJSON_AddNumberToObject(data, "down_seconds", static_cast<double>(down));
        event_raise("wifi.back", message, data);
    }
    if (s_last_ip != 0 && s_last_ip != ip) {
        const std::string from_text = ip_text(s_last_ip);
        const std::string to_text = ip_text(ip);
        snprintf(message, sizeof message, "IP address %s, was %s", to_text.c_str(), from_text.c_str());
        cJSON *data = cJSON_CreateObject();
        cJSON_AddStringToObject(data, "from", from_text.c_str());
        cJSON_AddStringToObject(data, "to", to_text.c_str());
        event_raise("ip_changed", message, data);
    }
    s_last_ip = ip;
}

void retry_later(uint32_t delay_ms)
{
    os_timers().cancel(s_retry_timer.exchange(0));
    s_retry_timer = os_timers().add(delay_ms, 0, [] {
        s_retry_timer = 0;
        if (!s_setup_mode) {
            P().wifi->connect();
        }
    });
}

class WifiEvents : public port::WifiEvents {
public:
    void on_station_started() override
    {
        if (!s_setup_mode) {
            P().wifi->connect();
        }
    }

    void on_disconnected(int reason) override
    {
        if (s_setup_mode) {
            return;
        }
        s_last_reason = reason;
        if (s_ever_connected) {
            SM_LOGW(TAG, "connection lost (reason %d), retrying in 5 s", reason);
            report_lost(reason);
            retry_later(kReconnectDelayMs);
        } else if (++s_attempts < kBootAttempts) {
            SM_LOGW(TAG, "couldn't connect (reason %d), attempt %d of %d", reason, s_attempts.load(), kBootAttempts);
            retry_later(kRetryDelayMs);
        } else {
            s_gave_up = true;
            s_settled->notify();
        }
    }

    void on_got_ip(uint32_t ip) override
    {
        SM_LOGI(TAG, "connected, IP %s", ip_text(ip).c_str());
        report_connected(ip);
        s_ever_connected = true;
        s_attempts = 0;
        s_got_ip = true;
        s_settled->notify();
    }

    void on_setup_client(bool joined) override
    {
        SM_LOGI(TAG, joined ? "a device joined the setup network" : "a device left the setup network");
    }
};

WifiEvents s_wifi_events;

// With rollback enabled, a freshly installed firmware must say it works,
// otherwise the bootloader returns to the previous one on the next reset.
// Reaching a working network (or the setup portal) is our proof.
void confirm_firmware()
{
    if (P().ota != nullptr && P().ota->confirm()) {
        SM_LOGI(TAG, "new firmware confirmed, rollback cancelled");
    }
}

void start_mdns()
{
    if (!P().wifi->start_mdns(options().hostname, registry().name)) {
        SM_LOGW(TAG, "mDNS failed to start; use the IP address instead");
        return;
    }
    SM_LOGI(TAG, "page: http://%s.local", options().hostname.c_str());
}

// Restarts the board when setup mode has sat unused for a while, so a saved
// network that was only temporarily down gets another try.
void setup_idle_check()
{
    static int idle_minutes = 0;
    if (P().wifi->setup_clients() > 0 || bluetooth_connections() > 0) {
        idle_minutes = 0;
        return;
    }
    if (++idle_minutes >= options().setup_timeout_minutes) {
        SM_LOGI(TAG, "setup mode unused for %d min, restarting to retry the saved network", idle_minutes);
        restart_board("setup timeout");
    }
}

void start_setup_mode(const std::string &failure, bool has_saved_network)
{
    s_setup_mode = true;
    os_timers().cancel(s_retry_timer.exchange(0));
    P().wifi->disconnect();

    const std::string ssid = setup_network_name();
    std::string password = options().setup_network_password;
    if (password.size() < 8 || password.size() > 63) {
        if (!password.empty()) {
            SM_LOGW(TAG, "setup network password must be 8-63 characters; using an open network");
        }
        password.clear();
    }

    // The station side stays on, for scanning networks.
    P().wifi->start_setup_network(ssid, password, kSetupIp);
    s_wifi_started = true;

    // The portal logs the page address once it has set the network up.
    if (!password.empty()) {
        SM_LOGI(TAG, "SETUP MODE: join Wi-Fi \"%s\" (password \"%s\")", ssid.c_str(), password.c_str());
    } else {
        SM_LOGI(TAG, "SETUP MODE: join Wi-Fi \"%s\" (open)", ssid.c_str());
    }

    confirm_firmware();
    portal_start(failure);
    // After the portal: Bluetooth hands its setup requests to it.
    bluetooth_setup_mode(has_saved_network);

    if (has_saved_network && options().setup_timeout_minutes > 0) {
        os_timers().add(60 * 1000, 60 * 1000, setup_idle_check);
    }
}

void forget_wifi()
{
    P().wifi->forget();
}

void reset_button_task(void *)
{
    const int pin = options().reset_button_gpio;
    port::hardware::gpio_input(pin, hw::Pull::Up);
    int held_ms = 0;
    while (true) {
        P().system->sleep_ms(kButtonPollMs);
        if (port::hardware::gpio_read(pin)) {
            // Released: a short press opens Bluetooth pairing.
            if (held_ms >= kShortPressMinMs && held_ms < kShortPressMaxMs) {
                bluetooth_open_pairing();
            }
            held_ms = 0;
            continue;
        }
        held_ms += kButtonPollMs;
        if (held_ms == kShortPressMaxMs) {
            SM_LOGI(TAG, "keep holding the button to forget Wi-Fi");
        }
        if (held_ms >= kResetHoldMs) {
            SM_LOGW(TAG, "forgetting the saved Wi-Fi network");
            event_raise_after_restart("button.wifi_reset", "BOOT held for 5 s: Wi-Fi network forgotten");
            factory_wifi_erase();
            // The station settings go last, once the board has said goodbye
            // over that network.
            restart_board("wifi reset", P().wifi != nullptr ? forget_wifi : nullptr);
        }
    }
}

void online()
{
    confirm_firmware();
    if (P().wifi != nullptr) {
        P().wifi->start_sntp("pool.ntp.org");  // for the time on events
        start_mdns();
    }
    web_start();
    link_start();  // reconnects by itself whenever Wi-Fi comes back
}

}  // namespace

std::string setup_network_name()
{
    const std::array<uint8_t, 6> mac = P().wifi != nullptr ? P().wifi->mac(true) : P().system->chip_mac();
    char name[33];
    snprintf(name, sizeof name, "%s-%02X%02X", options().setup_network_prefix.c_str(), mac[4], mac[5]);
    return name;
}

bool net_wifi_saved()
{
    return s_wifi_saved;
}

std::string net_ip_text()
{
    return ip_text(P().wifi != nullptr ? P().wifi->ip() : 0);
}

std::optional<int> net_rssi()
{
    return P().wifi != nullptr ? P().wifi->rssi() : std::nullopt;
}

std::string net_network_text()
{
    const std::optional<int> rssi = net_rssi();
    if (!rssi) {
        return "not connected";
    }
    return html_escape(P().wifi->ssid()) + " (" + std::to_string(*rssi) + " dBm)";
}

void net_start()
{
    s_settled = P().system->make_signal();

    if (port::hardware::available() && options().reset_button_gpio >= 0) {
        P().system->start_task("reset_btn", 3072, 2, reset_button_task, nullptr);
    }

    if (P().wifi == nullptr) {
        // On a network already (the host port).
        s_wifi_saved = true;
        online();
        return;
    }
    if (!P().wifi->init(options().hostname, &s_wifi_events)) {
        SM_LOGE(TAG, "Wi-Fi didn't start");
        return;
    }

    // The Wi-Fi driver keeps the station settings.
    std::string ssid = P().wifi->saved_ssid();
    s_wifi_saved = !ssid.empty();
    std::string factory_password;
    if (ssid.empty() && factory_wifi_get(ssid, factory_password)) {
        // The factory network, for this boot only: it is never saved as the
        // board's network, and the setup page erases it.
        SM_LOGI(TAG, "no saved Wi-Fi network; using the factory network");
        P().wifi->use_temporary(ssid, factory_password);
    }
    if (ssid.empty()) {
        SM_LOGI(TAG, "no saved Wi-Fi network");
        start_setup_mode("", false);
        return;
    }

    SM_LOGI(TAG, "connecting to \"%s\"", ssid.c_str());
    P().wifi->start_station();
    s_wifi_started = true;

    const int64_t deadline = uptime_us() + kBootTimeoutMs * 1000LL;
    while (!s_got_ip && !s_gave_up) {
        const int64_t left_ms = (deadline - uptime_us()) / 1000;
        if (left_ms <= 0) {
            break;
        }
        s_settled->wait(static_cast<uint32_t>(left_ms));
    }
    if (s_got_ip) {
        online();
        return;
    }
    SM_LOGW(TAG, "giving up on \"%s\", opening setup mode", ssid.c_str());
    start_setup_mode("Couldn't connect to \"" + ssid + "\": " + reason_text(s_last_reason), true);
}

}  // namespace sysmaker::core
