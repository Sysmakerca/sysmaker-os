// Claiming: the customer's app, on the board's setup network (or over
// Bluetooth in setup mode), gets a nonce from the portal and has the board
// sign it. The portal checks the signature against the board's certificate,
// so the claim proves the phone was at the board.
//
// The signature is ECDSA P-256 over SHA-256 of the UTF-8 bytes
// "sysmaker-claim:<device ID>:<nonce>", made with the board's MQTT private key
// (factory data), DER-encoded, then base64.
#include <algorithm>

#include "core/internal.h"

namespace sysmaker::core {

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

std::string base64_encode(const uint8_t *data, size_t length)
{
    static constexpr char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((length + 2) / 3 * 4);
    for (size_t i = 0; i < length; i += 3) {
        const uint32_t a = data[i];
        const uint32_t b = i + 1 < length ? data[i + 1] : 0;
        const uint32_t c = i + 2 < length ? data[i + 2] : 0;
        const uint32_t triple = (a << 16) | (b << 8) | c;
        out += kAlphabet[(triple >> 18) & 0x3F];
        out += kAlphabet[(triple >> 12) & 0x3F];
        out += i + 1 < length ? kAlphabet[(triple >> 6) & 0x3F] : '=';
        out += i + 2 < length ? kAlphabet[triple & 0x3F] : '=';
    }
    return out;
}

std::string claim_signature(std::string_view nonce)
{
    const DeviceIdentity &device = identity();
    if (!device.has_mqtt_credentials() || P().crypto == nullptr) {
        return {};
    }
    const std::string message = "sysmaker-claim:" + device.device_id + ":" + std::string(nonce);
    std::array<uint8_t, 32> hash{};
    if (!P().crypto->sha256(message.data(), message.size(), hash)) {
        SM_LOGE(TAG, "SHA-256 failed");
        return {};
    }
    std::vector<uint8_t> signature;
    std::string error;
    if (!P().crypto->sign(device.mqtt_key, hash, signature, error)) {
        SM_LOGE(TAG, "couldn't sign the claim (%s)", error.c_str());
        return {};
    }
    SM_LOGI(TAG, "claim signed");
    return base64_encode(signature.data(), signature.size());
}

}  // namespace sysmaker::core
