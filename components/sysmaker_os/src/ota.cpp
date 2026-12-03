// Installs the firmware the platform sends (cmd/firmware) into the inactive app
// slot. Before the board switches to it, the image must be this project's, the
// version asked for, and the exact file: its size and SHA-256 must match the
// release's. Each download request says which board is asking (device ID,
// hardware revision, running version), so the firmware server's log shows it.
// The bootloader's rollback (net.cpp confirm_firmware) covers an image that
// installs fine but doesn't come up. Once installed, the board restarts with
// restart_board("firmware update"), which tells the portal first.
#include "ota.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <mutex>
#include <string>

#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_https_ota.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "psa/crypto.h"

#include "device_identity.h"
#include "mqtt_link.h"

namespace {

constexpr const char *TAG = "ota";

std::mutex s_mutex;
std::string s_status = "No update since the board started.";
std::atomic<bool> s_running{false};
OtaReporter s_reporter = nullptr;
OtaRequest s_request;  // the one running; only touched while s_running

void set_status(const std::string &text)
{
    ESP_LOGI(TAG, "%s", text.c_str());
    std::lock_guard<std::mutex> lock(s_mutex);
    s_status = text;
}

void report(const OtaRequest &request, const char *state, int progress = 0, const std::string &error = {})
{
    if (s_reporter != nullptr) {
        s_reporter(request, state, progress, error);
    }
}

void fail(const OtaRequest &request, const std::string &reason)
{
    set_status("Update to " + request.version + " failed: " + reason + " The current firmware is unchanged.");
    report(request, "failed", 0, reason);
}

std::string field(const char *raw, size_t max_len)
{
    return std::string(raw, strnlen(raw, max_len));
}

// Runs on every request the update makes, before it's sent.
esp_err_t add_identity_headers(esp_http_client_handle_t client)
{
    const DeviceIdentity &device = identity();
    if (device.provisioned()) {
        esp_http_client_set_header(client, "X-SysMaker-Device-Id", device.device_id.c_str());
        esp_http_client_set_header(client, "X-SysMaker-Hardware-Revision", device.hardware_revision.c_str());
    }
    esp_http_client_set_header(client, "X-SysMaker-Firmware-Version", esp_app_get_description()->version);
    return ESP_OK;
}

// SHA-256 of the first `size` bytes of the partition, as lower-case hex.
std::string partition_sha256(const esp_partition_t *partition, size_t size)
{
    if (psa_crypto_init() != PSA_SUCCESS) {
        return {};
    }
    psa_hash_operation_t hash = PSA_HASH_OPERATION_INIT;
    if (psa_hash_setup(&hash, PSA_ALG_SHA_256) != PSA_SUCCESS) {
        return {};
    }
    std::array<uint8_t, 4096> chunk{};
    for (size_t offset = 0; offset < size; offset += chunk.size()) {
        const size_t length = std::min(chunk.size(), size - offset);
        if (esp_partition_read(partition, offset, chunk.data(), length) != ESP_OK ||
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

// A download that broke (connection, timeout) is worth trying again; a wrong
// or damaged file isn't.
enum class Outcome { Installed, Retry, Failed };

constexpr int kAttempts = 3;
constexpr int kRetryDelaysMs[] = {10000, 30000};

Outcome try_update(const OtaRequest &request, std::string &reason)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *target = esp_ota_get_next_update_partition(nullptr);

    esp_http_client_config_t http = {};
    http.url = request.url.c_str();
    http.crt_bundle_attach = esp_crt_bundle_attach;  // public CAs (Let's Encrypt for fw.sysmakerca.com)
    http.timeout_ms = 20000;
    http.keep_alive_enable = true;
    http.buffer_size = 4096;
    http.buffer_size_tx = 2048;

    esp_https_ota_config_t config = {};
    config.http_config = &http;
    config.http_client_init_cb = add_identity_headers;

    set_status("Downloading version " + request.version + "...");
    report(request, "downloading", 0);
    esp_https_ota_handle_t ota = nullptr;
    esp_err_t err = esp_https_ota_begin(&config, &ota);
    if (err != ESP_OK) {
        reason = std::string("couldn't download it (") + esp_err_to_name(err) + ").";
        return Outcome::Retry;
    }

    esp_app_desc_t incoming = {};
    if (esp_https_ota_get_img_desc(ota, &incoming) != ESP_OK) {
        esp_https_ota_abort(ota);
        reason = "the file isn't firmware for this chip.";
        return Outcome::Failed;
    }
    const std::string project = field(esp_app_get_description()->project_name, sizeof incoming.project_name);
    const std::string incoming_project = field(incoming.project_name, sizeof incoming.project_name);
    const std::string incoming_version = field(incoming.version, sizeof incoming.version);
    if (incoming_project != project) {
        esp_https_ota_abort(ota);
        reason = "the file is firmware for \"" + incoming_project + "\".";
        return Outcome::Failed;
    }
    if (incoming_version != request.version) {
        esp_https_ota_abort(ota);
        reason = "the file is version " + incoming_version + ", not " + request.version + ".";
        return Outcome::Failed;
    }

    const int total = request.size > 0 ? static_cast<int>(request.size) : esp_https_ota_get_image_size(ota);
    int shown = 0;
    while ((err = esp_https_ota_perform(ota)) == ESP_ERR_HTTPS_OTA_IN_PROGRESS) {
        if (total > 0) {
            const int percent = static_cast<int>(100LL * esp_https_ota_get_image_len_read(ota) / total);
            if (percent / 10 > shown / 10) {
                shown = percent;
                set_status("Downloading version " + request.version + ": " + std::to_string(percent) + "%");
                report(request, "downloading", percent);
            }
        }
    }
    if (err != ESP_OK || !esp_https_ota_is_complete_data_received(ota)) {
        esp_https_ota_abort(ota);
        reason = std::string("the download was interrupted at ") + std::to_string(shown) + "% (" + esp_err_to_name(err) + ").";
        return Outcome::Retry;
    }
    const size_t received = static_cast<size_t>(esp_https_ota_get_image_len_read(ota));

    err = esp_https_ota_finish(ota);  // validates the image and makes it the boot slot
    if (err != ESP_OK) {
        reason = err == ESP_ERR_OTA_VALIDATE_FAILED ? std::string("the downloaded image is damaged.")
                                                    : std::string("couldn't finish it (") + esp_err_to_name(err) + ").";
        return Outcome::Failed;
    }

    // The exact release file, or back to the running firmware.
    const std::string sha256 = partition_sha256(target, received);
    if ((request.size > 0 && received != request.size) || sha256 != request.sha256) {
        esp_ota_set_boot_partition(running);
        reason = "the download doesn't match the release (size " + std::to_string(received) + ", SHA-256 " +
                 (sha256.empty() ? std::string("unknown") : sha256.substr(0, 12)) + "...).";
        return Outcome::Failed;
    }
    return Outcome::Installed;
}

void run_update(const OtaRequest &request)
{
    for (int attempt = 1;; attempt++) {
        std::string reason;
        const Outcome outcome = try_update(request, reason);
        if (outcome == Outcome::Installed) {
            break;
        }
        if (outcome == Outcome::Failed || attempt == kAttempts) {
            fail(request, attempt > 1 ? reason + " (tried " + std::to_string(attempt) + " times)" : reason);
            return;
        }
        const int delay = kRetryDelaysMs[attempt - 1];
        set_status("Download of " + request.version + " broke: " + reason + " Trying again in " + std::to_string(delay / 1000) + " s.");
        vTaskDelay(pdMS_TO_TICKS(delay));
    }

    set_status("Installed version " + request.version + ". Restarting...");
    report(request, "restarting", 100);
    vTaskDelay(pdMS_TO_TICKS(1500));  // let the page show it
    restart_board("firmware update");  // the report goes out before the goodbye
}

void ota_task(void *)
{
    run_update(s_request);
    s_running = false;
    vTaskDelete(nullptr);
}

}  // namespace

void ota_set_reporter(OtaReporter reporter)
{
    s_reporter = reporter;
}

bool ota_install(const OtaRequest &request)
{
    bool expected = false;
    if (!s_running.compare_exchange_strong(expected, true)) {
        return false;
    }
    s_request = request;
    // TLS needs a large stack.
    if (xTaskCreate(ota_task, "ota", 8192, nullptr, 5, nullptr) != pdPASS) {
        s_running = false;
        fail(request, "not enough memory to start the update.");
        return false;
    }
    return true;
}

bool ota_running()
{
    return s_running;
}

std::string ota_status()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_status;
}
