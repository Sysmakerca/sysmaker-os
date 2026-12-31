// Host port: crypto with OpenSSL 3 (SHA-256, ECDSA P-256, keys and
// certificate requests, the certificate check).
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/x509.h>

#include "host_port.h"

namespace sysmaker::host {

namespace {

std::string bio_text(BIO *bio)
{
    char *data = nullptr;
    const long length = BIO_get_mem_data(bio, &data);
    return std::string(data, static_cast<size_t>(length));
}

EVP_PKEY *read_key(const std::string &pem)
{
    BIO *bio = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
    EVP_PKEY *key = PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr);
    BIO_free(bio);
    return key;
}

std::string openssl_error(const char *what)
{
    const unsigned long code = ERR_get_error();
    char text[200] = "";
    if (code != 0) {
        ERR_error_string_n(code, text, sizeof text);
    }
    return std::string(what) + (code != 0 ? std::string(" (") + text + ")" : std::string());
}

class HostCrypto : public port::Crypto {
public:
    bool sha256(const void *data, size_t length, std::array<uint8_t, 32> &digest) override
    {
        unsigned int size = 0;
        return EVP_Digest(data, length, digest.data(), &size, EVP_sha256(), nullptr) == 1 && size == digest.size();
    }

    bool sign(const std::string &key_pem, const std::array<uint8_t, 32> &digest, std::vector<uint8_t> &der,
              std::string &error) override
    {
        EVP_PKEY *key = read_key(key_pem);
        if (key == nullptr) {
            error = openssl_error("the key doesn't parse");
            return false;
        }
        EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new(key, nullptr);
        size_t length = 0;
        bool ok = ctx != nullptr && EVP_PKEY_sign_init(ctx) == 1 &&
                  EVP_PKEY_sign(ctx, nullptr, &length, digest.data(), digest.size()) == 1;
        if (ok) {
            der.resize(length);
            ok = EVP_PKEY_sign(ctx, der.data(), &length, digest.data(), digest.size()) == 1;
            der.resize(length);
        }
        if (!ok) {
            error = openssl_error("signing failed");
        }
        EVP_PKEY_CTX_free(ctx);
        EVP_PKEY_free(key);
        return ok;
    }

    bool make_key(const std::string &name, std::string &key_pem, std::string &csr_pem, std::string &error) override
    {
        EVP_PKEY *key = EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "P-256");
        if (key == nullptr) {
            error = openssl_error("key generation failed");
            return false;
        }
        X509_REQ *request = X509_REQ_new();
        X509_NAME *subject = X509_NAME_new();
        bool ok = request != nullptr && subject != nullptr &&
                  X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_UTF8,
                                             reinterpret_cast<const unsigned char *>(name.c_str()), -1, -1, 0) == 1 &&
                  X509_REQ_set_version(request, 0) == 1 && X509_REQ_set_subject_name(request, subject) == 1 &&
                  X509_REQ_set_pubkey(request, key) == 1 && X509_REQ_sign(request, key, EVP_sha256()) > 0;
        if (ok) {
            BIO *key_bio = BIO_new(BIO_s_mem());
            BIO *csr_bio = BIO_new(BIO_s_mem());
            ok = PEM_write_bio_PrivateKey(key_bio, key, nullptr, nullptr, 0, nullptr, nullptr) == 1 &&
                 PEM_write_bio_X509_REQ(csr_bio, request) == 1;
            if (ok) {
                key_pem = bio_text(key_bio);
                csr_pem = bio_text(csr_bio);
            }
            BIO_free(key_bio);
            BIO_free(csr_bio);
        }
        if (!ok) {
            error = openssl_error("the certificate request failed");
        }
        X509_NAME_free(subject);
        X509_REQ_free(request);
        EVP_PKEY_free(key);
        return ok;
    }

    bool certificate_matches(const std::string &key_pem, const std::string &certificate_pem, std::string &name,
                             std::string &error) override
    {
        BIO *bio = BIO_new_mem_buf(certificate_pem.data(), static_cast<int>(certificate_pem.size()));
        X509 *certificate = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
        BIO_free(bio);
        if (certificate == nullptr) {
            error = "the certificate doesn't parse";
            return false;
        }
        EVP_PKEY *key = read_key(key_pem);
        bool ok = false;
        if (key == nullptr) {
            error = "the key doesn't parse";
        } else if (X509_check_private_key(certificate, key) != 1) {
            error = "the certificate is for another key";
        } else {
            char cn[256] = "";
            if (X509_NAME_get_text_by_NID(X509_get_subject_name(certificate), NID_commonName, cn, sizeof cn) > 0) {
                name = cn;
            }
            ok = true;
        }
        ERR_clear_error();
        EVP_PKEY_free(key);
        X509_free(certificate);
        return ok;
    }

    void random(void *out, size_t length) override { RAND_bytes(static_cast<unsigned char *>(out), static_cast<int>(length)); }
};

}  // namespace

port::Crypto *crypto()
{
    static HostCrypto crypto;
    return &crypto;
}

}  // namespace sysmaker::host
