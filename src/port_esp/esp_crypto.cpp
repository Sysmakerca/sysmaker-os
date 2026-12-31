// ESP-IDF port: SHA-256, ECDSA P-256 signatures (the claim), new keys with a
// certificate request (serial provisioning) and the certificate check, with
// PSA Crypto and mbedTLS 4.
#include "port_esp/esp_port.h"

#if defined(ESP_PLATFORM)

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "esp_random.h"
#include "mbedtls/pk.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/x509_csr.h"
#include "psa/crypto.h"

namespace sysmaker::esp {

namespace {

std::string code(int rc)
{
    char text[16];
    snprintf(text, sizeof text, "-0x%04x", static_cast<unsigned>(-rc));
    return text;
}

// PEM text: the length mbedTLS wants includes the terminating NUL.
int parse_key(mbedtls_pk_context &key, const std::string &pem)
{
    return mbedtls_pk_parse_key(&key, reinterpret_cast<const unsigned char *>(pem.c_str()), pem.size() + 1, nullptr, 0);
}

// The CN of a distinguished name in mbedTLS's text form ("C=CA, CN=...").
std::string common_name(const char *dn)
{
    const std::string text(dn);
    size_t start = 0;
    while (start < text.size()) {
        if (text.compare(start, 3, "CN=") == 0) {
            const size_t end = text.find(", ", start);
            return text.substr(start + 3, end == std::string::npos ? std::string::npos : end - start - 3);
        }
        const size_t next = text.find(", ", start);
        if (next == std::string::npos) {
            break;
        }
        start = next + 2;
    }
    return {};
}

class EspCrypto : public port::Crypto {
public:
    bool sha256(const void *data, size_t length, std::array<uint8_t, 32> &digest) override
    {
        if (!init()) {
            return false;
        }
        size_t digest_length = 0;
        return psa_hash_compute(PSA_ALG_SHA_256, static_cast<const uint8_t *>(data), length, digest.data(),
                                digest.size(), &digest_length) == PSA_SUCCESS &&
               digest_length == digest.size();
    }

    bool sign(const std::string &key_pem, const std::array<uint8_t, 32> &digest, std::vector<uint8_t> &der,
              std::string &error) override
    {
        if (!init()) {
            error = "no crypto";
            return false;
        }
        mbedtls_pk_context key;
        mbedtls_pk_init(&key);
        int rc = parse_key(key, key_pem);
        der.assign(MBEDTLS_PK_SIGNATURE_MAX_SIZE, 0);
        size_t length = 0;
        if (rc == 0) {
            rc = mbedtls_pk_sign(&key, MBEDTLS_MD_SHA256, digest.data(), digest.size(), der.data(), der.size(), &length);
        }
        mbedtls_pk_free(&key);
        if (rc != 0) {
            der.clear();
            error = code(rc);
            return false;
        }
        der.resize(length);
        return true;
    }

    bool make_key(const std::string &name, std::string &key_pem, std::string &csr_pem, std::string &error) override
    {
#if !defined(MBEDTLS_X509_CSR_WRITE_C)
        (void)name;
        (void)key_pem;
        (void)csr_pem;
        error = "this firmware can't write certificate requests (MBEDTLS_X509_CSR_WRITE_C)";
        return false;
#else
        if (!init()) {
            error = "no crypto";
            return false;
        }
        psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
        psa_set_key_type(&attributes, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
        psa_set_key_bits(&attributes, 256);
        psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_SIGN_HASH | PSA_KEY_USAGE_SIGN_MESSAGE | PSA_KEY_USAGE_EXPORT);
        psa_set_key_algorithm(&attributes, PSA_ALG_ECDSA(PSA_ALG_SHA_256));
        mbedtls_svc_key_id_t id = MBEDTLS_SVC_KEY_ID_INIT;
        psa_status_t status = psa_generate_key(&attributes, &id);
        psa_reset_key_attributes(&attributes);
        if (status != PSA_SUCCESS) {
            error = "key generation failed (" + std::to_string(static_cast<int>(status)) + ")";
            return false;
        }

        mbedtls_pk_context key;
        mbedtls_pk_init(&key);
        int rc = mbedtls_pk_copy_from_psa(id, &key);
        psa_destroy_key(id);

        std::vector<unsigned char> buffer(4096, 0);
        if (rc == 0) {
            rc = mbedtls_pk_write_key_pem(&key, buffer.data(), buffer.size());
            if (rc == 0) {
                key_pem.assign(reinterpret_cast<const char *>(buffer.data()));
            }
        }
        if (rc == 0) {
            mbedtls_x509write_csr csr;
            mbedtls_x509write_csr_init(&csr);
            mbedtls_x509write_csr_set_md_alg(&csr, MBEDTLS_MD_SHA256);
            mbedtls_x509write_csr_set_key(&csr, &key);
            const std::string subject = "CN=" + name;
            rc = mbedtls_x509write_csr_set_subject_name(&csr, subject.c_str());
            if (rc == 0) {
                std::fill(buffer.begin(), buffer.end(), 0);
                rc = mbedtls_x509write_csr_pem(&csr, buffer.data(), buffer.size());
                if (rc == 0) {
                    csr_pem.assign(reinterpret_cast<const char *>(buffer.data()));
                }
            }
            mbedtls_x509write_csr_free(&csr);
        }
        mbedtls_pk_free(&key);
        std::fill(buffer.begin(), buffer.end(), 0);  // the private key was in it
        if (rc != 0) {
            key_pem.clear();
            csr_pem.clear();
            error = code(rc);
            return false;
        }
        return true;
#endif
    }

    bool certificate_matches(const std::string &key_pem, const std::string &certificate_pem, std::string &name,
                             std::string &error) override
    {
        if (!init()) {
            error = "no crypto";
            return false;
        }
        mbedtls_x509_crt certificate;
        mbedtls_x509_crt_init(&certificate);
        mbedtls_pk_context key;
        mbedtls_pk_init(&key);
        bool matches = false;
        int rc = mbedtls_x509_crt_parse(&certificate, reinterpret_cast<const unsigned char *>(certificate_pem.c_str()),
                                        certificate_pem.size() + 1);
        if (rc != 0) {
            error = "the certificate doesn't parse (" + code(rc) + ")";
        } else if ((rc = parse_key(key, key_pem)) != 0) {
            error = "the key doesn't parse (" + code(rc) + ")";
        } else if ((rc = mbedtls_pk_check_pair(&certificate.pk, &key)) != 0) {
            error = "the certificate is for another key";
        } else {
            char dn[256] = "";
            if (mbedtls_x509_dn_gets(dn, sizeof dn, &certificate.subject) > 0) {
                name = common_name(dn);
            }
            matches = true;
        }
        mbedtls_pk_free(&key);
        mbedtls_x509_crt_free(&certificate);
        return matches;
    }

    void random(void *out, size_t length) override { esp_fill_random(out, length); }

private:
    static bool init() { return psa_crypto_init() == PSA_SUCCESS; }
};

}  // namespace

port::Crypto *crypto()
{
    static EspCrypto crypto;
    return &crypto;
}

}  // namespace sysmaker::esp

#endif  // ESP_PLATFORM
