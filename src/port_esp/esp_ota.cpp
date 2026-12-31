// ESP-IDF port: firmware downloads (esp_https_ota) into the slot that isn't
// running, and rollback. The update steps and the portal reports are
// core/ota.cpp.
#include "port_esp/esp_port.h"

#if defined(ESP_PLATFORM)

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>

#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_https_ota.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "psa/crypto.h"

namespace sysmaker::esp {

namespace {

// The headers of the download that is running (one at a time).
const std::vector<std::pair<std::string, std::string>> *s_headers = nullptr;
// The slot the last download went into.
const esp_partition_t *s_target = nullptr;

esp_err_t add_headers(esp_http_client_handle_t client)
{
    if (s_headers != nullptr) {
        for (const auto &[name, value] : *s_headers) {
            esp_http_client_set_header(client, name.c_str(), value.c_str());
        }
    }
    return ESP_OK;
}

std::string field(const char *raw, size_t max)
{
    return std::string(raw, strnlen(raw, max));
}

port::OtaResult failed(esp_err_t err)
{
    port::OtaResult result;
    result.ok = false;
    result.error = esp_err_to_name(err);
    return result;
}

class EspDownload : public port::OtaDownload {
public:
    ~EspDownload() override
    {
        abort();
        s_headers = nullptr;
    }

    port::OtaResult begin(const std::string &url, const std::vector<std::pair<std::string, std::string>> &headers,
                          int timeout_ms) override
    {
        url_ = url;
        headers_ = headers;
        s_headers = &headers_;
        s_target = esp_ota_get_next_update_partition(nullptr);

        esp_http_client_config_t http = {};
        http.url = url_.c_str();
        http.crt_bundle_attach = esp_crt_bundle_attach;  // public CAs (Let's Encrypt for fw.sysmakerca.com)
        http.timeout_ms = timeout_ms;
        http.keep_alive_enable = true;
        http.buffer_size = 4096;
        http.buffer_size_tx = 2048;

        esp_https_ota_config_t config = {};
        config.http_config = &http;
        config.http_client_init_cb = add_headers;

        const esp_err_t err = esp_https_ota_begin(&config, &ota_);
        if (err != ESP_OK) {
            ota_ = nullptr;
            return failed(err);
        }
        return {};
    }

    bool image(std::string &project, std::string &version) override
    {
        esp_app_desc_t incoming = {};
        if (esp_https_ota_get_img_desc(ota_, &incoming) != ESP_OK) {
            return false;
        }
        project = field(incoming.project_name, sizeof incoming.project_name);
        version = field(incoming.version, sizeof incoming.version);
        return true;
    }

    int64_t image_size() override { return esp_https_ota_get_image_size(ota_); }

    bool step(port::OtaResult &result) override
    {
        const esp_err_t err = esp_https_ota_perform(ota_);
        if (err == ESP_ERR_HTTPS_OTA_IN_PROGRESS) {
            return true;
        }
        result.ok = err == ESP_OK;
        result.error = esp_err_to_name(err);
        return false;
    }

    size_t received() override
    {
        const int read = ota_ != nullptr ? esp_https_ota_get_image_len_read(ota_) : 0;
        if (read > 0) {
            received_ = static_cast<size_t>(read);
        }
        return received_;
    }

    bool complete() override { return esp_https_ota_is_complete_data_received(ota_); }

    port::OtaResult finish() override
    {
        received();
        const esp_err_t err = esp_https_ota_finish(ota_);  // validates the image and makes it the boot slot
        ota_ = nullptr;
        if (err != ESP_OK) {
            port::OtaResult result = failed(err);
            result.damaged = err == ESP_ERR_OTA_VALIDATE_FAILED;
            return result;
        }
        return {};
    }

    void abort() override
    {
        if (ota_ != nullptr) {
            esp_https_ota_abort(ota_);
            ota_ = nullptr;
        }
    }

private:
    esp_https_ota_handle_t ota_ = nullptr;
    std::string url_;
    std::vector<std::pair<std::string, std::string>> headers_;
    size_t received_ = 0;
};

class EspOta : public port::Ota {
public:
    std::unique_ptr<port::OtaDownload> download() override { return std::make_unique<EspDownload>(); }

    std::string written_sha256(size_t size) override
    {
        if (s_target == nullptr || psa_crypto_init() != PSA_SUCCESS) {
            return {};
        }
        psa_hash_operation_t hash = PSA_HASH_OPERATION_INIT;
        if (psa_hash_setup(&hash, PSA_ALG_SHA_256) != PSA_SUCCESS) {
            return {};
        }
        std::array<uint8_t, 4096> chunk{};
        for (size_t offset = 0; offset < size; offset += chunk.size()) {
            const size_t length = std::min(chunk.size(), size - offset);
            if (esp_partition_read(s_target, offset, chunk.data(), length) != ESP_OK ||
                psa_hash_update(&hash, chunk.data(), length) != PSA_SUCCESS) {
                psa_hash_abort(&hash);
                return {};
            }
        }
        std::array<uint8_t, 32> digest{};
        size_t digest_length = 0;
        if (psa_hash_finish(&hash, digest.data(), digest.size(), &digest_length) != PSA_SUCCESS) {
            return {};
        }
        std::string hex;
        char byte[3];
        for (const uint8_t value : digest) {
            snprintf(byte, sizeof byte, "%02x", value);
            hex += byte;
        }
        return hex;
    }

    void keep_running() override { esp_ota_set_boot_partition(esp_ota_get_running_partition()); }

    bool confirm() override
    {
        const esp_partition_t *running = esp_ota_get_running_partition();
        esp_ota_img_states_t state;
        if (esp_ota_get_state_partition(running, &state) == ESP_OK && state == ESP_OTA_IMG_PENDING_VERIFY) {
            ESP_ERROR_CHECK(esp_ota_mark_app_valid_cancel_rollback());
            return true;
        }
        return false;
    }
};

}  // namespace

port::Ota *ota()
{
    static EspOta ota;
    return &ota;
}

}  // namespace sysmaker::esp

#endif  // ESP_PLATFORM
