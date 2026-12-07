// Bluetooth (NimBLE), see bluetooth.h. Everything that touches the stack runs
// on the NimBLE host task: the GAP and GATT callbacks, and the events other
// tasks post to its queue (state changed, settings changed, open pairing,
// forget). Pairing outside the window is refused by the security manager
// itself (ble_hs_cfg.sm_sec_lvl 1); a pairing that still completes outside it
// is undone, and a link that never gets secure is dropped after a minute.
#include "bluetooth.h"

#include "esp_log.h"
#include "sdkconfig.h"

#if CONFIG_BT_NIMBLE_ENABLED

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "cJSON.h"
#include "esp_timer.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include "sysmaker/app.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "board_config.h"
#include "commands.h"
#include "device_info.h"
#include "net.h"
#include "portal.h"
#include "sysmaker/events.h"

extern "C" void ble_store_config_init(void);

namespace {

constexpr const char *TAG = "bluetooth";
constexpr uint32_t kPairingWindowMs = 2 * 60 * 1000;
// A pairing that started just before the window closed may finish after it.
constexpr int64_t kPairingGraceUs = 30LL * 1000 * 1000;
constexpr uint32_t kGuardEveryMs = 10 * 1000;
// A link that hasn't become encrypted and bonded by then is dropped, so
// strangers can't hold the connection slots.
constexpr int64_t kInsecureLinkUs = 60LL * 1000 * 1000;
constexpr uint16_t kMaxCommand = 512;
constexpr size_t kMaxScanResponseName = 29;  // 31 bytes, less the field's header

// ATT application errors of the command characteristic.
constexpr int kErrNotACommand = 0x80;  // not {"name": "…"}
constexpr int kErrNotAllowed = 0x81;   // portal-only
constexpr int kErrUnknown = 0x82;      // the device doesn't know it
// ATT application error of the setup characteristic: a request is still running.
constexpr int kErrBusy = 0x83;

// ble_hs_cfg.sm_sec_lvl: at 1 the security manager refuses pairing requests,
// at 2 it pairs without MITM protection ("just works").
constexpr uint8_t kRefusePairing = 1;
constexpr uint8_t kAllowPairing = 2;

constexpr uint16_t adv_interval(int ms)
{
    return static_cast<uint16_t>(ms * 1000 / 625);
}

// 6e5a00<id>-7b1c-4a5e-9f2d-53594d4b5253, least significant byte first.
ble_uuid128_t make_uuid(uint8_t id)
{
    ble_uuid128_t uuid = {};
    uuid.u.type = BLE_UUID_TYPE_128;
    const uint8_t bytes[16] = {0x53, 0x52, 0x4b, 0x4d, 0x59, 0x53, 0x2d, 0x9f,
                               0x5e, 0x4a, 0x1c, 0x7b, id,   0x00, 0x5a, 0x6e};
    memcpy(uuid.value, bytes, sizeof bytes);
    return uuid;
}

const ble_uuid128_t kServiceUuid = make_uuid(0x01);
const ble_uuid128_t kInfoUuid = make_uuid(0x02);
const ble_uuid128_t kStateUuid = make_uuid(0x03);
const ble_uuid128_t kCommandUuid = make_uuid(0x04);
const ble_uuid128_t kSetupUuid = make_uuid(0x05);

enum Characteristic : uintptr_t { kInfo = 1, kState = 2, kCommand = 3, kSetup = 4 };

struct Link {
    uint16_t handle = BLE_HS_CONN_HANDLE_NONE;
    uint32_t generation = 0;          // tells this connection from a later one on the same handle
    int64_t since = 0;                // connected at (esp_timer µs)
    bool subscribed = false;          // to state notifications
    bool setup_subscribed = false;    // to setup answers
    bool setup_busy = false;          // a setup request is running on the portal's task
    std::string setup_answer;         // the last one's answer
};

// A setup answer from the portal's task, on its way to the host task.
struct SetupDone {
    uint32_t generation;  // the link's (a pointer's width: 32 bits here)
    std::string answer;
};

// Other tasks only read these.
std::atomic<bool> s_running{false};  // the host task runs: events can be posted
std::atomic<int> s_bonds{0};
std::atomic<int> s_connections{0};
std::atomic<bool> s_setup_wifi_saved{false};  // bluetooth_setup_mode's argument

// Setup answers waiting for the host task (the portal's task adds them).
SemaphoreHandle_t s_done_lock = nullptr;
std::vector<SetupDone> s_done;

// Only the host task touches the rest (after bluetooth_start).
std::string s_name;
bool s_synced = false;
bool s_on = false;  // the portal's setting, as last applied
// In setup mode with setup over Bluetooth: pairing stays open, and the setup
// characteristic answers (even with Bluetooth off, on a board with no saved
// network).
bool s_setup = false;
uint8_t s_own_addr_type = 0;
int64_t s_window_until = 0;  // the pairing window's end (esp_timer µs); 0: never opened
uint16_t s_state_handle = 0;
uint16_t s_setup_handle = 0;
uint32_t s_generation = 0;
std::array<Link, CONFIG_BT_NIMBLE_MAX_CONNECTIONS> s_links;
ble_gatt_chr_def s_characteristics[5] = {};
ble_gatt_svc_def s_services[2] = {};
ble_npl_event s_state_event;
ble_npl_event s_settings_event;
ble_npl_event s_pairing_event;
ble_npl_event s_forget_event;
ble_npl_event s_setup_event;
ble_npl_event s_answer_event;
ble_npl_callout s_window_timer;
ble_npl_callout s_guard_timer;
// NimBLE writes a phone's keys only when a pairing bonds: a bonded phone that
// comes back just encrypts (NimBLE reports "pairing complete" for both), so
// the write tells a new pairing from a phone coming back.
ble_store_write_fn *s_store_write = nullptr;
std::array<uint8_t, 6> s_new_bond = {};  // its identity address
bool s_new_bond_pending = false;

int on_gap_event(ble_gap_event *event, void *);

int on_store_write(int obj_type, const ble_store_value *value)
{
    if (obj_type == BLE_STORE_OBJ_TYPE_PEER_SEC) {
        memcpy(s_new_bond.data(), value->sec.peer_addr.val, s_new_bond.size());
        s_new_bond_pending = true;
    }
    return s_store_write(obj_type, value);
}

void post(ble_npl_event &event)
{
    if (s_running) {
        ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &event);
    }
}

bool window_open()
{
    return s_setup || esp_timer_get_time() < s_window_until;
}

// Phones may connect: Bluetooth is on, or the board offers setup over it.
bool active()
{
    return s_on || s_setup;
}

// An encrypted link with a bonded phone.
bool secure(uint16_t handle)
{
    ble_gap_conn_desc desc = {};
    return ble_gap_conn_find(handle, &desc) == 0 && desc.sec_state.encrypted && desc.sec_state.bonded;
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

void drop(uint16_t handle)
{
    ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
}

void drop_all()
{
    for (const Link &link : s_links) {
        if (link.handle != BLE_HS_CONN_HANDLE_NONE) {
            drop(link.handle);
        }
    }
}

void count_bonds()
{
    int count = 0;
    if (ble_store_util_count(BLE_STORE_OBJ_TYPE_PEER_SEC, &count) == 0) {
        s_bonds = count;
    }
}

// --- Advertising --------------------------------------------------------------

void set_advertising_data()
{
    ble_hs_adv_fields fields = {};
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.uuids128 = &kServiceUuid;
    fields.num_uuids128 = 1;
    fields.uuids128_is_complete = 1;
    int rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        ESP_LOGE(TAG, "couldn't set the advertising data (%d)", rc);
    }

    // The name doesn't fit next to the 128-bit UUID: it goes in the scan response.
    ble_hs_adv_fields response = {};
    const size_t length = std::min(s_name.size(), kMaxScanResponseName);
    response.name = reinterpret_cast<const uint8_t *>(s_name.data());
    response.name_len = static_cast<uint8_t>(length);
    response.name_is_complete = length == s_name.size() ? 1 : 0;
    rc = ble_gap_adv_rsp_set_fields(&response);
    if (rc != 0) {
        ESP_LOGE(TAG, "couldn't set the scan response (%d)", rc);
    }
}

// (Re)starts advertising when Bluetooth is on: quicker to find while the
// pairing window is open, easier on the radio (shared with Wi-Fi) otherwise.
void advertise()
{
    if (!s_synced) {
        return;
    }
    if (ble_gap_adv_active()) {
        ble_gap_adv_stop();
    }
    if (!active()) {
        return;
    }
    const bool fast = window_open();
    ble_gap_adv_params params = {};
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    params.itvl_min = adv_interval(fast ? 100 : 500);
    params.itvl_max = adv_interval(fast ? 150 : 600);
    const int rc = ble_gap_adv_start(s_own_addr_type, nullptr, BLE_HS_FOREVER, &params, on_gap_event, nullptr);
    if (rc != 0) {
        ESP_LOGD(TAG, "not advertising (%d)", rc);  // e.g. every connection is taken
    }
}

// --- GATT --------------------------------------------------------------------

// {"name":"display","payload":{…}} or {"name":"identify"}.
int run_command(os_mbuf *om)
{
    const uint16_t length = OS_MBUF_PKTLEN(om);
    if (length == 0 || length > kMaxCommand) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    std::string text(length, '\0');
    uint16_t copied = 0;
    if (ble_hs_mbuf_to_flat(om, text.data(), length, &copied) != 0) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    cJSON *json = cJSON_ParseWithLength(text.data(), copied);
    const cJSON *name = cJSON_GetObjectItemCaseSensitive(json, "name");
    if (!cJSON_IsString(name) || name->valuestring[0] == '\0') {
        cJSON_Delete(json);
        return kErrNotACommand;
    }
    const cJSON *payload = cJSON_GetObjectItemCaseSensitive(json, "payload");
    char *payload_text = payload != nullptr ? cJSON_PrintUnformatted(payload) : nullptr;
    const CommandResult result =
        command_run(CommandSource::Bluetooth, name->valuestring, payload_text != nullptr ? payload_text : "", false);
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
    const uint16_t mtu = ble_att_mtu(link.handle);
    const bool fits = mtu > 3 && link.setup_answer.size() <= static_cast<size_t>(mtu - 3);
    os_mbuf *om = ble_hs_mbuf_from_flat(link.setup_answer.data(), fits ? link.setup_answer.size() : 0);
    if (om != nullptr) {
        ble_gatts_notify_custom(link.handle, s_setup_handle, om);
    }
}

// On the portal's task: hands the answer to the host task.
void on_setup_done(void *context, const std::string &answer)
{
    SetupDone done{static_cast<uint32_t>(reinterpret_cast<uintptr_t>(context)), answer};
    xSemaphoreTake(s_done_lock, portMAX_DELAY);
    s_done.push_back(std::move(done));
    xSemaphoreGive(s_done_lock);
    post(s_answer_event);
}

// A setup request: runs on the portal's task; its answer comes back to
// on_answer_event.
int run_setup(Link &link, os_mbuf *om)
{
    const uint16_t length = OS_MBUF_PKTLEN(om);
    if (length == 0 || length > kMaxCommand) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    if (link.setup_busy) {
        return kErrBusy;
    }
    std::string text(length, '\0');
    uint16_t copied = 0;
    if (ble_hs_mbuf_to_flat(om, text.data(), length, &copied) != 0) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    text.resize(copied);
    void *key = reinterpret_cast<void *>(static_cast<uintptr_t>(link.generation));
    link.setup_answer.clear();
    link.setup_busy = true;
    if (!s_setup || !portal_setup_request(std::move(text), on_setup_done, key)) {
        link.setup_busy = false;
        link.setup_answer = R"({"error":"The device isn't in setup mode. Hold its button for 5 seconds, then try again.","code":"not_setup"})";
        notify_setup(link);
    }
    return 0;
}

int on_access(uint16_t conn_handle, uint16_t, ble_gatt_access_ctxt *ctxt, void *arg)
{
    if (!secure(conn_handle)) {
        return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;
    }
    const auto characteristic = static_cast<Characteristic>(reinterpret_cast<uintptr_t>(arg));
    if (characteristic == kSetup) {
        Link *link = find_link(conn_handle);
        if (link == nullptr) {
            return BLE_ATT_ERR_UNLIKELY;
        }
        if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
            const std::string text = link->setup_busy ? R"({"pending":true})" : (link->setup_answer.empty() ? "{}" : link->setup_answer);
            return os_mbuf_append(ctxt->om, text.data(), text.size()) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
        }
        return ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR ? run_setup(*link, ctxt->om) : BLE_ATT_ERR_UNLIKELY;
    }
    if (!s_on) {
        return BLE_ATT_ERR_INSUFFICIENT_AUTHOR;  // Bluetooth off: setup only
    }
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        const std::string text = characteristic == kInfo ? device_info_json() : device_state_json();
        return os_mbuf_append(ctxt->om, text.data(), text.size()) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR && characteristic == kCommand) {
        return run_command(ctxt->om);
    }
    return BLE_ATT_ERR_UNLIKELY;
}

bool add_service()
{
    constexpr ble_gatt_chr_flags kRead = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC;

    ble_gatt_chr_def &info = s_characteristics[0];
    info.uuid = &kInfoUuid.u;
    info.access_cb = on_access;
    info.arg = reinterpret_cast<void *>(kInfo);
    info.flags = kRead;

    ble_gatt_chr_def &state = s_characteristics[1];
    state.uuid = &kStateUuid.u;
    state.access_cb = on_access;
    state.arg = reinterpret_cast<void *>(kState);
    state.flags = kRead | BLE_GATT_CHR_F_NOTIFY | BLE_GATT_CHR_F_NOTIFY_INDICATE_ENC;
    state.val_handle = &s_state_handle;

    ble_gatt_chr_def &command = s_characteristics[2];
    command.uuid = &kCommandUuid.u;
    command.access_cb = on_access;
    command.arg = reinterpret_cast<void *>(kCommand);
    command.flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC;

    ble_gatt_chr_def &setup = s_characteristics[3];
    setup.uuid = &kSetupUuid.u;
    setup.access_cb = on_access;
    setup.arg = reinterpret_cast<void *>(kSetup);
    setup.flags = kRead | BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC | BLE_GATT_CHR_F_NOTIFY |
                  BLE_GATT_CHR_F_NOTIFY_INDICATE_ENC;
    setup.val_handle = &s_setup_handle;
    // s_characteristics[4] stays zero: the end of the list.

    s_services[0].type = BLE_GATT_SVC_TYPE_PRIMARY;
    s_services[0].uuid = &kServiceUuid.u;
    s_services[0].characteristics = s_characteristics;
    // s_services[1] stays zero: the end of the list.

    int rc = ble_gatts_count_cfg(s_services);
    if (rc == 0) {
        rc = ble_gatts_add_svcs(s_services);
    }
    if (rc != 0) {
        ESP_LOGE(TAG, "couldn't add the GATT service (%d)", rc);
        return false;
    }
    return true;
}

// --- GAP ---------------------------------------------------------------------

void on_connect(uint16_t handle)
{
    if (!active()) {
        drop(handle);
        return;
    }
    for (Link &link : s_links) {
        if (link.handle == BLE_HS_CONN_HANDLE_NONE) {
            link = Link{};
            link.handle = handle;
            link.generation = ++s_generation;
            link.since = esp_timer_get_time();
            s_connections++;
            break;
        }
    }
    ble_npl_callout_reset(&s_guard_timer, ble_npl_time_ms_to_ticks32(kGuardEveryMs));
}

void on_disconnect(uint16_t handle)
{
    Link *link = find_link(handle);
    if (link != nullptr) {
        *link = Link{};
        s_connections--;
    }
}

void on_encrypted(uint16_t handle, int status)
{
    if (status != 0) {
        // E.g. the phone kept a bond the board has forgotten: forget the board
        // on the phone, then pair again.
        ESP_LOGW(TAG, "a phone's link didn't get encrypted (%d)", status);
        return;
    }
    ble_gap_conn_desc desc = {};
    if (ble_gap_conn_find(handle, &desc) != 0) {
        return;
    }
    const bool new_bond =
        s_new_bond_pending && memcmp(s_new_bond.data(), desc.peer_id_addr.val, s_new_bond.size()) == 0;
    if (new_bond) {
        s_new_bond_pending = false;
    }
    if (!desc.sec_state.bonded) {
        ESP_LOGW(TAG, "a phone paired without bonding; dropping it");
        drop(handle);
        return;
    }
    // LE Secure Connections only (see bluetooth_start for why not NimBLE's own
    // "SC only" mode).
    ble_store_key_sec key = {};
    key.peer_addr = desc.peer_id_addr;
    ble_store_value_sec bond = {};
    if (ble_store_read_peer_sec(&key, &bond) != 0) {
        ESP_LOGW(TAG, "no bond record for an encrypted link");
    } else if (!bond.sc) {
        ESP_LOGW(TAG, "a phone paired without LE Secure Connections; forgetting it");
        ble_gap_unpair(&desc.peer_id_addr);
        count_bonds();
        return;
    }
    if (!new_bond) {
        return;  // a paired phone, back
    }
    if (!s_setup && (s_window_until == 0 || esp_timer_get_time() >= s_window_until + kPairingGraceUs)) {
        ESP_LOGW(TAG, "a phone paired outside the pairing window; forgetting it");
        ble_gap_unpair(&desc.peer_id_addr);
        count_bonds();
        return;
    }
    count_bonds();
    ESP_LOGI(TAG, "a phone paired (%d paired)", s_bonds.load());
    cJSON *data = cJSON_CreateObject();
    cJSON_AddNumberToObject(data, "paired", s_bonds);
    event_raise("bluetooth.paired", "A phone paired over Bluetooth", data);
}

int on_gap_event(ble_gap_event *event, void *)
{
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            on_connect(event->connect.conn_handle);
        }
        advertise();  // for the next phone
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        on_disconnect(event->disconnect.conn.conn_handle);
        advertise();
        break;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        advertise();
        break;
    case BLE_GAP_EVENT_PARING_COMPLETE:
        // Also sent when a bonded phone comes back; on_store_write tells new bonds.
        if (event->pairing_complete.status != 0) {
            ESP_LOGW(TAG, "pairing failed (%d)", event->pairing_complete.status);
        }
        break;
    case BLE_GAP_EVENT_ENC_CHANGE:
        on_encrypted(event->enc_change.conn_handle, event->enc_change.status);
        break;
    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        // A phone that lost its bond pairs again: only in the window.
        if (!window_open()) {
            return BLE_GAP_REPEAT_PAIRING_IGNORE;
        }
        ble_gap_conn_desc desc = {};
        if (ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) == 0) {
            ble_store_util_delete_peer(&desc.peer_id_addr);
        }
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    }
    case BLE_GAP_EVENT_SUBSCRIBE:
        if (Link *link = find_link(event->subscribe.conn_handle); link != nullptr) {
            if (event->subscribe.attr_handle == s_state_handle) {
                link->subscribed = event->subscribe.cur_notify != 0;
            } else if (event->subscribe.attr_handle == s_setup_handle) {
                link->setup_subscribed = event->subscribe.cur_notify != 0;
            }
        }
        break;
    case BLE_GAP_EVENT_MTU:
        ESP_LOGD(TAG, "MTU %u", event->mtu.value);
        break;
    default:
        break;
    }
    return 0;
}

// --- Events posted to the host task ----------------------------------------

void on_state_event(ble_npl_event *)
{
    if (!s_on) {
        return;  // Bluetooth off: a phone there for setup gets no state
    }
    std::string state;
    for (const Link &link : s_links) {
        if (link.handle == BLE_HS_CONN_HANDLE_NONE || !link.subscribed || !secure(link.handle)) {
            continue;
        }
        if (state.empty()) {
            state = device_state_json();
        }
        // A state that doesn't fit the link's MTU goes as an empty
        // notification: the phone reads the characteristic instead.
        const uint16_t mtu = ble_att_mtu(link.handle);
        const bool fits = mtu > 3 && state.size() <= static_cast<size_t>(mtu - 3);
        os_mbuf *om = ble_hs_mbuf_from_flat(state.data(), fits ? state.size() : 0);
        if (om != nullptr) {
            ble_gatts_notify_custom(link.handle, s_state_handle, om);
        }
    }
}

void close_window()
{
    ble_npl_callout_stop(&s_window_timer);
    if (esp_timer_get_time() < s_window_until) {
        s_window_until = esp_timer_get_time();
    }
    if (!s_setup) {
        ble_hs_cfg.sm_sec_lvl = kRefusePairing;  // setup mode keeps pairing open
    }
}

void on_settings_event(ble_npl_event *)
{
    const bool on = board_config_get().bluetooth_enabled;
    if (on == s_on) {
        return;
    }
    s_on = on;
    ESP_LOGI(TAG, "Bluetooth %s", on ? "on" : "off (portal setting)");
    if (!active()) {
        close_window();
        drop_all();
    }
    advertise();
}

void on_setup_event(ble_npl_event *)
{
    if (!s_on && s_setup_wifi_saved) {
        ESP_LOGI(TAG, "setup mode; Bluetooth is off (portal setting): setup over the setup network only");
        return;
    }
    s_setup = true;
    ble_npl_callout_stop(&s_window_timer);
    ble_hs_cfg.sm_sec_lvl = kAllowPairing;
    ESP_LOGI(TAG, "setup mode: pairing open, setup over Bluetooth as \"%s\"", s_name.c_str());
    advertise();
}

// Setup answers, back from the portal's task: to their links, if still there.
void on_answer_event(ble_npl_event *)
{
    std::vector<SetupDone> done;
    xSemaphoreTake(s_done_lock, portMAX_DELAY);
    done.swap(s_done);
    xSemaphoreGive(s_done_lock);
    for (SetupDone &answer : done) {
        for (Link &link : s_links) {
            if (link.handle != BLE_HS_CONN_HANDLE_NONE && link.generation == answer.generation) {
                link.setup_busy = false;
                link.setup_answer = std::move(answer.answer);
                notify_setup(link);
            }
        }  // else that phone has gone
    }
}

void on_pairing_event(ble_npl_event *)
{
    if (!s_on) {
        ESP_LOGW(TAG, "Bluetooth is off (portal setting): no pairing");
        return;
    }
    s_window_until = esp_timer_get_time() + kPairingWindowMs * 1000LL;
    ble_hs_cfg.sm_sec_lvl = kAllowPairing;
    ble_npl_callout_reset(&s_window_timer, ble_npl_time_ms_to_ticks32(kPairingWindowMs));
    ESP_LOGI(TAG, "pairing open for 2 minutes: pair with \"%s\" on the phone", s_name.c_str());
    advertise();
    if (sysmaker::app().identify != nullptr) {
        sysmaker::app().identify();
    }
}

void on_window_timer(ble_npl_event *)
{
    close_window();
    ESP_LOGI(TAG, "pairing closed");
    advertise();  // back to the slower interval
}

void on_forget_event(ble_npl_event *)
{
    std::array<ble_addr_t, CONFIG_BT_NIMBLE_MAX_BONDS> peers{};
    int count = 0;
    if (ble_store_util_bonded_peers(peers.data(), &count, static_cast<int>(peers.size())) != 0) {
        count = 0;
    }
    for (int i = 0; i < count; i++) {
        ble_gap_unpair(&peers[i]);  // also drops its connection
    }
    ble_store_clear();
    drop_all();
    count_bonds();
    ESP_LOGI(TAG, "forgot %d paired phone(s)", count);
    cJSON *data = cJSON_CreateObject();
    cJSON_AddNumberToObject(data, "removed", count);
    event_raise("bluetooth.forgotten", "Every paired phone forgotten", data);
}

// Drops links that stay insecure; runs every 10 s while there are links.
void on_guard_timer(ble_npl_event *)
{
    const int64_t now = esp_timer_get_time();
    bool any = false;
    for (Link &link : s_links) {
        if (link.handle == BLE_HS_CONN_HANDLE_NONE) {
            continue;
        }
        any = true;
        if (!secure(link.handle) && now - link.since >= kInsecureLinkUs) {
            ESP_LOGI(TAG, "dropping a link that never paired");
            drop(link.handle);
            link.since = now;  // once; the disconnect clears it
        }
    }
    if (any) {
        ble_npl_callout_reset(&s_guard_timer, ble_npl_time_ms_to_ticks32(kGuardEveryMs));
    }
}

// --- Host --------------------------------------------------------------------

void on_sync()
{
    ble_hs_util_ensure_addr(0);
    const int rc = ble_hs_id_infer_auto(0, &s_own_addr_type);
    if (rc != 0) {
        ESP_LOGE(TAG, "no Bluetooth address (%d)", rc);
        return;
    }
    s_synced = true;
    count_bonds();
    set_advertising_data();
    advertise();
    ESP_LOGI(TAG, "\"%s\", %s, %d paired phone(s)", s_name.c_str(), s_on ? "advertising" : "off (portal setting)",
             s_bonds.load());
}

void on_reset(int reason)
{
    s_synced = false;
    ESP_LOGW(TAG, "the Bluetooth stack reset (%d)", reason);
}

void host_task(void *)
{
    nimble_port_run();  // returns only when the stack stops
    nimble_port_freertos_deinit();
}

}  // namespace

void bluetooth_start()
{
    s_name = setup_network_name();
    s_on = board_config_get().bluetooth_enabled;

    const esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "couldn't start Bluetooth (%s)", esp_err_to_name(err));
        return;
    }
    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;  // full: the oldest bond goes
    // LE Secure Connections with bonding and no input or output: "just works".
    // Not NimBLE's "SC only" mode: that wants a MITM-protected key for every
    // encrypted attribute, which "just works" never gives, so every read failed
    // (ATT 0x05) after a good pairing. on_encrypted turns legacy pairing away.
    ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_NO_IO;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 0;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_sc_only = 0;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_sec_lvl = kRefusePairing;  // until a short BOOT press

    ble_svc_gap_init();
    ble_svc_gatt_init();
    if (!add_service()) {
        return;
    }
    ble_svc_gap_device_name_set(s_name.c_str());
    ble_store_config_init();  // bonds in NVS
    s_store_write = ble_hs_cfg.store_write_cb;
    if (s_store_write != nullptr) {
        ble_hs_cfg.store_write_cb = on_store_write;
    }

    ble_npl_eventq *queue = nimble_port_get_dflt_eventq();
    ble_npl_event_init(&s_state_event, on_state_event, nullptr);
    ble_npl_event_init(&s_settings_event, on_settings_event, nullptr);
    ble_npl_event_init(&s_pairing_event, on_pairing_event, nullptr);
    ble_npl_event_init(&s_forget_event, on_forget_event, nullptr);
    ble_npl_event_init(&s_setup_event, on_setup_event, nullptr);
    ble_npl_event_init(&s_answer_event, on_answer_event, nullptr);
    s_done_lock = xSemaphoreCreateMutex();
    ble_npl_callout_init(&s_window_timer, queue, on_window_timer, nullptr);
    ble_npl_callout_init(&s_guard_timer, queue, on_guard_timer, nullptr);

    nimble_port_freertos_init(host_task);
    s_running = true;
}

void bluetooth_settings_changed()
{
    post(s_settings_event);
}

void bluetooth_open_pairing()
{
    if (!s_running) {
        ESP_LOGW(TAG, "Bluetooth isn't running: no pairing");
        return;
    }
    ESP_LOGI(TAG, "BOOT pressed: opening Bluetooth pairing");
    post(s_pairing_event);
}

void bluetooth_forget()
{
    if (!s_running) {
        ESP_LOGW(TAG, "Bluetooth isn't running: can't forget its phones");
        return;
    }
    post(s_forget_event);
}

void bluetooth_state_changed()
{
    post(s_state_event);
}

void bluetooth_setup_mode(bool wifi_saved)
{
    s_setup_wifi_saved = wifi_saved;
    post(s_setup_event);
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

#else  // no Bluetooth in this firmware

void bluetooth_start() {}
void bluetooth_settings_changed() {}
void bluetooth_open_pairing()
{
    ESP_LOGW("bluetooth", "this firmware has no Bluetooth (CONFIG_BT_NIMBLE_ENABLED)");
}
void bluetooth_forget() {}
void bluetooth_state_changed() {}
void bluetooth_setup_mode(bool) {}
int bluetooth_connections()
{
    return 0;
}
bool bluetooth_enabled()
{
    return false;
}
int bluetooth_paired()
{
    return 0;
}

#endif
