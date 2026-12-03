// Signs a claim nonce with the board's MQTT key (claim.h).
#include "claim.h"

#include <algorithm>
#include <array>

#include "esp_log.h"
#include "mbedtls/base64.h"
#include "mbedtls/pk.h"
#include "psa/crypto.h"

#include "device_identity.h"

namespace {

constexpr const char *TAG = "claim";
constexpr size_t kMinNonce = 16;
constexpr size_t kMaxNonce = 64;

bool nonce_char(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
}

}  // namespace

bool claim_nonce_valid(std::string_view nonce)
{
    return nonce.size() >= kMinNonce && nonce.size() <= kMaxNonce && std::all_of(nonce.begin(), nonce.end(), nonce_char);
}

std::string claim_signature(std::string_view nonce)
{
    const DeviceIdentity &device = identity();
    if (!device.has_mqtt_credentials()) {
        return {};
    }

    const std::string message = "sysmaker-claim:" + device.device_id + ":" + std::string(nonce);
    std::array<uint8_t, PSA_HASH_LENGTH(PSA_ALG_SHA_256)> hash{};
    size_t hash_length = 0;
    psa_status_t status = psa_hash_compute(PSA_ALG_SHA_256, reinterpret_cast<const uint8_t *>(message.data()),
                                           message.size(), hash.data(), hash.size(), &hash_length);
    if (status != PSA_SUCCESS) {
        ESP_LOGE(TAG, "SHA-256 failed (%d)", static_cast<int>(status));
        return {};
    }

    mbedtls_pk_context key;
    mbedtls_pk_init(&key);
    // PEM: the length includes the terminating NUL.
    int rc = mbedtls_pk_parse_key(&key, reinterpret_cast<const unsigned char *>(device.mqtt_key.c_str()),
                                  device.mqtt_key.size() + 1, nullptr, 0);
    std::array<unsigned char, MBEDTLS_PK_SIGNATURE_MAX_SIZE> signature{};
    size_t signature_length = 0;
    if (rc == 0) {
        rc = mbedtls_pk_sign(&key, MBEDTLS_MD_SHA256, hash.data(), hash_length, signature.data(), signature.size(),
                             &signature_length);
    }
    mbedtls_pk_free(&key);
    if (rc != 0) {
        ESP_LOGE(TAG, "couldn't sign the claim (-0x%04x)", static_cast<unsigned>(-rc));
        return {};
    }

    std::array<unsigned char, (MBEDTLS_PK_SIGNATURE_MAX_SIZE + 2) / 3 * 4 + 1> base64{};
    size_t base64_length = 0;
    if (mbedtls_base64_encode(base64.data(), base64.size(), &base64_length, signature.data(), signature_length) != 0) {
        return {};
    }
    ESP_LOGI(TAG, "claim signed");
    return std::string(reinterpret_cast<const char *>(base64.data()), base64_length);
}
