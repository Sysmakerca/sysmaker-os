// ESP-IDF port: Bluetooth LE with NimBLE. The GATT service, advertising,
// pairing settings and bonds are here; what the board does with phones
// (pairing window, setup over Bluetooth, commands, state) is core/bluetooth.cpp.
//
// Everything that touches the stack runs on the NimBLE host task: the GAP and
// GATT callbacks, the work other tasks post(), and the two timers. Pairing
// outside the window is refused by the security manager itself
// (ble_hs_cfg.sm_sec_lvl 1, allow_pairing).
//
// Arduino-ESP32 builds NimBLE with extended advertising on; the board then
// advertises the same legacy packets through advertising instance 0.
#include "port_esp/esp_port.h"

#if defined(ESP_PLATFORM)

#include "sdkconfig.h"

#if CONFIG_BT_NIMBLE_ENABLED

#include <algorithm>
#include <array>
#include <cstring>
#include <mutex>

#include "esp_log.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

extern "C" void ble_store_config_init(void);

namespace sysmaker::esp {

namespace {

constexpr const char *TAG = "bluetooth";
constexpr size_t kMaxScanResponseName = 29;  // 31 bytes, less the field's header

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

constexpr int kTimers = 2;

class EspBle : public port::Ble {
public:
    bool start(const std::string &name, port::BleEvents *events) override
    {
        name_ = name;
        events_ = events;

        const esp_err_t err = nimble_port_init();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "couldn't start Bluetooth (%s)", esp_err_to_name(err));
            return false;
        }
        ble_hs_cfg.reset_cb = [](int reason) { self().on_reset(reason); };
        ble_hs_cfg.sync_cb = [] { self().on_sync(); };
        ble_hs_cfg.store_status_cb = ble_store_util_status_rr;  // full: the oldest bond goes
        // LE Secure Connections with bonding and no input or output: "just
        // works". Not NimBLE's "SC only" mode: that wants a MITM-protected key
        // for every encrypted attribute, which "just works" never gives, so
        // every read failed (ATT 0x05) after a good pairing. The core turns
        // legacy pairing away.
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
            return false;
        }
        ble_svc_gap_device_name_set(name_.c_str());
        ble_store_config_init();  // bonds in NVS
        store_write_ = ble_hs_cfg.store_write_cb;
        if (store_write_ != nullptr) {
            ble_hs_cfg.store_write_cb = [](int obj_type, const ble_store_value *value) {
                return self().on_store_write(obj_type, value);
            };
        }

        ble_npl_eventq *queue = nimble_port_get_dflt_eventq();
        ble_npl_event_init(&work_event_, [](ble_npl_event *) { self().run_work(); }, nullptr);
        for (int i = 0; i < kTimers; i++) {
            ble_npl_callout_init(&timers_[i], queue, [](ble_npl_event *event) {
                self().events_->on_timer(static_cast<int>(reinterpret_cast<intptr_t>(ble_npl_event_get_arg(event))));
            }, reinterpret_cast<void *>(static_cast<intptr_t>(i)));
        }

        nimble_port_freertos_init([](void *) {
            nimble_port_run();  // returns only when the stack stops
            nimble_port_freertos_deinit();
        });
        running_ = true;
        return true;
    }

    void post(std::function<void()> work) override
    {
        if (!running_) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(work_lock_);
            work_.push_back(std::move(work));
        }
        ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &work_event_);
    }

    void allow_pairing(bool allow) override { ble_hs_cfg.sm_sec_lvl = allow ? kAllowPairing : kRefusePairing; }

    // Quicker to find while the pairing window is open (`fast`), easier on
    // the radio (shared with Wi-Fi) otherwise.
    void advertise(bool on, bool fast) override
    {
        if (!synced_) {
            return;
        }
#if CONFIG_BT_NIMBLE_EXT_ADV
        ble_gap_ext_adv_stop(0);
        if (!on) {
            return;
        }
        ble_gap_ext_adv_params params = {};
        params.connectable = 1;
        params.scannable = 1;
        params.legacy_pdu = 1;
        params.own_addr_type = own_addr_type_;
        params.primary_phy = BLE_HCI_LE_PHY_1M;
        params.secondary_phy = BLE_HCI_LE_PHY_1M;
        params.tx_power = 127;  // the controller's choice
        params.itvl_min = adv_interval(fast ? 100 : 500);
        params.itvl_max = adv_interval(fast ? 150 : 600);
        int rc = ble_gap_ext_adv_configure(0, &params, nullptr, on_gap_event, this);
        if (rc == 0) {
            set_advertising_data();
            rc = ble_gap_ext_adv_start(0, 0, 0);
        }
#else
        if (ble_gap_adv_active()) {
            ble_gap_adv_stop();
        }
        if (!on) {
            return;
        }
        ble_gap_adv_params params = {};
        params.conn_mode = BLE_GAP_CONN_MODE_UND;
        params.disc_mode = BLE_GAP_DISC_MODE_GEN;
        params.itvl_min = adv_interval(fast ? 100 : 500);
        params.itvl_max = adv_interval(fast ? 150 : 600);
        const int rc = ble_gap_adv_start(own_addr_type_, nullptr, BLE_HS_FOREVER, &params, on_gap_event, this);
#endif
        if (rc != 0) {
            ESP_LOGD(TAG, "not advertising (%d)", rc);  // e.g. every connection is taken
        }
    }

    bool secure(uint16_t link) override
    {
        ble_gap_conn_desc desc = {};
        return ble_gap_conn_find(link, &desc) == 0 && desc.sec_state.encrypted && desc.sec_state.bonded;
    }

    uint16_t mtu(uint16_t link) override { return ble_att_mtu(link); }

    void notify(uint16_t link, port::BleCharacteristic characteristic, std::string_view data) override
    {
        const uint16_t handle = characteristic == port::BleCharacteristic::Setup ? setup_handle_ : state_handle_;
        os_mbuf *om = ble_hs_mbuf_from_flat(data.data(), static_cast<uint16_t>(data.size()));
        if (om != nullptr) {
            ble_gatts_notify_custom(link, handle, om);
        }
    }

    void drop(uint16_t link) override { ble_gap_terminate(link, BLE_ERR_REM_USER_CONN_TERM); }

    void unpair(uint16_t link) override
    {
        ble_gap_conn_desc desc = {};
        if (ble_gap_conn_find(link, &desc) == 0) {
            ble_gap_unpair(&desc.peer_id_addr);
        }
    }

    void forget_peer(uint16_t link) override
    {
        ble_gap_conn_desc desc = {};
        if (ble_gap_conn_find(link, &desc) == 0) {
            ble_store_util_delete_peer(&desc.peer_id_addr);
        }
    }

    int forget_all() override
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
        return count;
    }

    int bonds() override
    {
        int count = 0;
        return ble_store_util_count(BLE_STORE_OBJ_TYPE_PEER_SEC, &count) == 0 ? count : -1;
    }

    int max_links() override { return CONFIG_BT_NIMBLE_MAX_CONNECTIONS; }

    void start_timer(int timer, uint32_t ms) override
    {
        if (timer >= 0 && timer < kTimers) {
            ble_npl_callout_reset(&timers_[timer], ble_npl_time_ms_to_ticks32(ms));
        }
    }

    void stop_timer(int timer) override
    {
        if (timer >= 0 && timer < kTimers) {
            ble_npl_callout_stop(&timers_[timer]);
        }
    }

    static EspBle &self();

private:
    void set_advertising_data()
    {
        ble_hs_adv_fields fields = {};
        fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
        fields.uuids128 = &kServiceUuid;
        fields.num_uuids128 = 1;
        fields.uuids128_is_complete = 1;

        // The name doesn't fit next to the 128-bit UUID: it goes in the scan response.
        ble_hs_adv_fields response = {};
        const size_t length = std::min(name_.size(), kMaxScanResponseName);
        response.name = reinterpret_cast<const uint8_t *>(name_.data());
        response.name_len = static_cast<uint8_t>(length);
        response.name_is_complete = length == name_.size() ? 1 : 0;

#if CONFIG_BT_NIMBLE_EXT_ADV
        int rc = BLE_HS_ENOMEM;
        if (os_mbuf *om = os_msys_get_pkthdr(BLE_HS_ADV_MAX_SZ, 0); om != nullptr) {
            rc = ble_hs_adv_set_fields_mbuf(&fields, om);
            rc = rc == 0 ? ble_gap_ext_adv_set_data(0, om) : (os_mbuf_free_chain(om), rc);
        }
        if (rc != 0) {
            ESP_LOGE(TAG, "couldn't set the advertising data (%d)", rc);
        }
        rc = BLE_HS_ENOMEM;
        if (os_mbuf *om = os_msys_get_pkthdr(BLE_HS_ADV_MAX_SZ, 0); om != nullptr) {
            rc = ble_hs_adv_set_fields_mbuf(&response, om);
            rc = rc == 0 ? ble_gap_ext_adv_rsp_set_data(0, om) : (os_mbuf_free_chain(om), rc);
        }
        if (rc != 0) {
            ESP_LOGE(TAG, "couldn't set the scan response (%d)", rc);
        }
#else
        int rc = ble_gap_adv_set_fields(&fields);
        if (rc != 0) {
            ESP_LOGE(TAG, "couldn't set the advertising data (%d)", rc);
        }
        rc = ble_gap_adv_rsp_set_fields(&response);
        if (rc != 0) {
            ESP_LOGE(TAG, "couldn't set the scan response (%d)", rc);
        }
#endif
    }

    static int on_access(uint16_t link, uint16_t, ble_gatt_access_ctxt *ctxt, void *arg)
    {
        const auto characteristic = static_cast<port::BleCharacteristic>(reinterpret_cast<uintptr_t>(arg));
        if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
            std::string text;
            const int rc = self().events_->on_read(link, characteristic, text);
            if (rc != 0) {
                return rc;
            }
            return os_mbuf_append(ctxt->om, text.data(), static_cast<uint16_t>(text.size())) == 0
                       ? 0
                       : BLE_ATT_ERR_INSUFFICIENT_RES;
        }
        if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
            const uint16_t length = OS_MBUF_PKTLEN(ctxt->om);
            std::string text(length, '\0');
            uint16_t copied = 0;
            if (length > 0 && ble_hs_mbuf_to_flat(ctxt->om, text.data(), length, &copied) != 0) {
                return BLE_ATT_ERR_UNLIKELY;
            }
            text.resize(copied);
            return self().events_->on_write(link, characteristic, text);
        }
        return BLE_ATT_ERR_UNLIKELY;
    }

    static void *arg(port::BleCharacteristic characteristic)
    {
        return reinterpret_cast<void *>(static_cast<uintptr_t>(characteristic));
    }

    bool add_service()
    {
        constexpr ble_gatt_chr_flags kRead = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC;

        ble_gatt_chr_def &info = characteristics_[0];
        info.uuid = &kInfoUuid.u;
        info.access_cb = on_access;
        info.arg = arg(port::BleCharacteristic::Info);
        info.flags = kRead;

        ble_gatt_chr_def &state = characteristics_[1];
        state.uuid = &kStateUuid.u;
        state.access_cb = on_access;
        state.arg = arg(port::BleCharacteristic::State);
        state.flags = kRead | BLE_GATT_CHR_F_NOTIFY | BLE_GATT_CHR_F_NOTIFY_INDICATE_ENC;
        state.val_handle = &state_handle_;

        ble_gatt_chr_def &command = characteristics_[2];
        command.uuid = &kCommandUuid.u;
        command.access_cb = on_access;
        command.arg = arg(port::BleCharacteristic::Command);
        command.flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC;

        ble_gatt_chr_def &setup = characteristics_[3];
        setup.uuid = &kSetupUuid.u;
        setup.access_cb = on_access;
        setup.arg = arg(port::BleCharacteristic::Setup);
        setup.flags = kRead | BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC | BLE_GATT_CHR_F_NOTIFY |
                      BLE_GATT_CHR_F_NOTIFY_INDICATE_ENC;
        setup.val_handle = &setup_handle_;
        // characteristics_[4] stays zero: the end of the list.

        services_[0].type = BLE_GATT_SVC_TYPE_PRIMARY;
        services_[0].uuid = &kServiceUuid.u;
        services_[0].characteristics = characteristics_;
        // services_[1] stays zero: the end of the list.

        int rc = ble_gatts_count_cfg(services_);
        if (rc == 0) {
            rc = ble_gatts_add_svcs(services_);
        }
        if (rc != 0) {
            ESP_LOGE(TAG, "couldn't add the GATT service (%d)", rc);
            return false;
        }
        return true;
    }

    // NimBLE writes a phone's keys only when a pairing bonds: a bonded phone
    // that comes back just encrypts (NimBLE reports "pairing complete" for
    // both), so the write tells a new pairing from a phone coming back.
    int on_store_write(int obj_type, const ble_store_value *value)
    {
        if (obj_type == BLE_STORE_OBJ_TYPE_PEER_SEC) {
            memcpy(new_bond_.data(), value->sec.peer_addr.val, new_bond_.size());
            new_bond_pending_ = true;
        }
        return store_write_(obj_type, value);
    }

    void on_sync()
    {
        ble_hs_util_ensure_addr(0);
        const int rc = ble_hs_id_infer_auto(0, &own_addr_type_);
        if (rc != 0) {
            ESP_LOGE(TAG, "no Bluetooth address (%d)", rc);
            return;
        }
        synced_ = true;
#if !CONFIG_BT_NIMBLE_EXT_ADV
        set_advertising_data();  // extended advertising sets it with each start
#endif
        events_->on_ready();
    }

    void on_reset(int reason)
    {
        synced_ = false;
        events_->on_reset(reason);
    }

    void on_encrypted(uint16_t link, int status)
    {
        port::BleEncryption encryption;
        if (status != 0) {
            events_->on_encrypted(link, status, encryption);
            return;
        }
        ble_gap_conn_desc desc = {};
        if (ble_gap_conn_find(link, &desc) != 0) {
            return;
        }
        encryption.new_bond =
            new_bond_pending_ && memcmp(new_bond_.data(), desc.peer_id_addr.val, new_bond_.size()) == 0;
        if (encryption.new_bond) {
            new_bond_pending_ = false;
        }
        encryption.bonded = desc.sec_state.bonded;
        ble_store_key_sec key = {};
        key.peer_addr = desc.peer_id_addr;
        ble_store_value_sec bond = {};
        encryption.bond_found = ble_store_read_peer_sec(&key, &bond) == 0;
        encryption.secure_connections = encryption.bond_found && bond.sc;
        events_->on_encrypted(link, 0, encryption);
    }

    static int on_gap_event(ble_gap_event *event, void *arg)
    {
        EspBle &ble = *static_cast<EspBle *>(arg);
        switch (event->type) {
        case BLE_GAP_EVENT_CONNECT:
            if (event->connect.status == 0) {
                ble.events_->on_connect(event->connect.conn_handle);
            } else {
                ble.events_->on_advertising_done();
            }
            break;
        case BLE_GAP_EVENT_DISCONNECT:
            ble.events_->on_disconnect(event->disconnect.conn.conn_handle);
            break;
        case BLE_GAP_EVENT_ADV_COMPLETE:
            ble.events_->on_advertising_done();
            break;
        case BLE_GAP_EVENT_PARING_COMPLETE:
            // Also sent when a bonded phone comes back; on_store_write tells new bonds.
            if (event->pairing_complete.status != 0) {
                ESP_LOGW(TAG, "pairing failed (%d)", event->pairing_complete.status);
            }
            break;
        case BLE_GAP_EVENT_ENC_CHANGE:
            ble.on_encrypted(event->enc_change.conn_handle, event->enc_change.status);
            break;
        case BLE_GAP_EVENT_REPEAT_PAIRING:
            // A phone that lost its bond pairs again: the core decides.
            return ble.events_->on_repeat_pairing(event->repeat_pairing.conn_handle) ? BLE_GAP_REPEAT_PAIRING_RETRY
                                                                                     : BLE_GAP_REPEAT_PAIRING_IGNORE;
        case BLE_GAP_EVENT_SUBSCRIBE:
            if (event->subscribe.attr_handle == ble.state_handle_) {
                ble.events_->on_subscribe(event->subscribe.conn_handle, port::BleCharacteristic::State,
                                          event->subscribe.cur_notify != 0);
            } else if (event->subscribe.attr_handle == ble.setup_handle_) {
                ble.events_->on_subscribe(event->subscribe.conn_handle, port::BleCharacteristic::Setup,
                                          event->subscribe.cur_notify != 0);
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

    void run_work()
    {
        std::vector<std::function<void()>> work;
        {
            std::lock_guard<std::mutex> lock(work_lock_);
            work.swap(work_);
        }
        for (std::function<void()> &job : work) {
            job();
        }
    }

    std::string name_;
    port::BleEvents *events_ = nullptr;
    bool running_ = false;
    bool synced_ = false;
    uint8_t own_addr_type_ = 0;
    uint16_t state_handle_ = 0;
    uint16_t setup_handle_ = 0;
    ble_gatt_chr_def characteristics_[5] = {};
    ble_gatt_svc_def services_[2] = {};
    ble_store_write_fn *store_write_ = nullptr;
    std::array<uint8_t, 6> new_bond_ = {};  // its identity address
    bool new_bond_pending_ = false;
    ble_npl_event work_event_ = {};
    ble_npl_callout timers_[kTimers] = {};
    std::mutex work_lock_;
    std::vector<std::function<void()>> work_;
};

EspBle &EspBle::self()
{
    static EspBle ble;
    return ble;
}

}  // namespace

port::Ble *ble()
{
    return &EspBle::self();
}

}  // namespace sysmaker::esp

#else  // no NimBLE in this firmware

namespace sysmaker::esp {
port::Ble *ble()
{
    return nullptr;
}
}  // namespace sysmaker::esp

#endif  // CONFIG_BT_NIMBLE_ENABLED

#endif  // ESP_PLATFORM
