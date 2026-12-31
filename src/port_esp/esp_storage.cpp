// ESP-IDF port: storage. Settings are NVS namespaces of the main "nvs"
// partition; the factory data is the "fctry" NVS partition, namespace
// "device" (id, product, hw_rev, channel, mqtt_cert, mqtt_key), which
// tools/provision.sh or serial provisioning writes.
#include "port_esp/esp_port.h"

#if defined(ESP_PLATFORM)

#include <algorithm>
#include <array>

#include "esp_log.h"
#include "esp_partition.h"
#include "nvs.h"
#include "nvs_flash.h"

namespace sysmaker::esp {

namespace {

constexpr const char *kFactoryPartition = "fctry";
constexpr const char *kFactoryNamespace = "device";

// An open NVS namespace, closed when it goes.
class Handle {
public:
    Handle(const char *space, nvs_open_mode_t mode) : ok_(nvs_open(space, mode, &handle_) == ESP_OK) {}
    Handle(const char *partition, const char *space, nvs_open_mode_t mode)
        : ok_(nvs_open_from_partition(partition, space, mode, &handle_) == ESP_OK)
    {
    }
    ~Handle()
    {
        if (ok_) {
            nvs_close(handle_);
        }
    }
    Handle(const Handle &) = delete;
    Handle &operator=(const Handle &) = delete;
    bool ok() const { return ok_; }
    nvs_handle_t get() const { return handle_; }
    bool commit(esp_err_t err) const { return err == ESP_OK && nvs_commit(handle_) == ESP_OK; }

private:
    nvs_handle_t handle_ = 0;
    bool ok_;
};

bool read_string(nvs_handle_t handle, const char *key, std::string &value, size_t max)
{
    size_t length = 0;  // including the terminating NUL
    if (nvs_get_str(handle, key, nullptr, &length) != ESP_OK || length == 0 || length > max + 1) {
        return false;
    }
    std::string text(length, '\0');
    if (nvs_get_str(handle, key, text.data(), &length) != ESP_OK) {
        return false;
    }
    text.resize(length - 1);
    value = std::move(text);
    return true;
}

std::string factory_string(nvs_handle_t handle, const char *key, size_t max = 64)
{
    std::string value;
    return read_string(handle, key, value, max) ? value : std::string();
}

bool is_blank(const esp_partition_t *partition)
{
    std::array<uint8_t, 64> head{};
    if (esp_partition_read(partition, 0, head.data(), head.size()) != ESP_OK) {
        return true;
    }
    return std::all_of(head.begin(), head.end(), [](uint8_t byte) { return byte == 0xFF; });
}

class EspStorage : public port::Storage {
public:
#define NVS_INT(name, type, nvs_name)                                                    \
    bool get_##name(const char *space, const char *key, type &value) override           \
    {                                                                                    \
        Handle handle(space, NVS_READONLY);                                              \
        return handle.ok() && nvs_get_##nvs_name(handle.get(), key, &value) == ESP_OK;   \
    }                                                                                    \
    bool set_##name(const char *space, const char *key, type value) override            \
    {                                                                                    \
        Handle handle(space, NVS_READWRITE);                                             \
        return handle.ok() && handle.commit(nvs_set_##nvs_name(handle.get(), key, value)); \
    }

    NVS_INT(u8, uint8_t, u8)
    NVS_INT(u16, uint16_t, u16)
    NVS_INT(u32, uint32_t, u32)
    NVS_INT(i32, int32_t, i32)
    NVS_INT(i64, int64_t, i64)
#undef NVS_INT

    bool get_string(const char *space, const char *key, std::string &value, size_t max) override
    {
        Handle handle(space, NVS_READONLY);
        return handle.ok() && read_string(handle.get(), key, value, max);
    }

    bool get_blob(const char *space, const char *key, std::vector<uint8_t> &value) override
    {
        Handle handle(space, NVS_READONLY);
        size_t length = 0;
        if (!handle.ok() || nvs_get_blob(handle.get(), key, nullptr, &length) != ESP_OK) {
            return false;
        }
        std::vector<uint8_t> data(length);
        if (nvs_get_blob(handle.get(), key, data.data(), &length) != ESP_OK) {
            return false;
        }
        data.resize(length);
        value = std::move(data);
        return true;
    }

    bool set_string(const char *space, const char *key, std::string_view value) override
    {
        Handle handle(space, NVS_READWRITE);
        const std::string text(value);
        return handle.ok() && handle.commit(nvs_set_str(handle.get(), key, text.c_str()));
    }

    bool set_blob(const char *space, const char *key, const void *data, size_t length) override
    {
        Handle handle(space, NVS_READWRITE);
        return handle.ok() && handle.commit(nvs_set_blob(handle.get(), key, data, length));
    }

    bool erase(const char *space, const char *key) override
    {
        Handle handle(space, NVS_READWRITE);
        return handle.ok() && handle.commit(nvs_erase_key(handle.get(), key));
    }

    bool erase_all(const char *space) override
    {
        Handle handle(space, NVS_READWRITE);
        return handle.ok() && handle.commit(nvs_erase_all(handle.get()));
    }

    port::FactoryRead read_factory(port::FactoryData &out) override
    {
        const esp_partition_t *partition =
            esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, kFactoryPartition);
        if (partition == nullptr) {
            return port::FactoryRead::NoPartition;
        }
        if (is_blank(partition)) {
            return port::FactoryRead::Blank;
        }
        esp_err_t err = nvs_flash_init_partition(kFactoryPartition);
        if (err != ESP_OK) {
            ESP_LOGE("identity", "can't read the factory data (%s)", esp_err_to_name(err));
            return port::FactoryRead::Unreadable;
        }
        {
            Handle handle(kFactoryPartition, kFactoryNamespace, NVS_READONLY);
            if (handle.ok()) {
                out.device_id = factory_string(handle.get(), "id");
                out.product = factory_string(handle.get(), "product");
                out.hardware_revision = factory_string(handle.get(), "hw_rev");
                out.channel = factory_string(handle.get(), "channel");
                out.mqtt_certificate = factory_string(handle.get(), "mqtt_cert", 4000);
                out.mqtt_key = factory_string(handle.get(), "mqtt_key", 4000);
                err = ESP_OK;
            } else {
                err = ESP_ERR_NVS_NOT_FOUND;
            }
        }
        nvs_flash_deinit_partition(kFactoryPartition);
        if (err != ESP_OK) {
            ESP_LOGE("identity", "factory data has no \"%s\" namespace (%s)", kFactoryNamespace, esp_err_to_name(err));
            return port::FactoryRead::NoNamespace;
        }
        return port::FactoryRead::Ok;
    }

    bool write_factory(const port::FactoryData &data) override
    {
        const esp_partition_t *partition =
            esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, kFactoryPartition);
        if (partition == nullptr) {
            ESP_LOGE("provision", "no \"%s\" partition", kFactoryPartition);
            return false;
        }
        esp_err_t err = nvs_flash_erase_partition(kFactoryPartition);
        if (err == ESP_OK) {
            err = nvs_flash_init_partition(kFactoryPartition);
        }
        if (err != ESP_OK) {
            ESP_LOGE("provision", "can't prepare the factory data (%s)", esp_err_to_name(err));
            return false;
        }
        bool written = false;
        {
            Handle handle(kFactoryPartition, kFactoryNamespace, NVS_READWRITE);
            if (handle.ok()) {
                const nvs_handle_t h = handle.get();
                written = nvs_set_str(h, "id", data.device_id.c_str()) == ESP_OK &&
                          nvs_set_str(h, "product", data.product.c_str()) == ESP_OK &&
                          nvs_set_str(h, "hw_rev", data.hardware_revision.c_str()) == ESP_OK &&
                          nvs_set_str(h, "channel", data.channel.c_str()) == ESP_OK &&
                          nvs_set_str(h, "mqtt_cert", data.mqtt_certificate.c_str()) == ESP_OK &&
                          nvs_set_str(h, "mqtt_key", data.mqtt_key.c_str()) == ESP_OK && nvs_commit(h) == ESP_OK;
            }
        }
        nvs_flash_deinit_partition(kFactoryPartition);
        if (!written) {
            ESP_LOGE("provision", "couldn't write the factory data");
        }
        return written;
    }
};

}  // namespace

port::Storage *storage()
{
    static EspStorage storage;
    return &storage;
}

}  // namespace sysmaker::esp

#endif  // ESP_PLATFORM
