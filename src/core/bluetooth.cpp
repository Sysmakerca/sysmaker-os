// Bluetooth: phones paired with the board control it without any account. The
// board advertises as setup_network_name() with one GATT service,
// 6e5a0001-7b1c-4a5e-9f2d-53594d4b5253 (the port builds it):
//   info     6e5a0002-…  read: the board's info JSON (device_info.cpp), as /api/v1/info
//   state    6e5a0003-…  read + notify: the device's state JSON
//   command  6e5a0004-…  write with response: {"name":"display","payload":{…}} or
//                        {"name":"identify"}, run by command_run; device
//                        commands and identify only
//   setup    6e5a0005-…  write with response, read, notify: in setup mode, the
//                        setup network's API ({"op":"info"|"claim"|"networks"|
//                        "wifi", …}, portal.cpp); write a request, then read its
//                        answer once an (empty) notification says it's ready
// Every characteristic needs an encrypted link with a bonded phone: LE Secure
// Connections, "just works". New phones pair only within 2 minutes of a short
// BOOT press, which also runs the device's identify handler, or while the
// board is in setup mode; otherwise pairing is refused. The portal can turn
// Bluetooth off (cmd/config) and forget every phone (cmd/bluetooth_forget).
// With Bluetooth off, a board in setup mode with no saved network (new, or
// reset) still offers setup, and only setup.
//
// Everything that touches the stack runs on the Bluetooth host's task: the
// port's callbacks, and the work other tasks post to it. Pairing outside the
// window is refused by the stack itself (allow_pairing(false)); a pairing that
// still completes outside it is undone, and a link that never gets secure is
// dropped after a minute.
#include <algorithm>

#include "core/internal.h"

namespace sysmaker::core {

namespace {

constexpr const char *TAG = "bluetooth";
constexpr uint32_t kPairingWindowMs = 2 * 60 * 1000;
// A pairing that started just before the window closed may finish after it.
constexpr int64_t kPairingGraceUs = 30LL * 1000 * 1000;
constexpr uint32_t kGuardEveryMs = 10 * 1000;
// A link that hasn't become encrypted and bonded by then is dropped, so
// strangers can't hold the connection slots.
constexpr int64_t kInsecureLinkUs = 60LL * 1000 * 1000;
constexpr size_t kMaxCommand = 512;

// ATT errors.
constexpr int kAttInsufficientAuthen = 0x05;
constexpr int kAttInsufficientAuthor = 0x08;
constexpr int kAttInvalidLength = 0x0d;
constexpr int kAttUnlikely = 0x0e;
// ATT application errors of the command characteristic.
constexpr int kErrNotACommand = 0x80;  // not {"name": "…"}
constexpr int kErrNotAllowed = 0x81;   // portal-only
constexpr int kErrUnknown = 0x82;      // the device doesn't know it
// ATT application error of the setup characteristic: a request is still running.
constexpr int kErrBusy = 0x83;

constexpr int kWindowTimer = 0;
constexpr int kGuardTimer = 1;

constexpr uint16_t kNoLink = 0xFFFF;

struct Link {
    uint16_t handle = kNoLink;
    uint32_t generation = 0;        // tells this connection from a later one on the same handle
    int64_t since = 0;              // connected at (µs)
    bool subscribed = false;        // to state notifications
    bool setup_subscribed = false;  // to setup answers
    bool setup_busy = false;        // a setup request is running on the portal's task
    std::string setup_answer;       // the last one's answer
};

// Other tasks only read these.
std::atomic<bool> s_running{false};  // the host task runs: work can be posted
std::atomic<int> s_bonds{0};
std::atomic<int> s_connections{0};
std::atomic<bool> s_setup_wifi_saved{false};  // bluetooth_setup_mode's argument

// Only the host task touches the rest (after bluetooth_start).
std::string s_name;
bool s_synced = false;
bool s_on = false;  // the portal's setting, as last applied
// In setup mode with setup over Bluetooth: pairing stays open, and the setup
// characteristic answers (even with Bluetooth off, on a board with no saved
// network).
bool s_setup = false;
int64_t s_window_until = 0;  // the pairing window's end (µs); 0: never opened
uint32_t s_generation = 0;
std::vector<Link> s_links;

port::Ble &ble()
{
    return *P().ble;
}

void post(std::function<void()> work)
{
    if (s_running) {
        ble().post(std::move(work));
    }
}

bool window_open()
{
    return s_setup || uptime_us() < s_window_until;
}

// Phones may connect: Bluetooth is on, or the board offers setup over it.
bool active()
{
    return s_on || s_setup;
}

Link *find_link(uint16_t handle)
{
    for (Link &link : s_links) {
        if (link.handle == handle) {
            return &link;
        }
    }
    return nullptr;
}

void drop_all()
{
    for (const Link &link : s_links) {
        if (link.handle != kNoLink) {
            ble().drop(link.handle);
        }
    }
}

void count_bonds()
{
    const int count = ble().bonds();
    if (count >= 0) {
        s_bonds = count;
    }
}

// (Re)starts advertising when Bluetooth is on: quicker to find while the
// pairing window is open, easier on the radio (shared with Wi-Fi) otherwise.
void advertise()
{
    if (!s_synced) {
        return;
    }
    ble().advertise(active(), window_open());
}

// {"name":"display","payload":{…}} or {"name":"identify"}.
int run_command(std::string_view text)
{
    if (text.empty() || text.size() > kMaxCommand) {
        return kAttInvalidLength;
    }
    cJSON *json = cJSON_ParseWithLength(text.data(), text.size());
    const cJSON *name = cJSON_GetObjectItemCaseSensitive(json, "name");
    if (!cJSON_IsString(name) || name->valuestring[0] == '\0') {
        cJSON_Delete(json);
        return kErrNotACommand;
    }
    const cJSON *payload = cJSON_GetObjectItemCaseSensitive(json, "payload");
    char *payload_text = payload != nullptr ? cJSON_PrintUnformatted(payload) : nullptr;
    const CommandResult result =
        command_run(Source::Bluetooth, name->valuestring, payload_text != nullptr ? payload_text : "", false);
    cJSON_free(payload_text);
    cJSON_Delete(json);
    switch (result) {
    case CommandResult::Done: return 0;
    case CommandResult::NotAllowed: return kErrNotAllowed;
    default: return kErrUnknown;
    }
}

// Notifies a phone that asked for setup answers that one is ready: the
// answer itself when it fits the link's MTU, else empty (read it).
void notify_setup(const Link &link)
{
    if (!link.setup_subscribed) {
        return;
    }
    const uint16_t mtu = ble().mtu(link.handle);
    const bool fits = mtu > 3 && link.setup_answer.size() <= static_cast<size_t>(mtu - 3);
    ble().notify(link.handle, port::BleCharacteristic::Setup,
                 fits ? std::string_view(link.setup_answer) : std::string_view());
}

// Setup answers, back from the portal's task: to their link, if still there.
void on_answer(uint32_t generation, std::string answer)
{
    for (Link &link : s_links) {
        if (link.handle != kNoLink && link.generation == generation) {
            link.setup_busy = false;
            link.setup_answer = std::move(answer);
            notify_setup(link);
            return;
        }
    }  // else that phone has gone
}

// A setup request: runs on the portal's task; its answer comes back to
// on_answer on the host task.
int run_setup(Link &link, std::string_view text)
{
    if (text.empty() || text.size() > kMaxCommand) {
        return kAttInvalidLength;
    }
    if (link.setup_busy) {
        return kErrBusy;
    }
    const uint32_t generation = link.generation;
    link.setup_answer.clear();
    link.setup_busy = true;
    const bool queued = s_setup && portal_setup_request(std::string(text), [generation](std::string answer) {
        post([generation, answer = std::move(answer)]() mutable { on_answer(generation, std::move(answer)); });
    });
    if (!queued) {
        link.setup_busy = false;
        link.setup_answer =
            R"({"error":"The device isn't in setup mode. Hold its button for 5 seconds, then try again.","code":"not_setup"})";
        notify_setup(link);
    }
    return 0;
}

void close_window()
{
    ble().stop_timer(kWindowTimer);
    if (uptime_us() < s_window_until) {
        s_window_until = uptime_us();
    }
    if (!s_setup) {
        ble().allow_pairing(false);  // setup mode keeps pairing open
    }
}

void on_state()
{
    if (!s_on) {
        return;  // Bluetooth off: a phone there for setup gets no state
    }
    std::string state;
    for (const Link &link : s_links) {
        if (link.handle == kNoLink || !link.subscribed || !ble().secure(link.handle)) {
            continue;
        }
        if (state.empty()) {
            state = device_state_json();
        }
        // A state that doesn't fit the link's MTU goes as an empty
        // notification: the phone reads the characteristic instead.
        const uint16_t mtu = ble().mtu(link.handle);
        const bool fits = mtu > 3 && state.size() <= static_cast<size_t>(mtu - 3);
        ble().notify(link.handle, port::BleCharacteristic::State, fits ? std::string_view(state) : std::string_view());
    }
}

void on_settings()
{
    const bool on = board_config_get().bluetooth_enabled;
    if (on == s_on) {
        return;
    }
    s_on = on;
    SM_LOGI(TAG, "Bluetooth %s", on ? "on" : "off (portal setting)");
    if (!active()) {
        close_window();
        drop_all();
    }
    advertise();
}

void on_setup()
{
    if (!s_on && s_setup_wifi_saved) {
        SM_LOGI(TAG, "setup mode; Bluetooth is off (portal setting): setup over the setup network only");
        return;
    }
    s_setup = true;
    ble().stop_timer(kWindowTimer);
    ble().allow_pairing(true);
    SM_LOGI(TAG, "setup mode: pairing open, setup over Bluetooth as \"%s\"", s_name.c_str());
    advertise();
}

void on_pairing()
{
    if (!s_on) {
        SM_LOGW(TAG, "Bluetooth is off (portal setting): no pairing");
        return;
    }
    s_window_until = uptime_us() + kPairingWindowMs * 1000LL;
    ble().allow_pairing(true);
    ble().start_timer(kWindowTimer, kPairingWindowMs);
    SM_LOGI(TAG, "pairing open for 2 minutes: pair with \"%s\" on the phone", s_name.c_str());
    advertise();
    if (registry().identify) {
        registry().identify();
    }
}

void on_forget()
{
    const int count = ble().forget_all();
    drop_all();
    count_bonds();
    SM_LOGI(TAG, "forgot %d paired phone(s)", count);
    cJSON *data = cJSON_CreateObject();
    cJSON_AddNumberToObject(data, "removed", count);
    event_raise("bluetooth.forgotten", "Every paired phone forgotten", data);
}

class Events : public port::BleEvents {
public:
    void on_ready() override
    {
        s_synced = true;
        count_bonds();
        advertise();
        SM_LOGI(TAG, "\"%s\", %s, %d paired phone(s)", s_name.c_str(), s_on ? "advertising" : "off (portal setting)",
                s_bonds.load());
    }

    void on_reset(int reason) override
    {
        s_synced = false;
        SM_LOGW(TAG, "the Bluetooth stack reset (%d)", reason);
    }

    void on_advertising_done() override
    {
        advertise();
    }

    void on_connect(uint16_t handle) override
    {
        if (!active()) {
            ble().drop(handle);
        } else {
            for (Link &link : s_links) {
                if (link.handle == kNoLink) {
                    link = Link{};
                    link.handle = handle;
                    link.generation = ++s_generation;
                    link.since = uptime_us();
                    s_connections++;
                    break;
                }
            }
            ble().start_timer(kGuardTimer, kGuardEveryMs);
        }
        advertise();  // for the next phone
    }

    void on_disconnect(uint16_t handle) override
    {
        Link *link = find_link(handle);
        if (link != nullptr) {
            *link = Link{};
            s_connections--;
        }
        advertise();
    }

    void on_encrypted(uint16_t handle, int status, const port::BleEncryption &encryption) override
    {
        if (status != 0) {
            // E.g. the phone kept a bond the board has forgotten: forget the
            // board on the phone, then pair again.
            SM_LOGW(TAG, "a phone's link didn't get encrypted (%d)", status);
            return;
        }
        if (!encryption.bonded) {
            SM_LOGW(TAG, "a phone paired without bonding; dropping it");
            ble().drop(handle);
            return;
        }
        // LE Secure Connections only (not the stack's own "SC only" mode: that
        // wants a MITM-protected key for every encrypted attribute, which "just
        // works" never gives).
        if (!encryption.bond_found) {
            SM_LOGW(TAG, "no bond record for an encrypted link");
        } else if (!encryption.secure_connections) {
            SM_LOGW(TAG, "a phone paired without LE Secure Connections; forgetting it");
            ble().unpair(handle);
            count_bonds();
            return;
        }
        if (!encryption.new_bond) {
            return;  // a paired phone, back
        }
        if (!s_setup && (s_window_until == 0 || uptime_us() >= s_window_until + kPairingGraceUs)) {
            SM_LOGW(TAG, "a phone paired outside the pairing window; forgetting it");
            ble().unpair(handle);
            count_bonds();
            return;
        }
        count_bonds();
        SM_LOGI(TAG, "a phone paired (%d paired)", s_bonds.load());
        cJSON *data = cJSON_CreateObject();
        cJSON_AddNumberToObject(data, "paired", s_bonds);
        event_raise("bluetooth.paired", "A phone paired over Bluetooth", data);
    }

    bool on_repeat_pairing(uint16_t handle) override
    {
        // A phone that lost its bond pairs again: only in the window.
        if (!window_open()) {
            return false;
        }
        ble().forget_peer(handle);
        return true;
    }

    void on_subscribe(uint16_t handle, port::BleCharacteristic characteristic, bool on) override
    {
        if (Link *link = find_link(handle); link != nullptr) {
            if (characteristic == port::BleCharacteristic::State) {
                link->subscribed = on;
            } else if (characteristic == port::BleCharacteristic::Setup) {
                link->setup_subscribed = on;
            }
        }
    }

    int on_read(uint16_t handle, port::BleCharacteristic characteristic, std::string &out) override
    {
        if (!ble().secure(handle)) {
            return kAttInsufficientAuthen;
        }
        if (characteristic == port::BleCharacteristic::Setup) {
            Link *link = find_link(handle);
            if (link == nullptr) {
                return kAttUnlikely;
            }
            out = link->setup_busy ? R"({"pending":true})" : (link->setup_answer.empty() ? "{}" : link->setup_answer);
            return 0;
        }
        if (!s_on) {
            return kAttInsufficientAuthor;  // Bluetooth off: setup only
        }
        if (characteristic == port::BleCharacteristic::Info) {
            out = device_info_json();
            return 0;
        }
        if (characteristic == port::BleCharacteristic::State) {
            out = device_state_json();
            return 0;
        }
        return kAttUnlikely;
    }

    int on_write(uint16_t handle, port::BleCharacteristic characteristic, std::string_view data) override
    {
        if (!ble().secure(handle)) {
            return kAttInsufficientAuthen;
        }
        if (characteristic == port::BleCharacteristic::Setup) {
            Link *link = find_link(handle);
            return link != nullptr ? run_setup(*link, data) : kAttUnlikely;
        }
        if (!s_on) {
            return kAttInsufficientAuthor;  // Bluetooth off: setup only
        }
        return characteristic == port::BleCharacteristic::Command ? run_command(data) : kAttUnlikely;
    }

    void on_timer(int timer) override
    {
        if (timer == kWindowTimer) {
            close_window();
            SM_LOGI(TAG, "pairing closed");
            advertise();  // back to the slower interval
            return;
        }
        // The guard: drops links that stay insecure; runs every 10 s while
        // there are links.
        const int64_t now = uptime_us();
        bool any = false;
        for (Link &link : s_links) {
            if (link.handle == kNoLink) {
                continue;
            }
            any = true;
            if (!ble().secure(link.handle) && now - link.since >= kInsecureLinkUs) {
                SM_LOGI(TAG, "dropping a link that never paired");
                ble().drop(link.handle);
                link.since = now;  // once; the disconnect clears it
            }
        }
        if (any) {
            ble().start_timer(kGuardTimer, kGuardEveryMs);
        }
    }
};

Events s_events;

}  // namespace

void bluetooth_start()
{
    if (P().ble == nullptr) {
        return;
    }
    s_name = setup_network_name();
    s_on = board_config_get().bluetooth_enabled;
    s_links.assign(static_cast<size_t>(std::max(1, ble().max_links())), Link{});
    if (!ble().start(s_name, &s_events)) {
        return;  // the port said why
    }
    s_running = true;
}

void bluetooth_settings_changed()
{
    post(on_settings);
}

void bluetooth_open_pairing()
{
    if (P().ble == nullptr) {
        SM_LOGW(TAG, "this firmware has no Bluetooth");
        return;
    }
    if (!s_running) {
        SM_LOGW(TAG, "Bluetooth isn't running: no pairing");
        return;
    }
    SM_LOGI(TAG, "BOOT pressed: opening Bluetooth pairing");
    post(on_pairing);
}

void bluetooth_forget()
{
    if (!s_running) {
        SM_LOGW(TAG, "Bluetooth isn't running: can't forget its phones");
        return;
    }
    post(on_forget);
}

void bluetooth_state_changed()
{
    post(on_state);
}

void bluetooth_setup_mode(bool wifi_saved)
{
    s_setup_wifi_saved = wifi_saved;
    post(on_setup);
}

int bluetooth_connections()
{
    return s_connections;
}

bool bluetooth_enabled()
{
    return s_running && board_config_get().bluetooth_enabled;
}

int bluetooth_paired()
{
    return s_bonds;
}

}  // namespace sysmaker::core
