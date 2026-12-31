// Test helpers: a test CA made with OpenSSL at start, and the fake MQTT client.
#include "support.h"

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <chrono>
#include <memory>
#include <thread>

namespace test {

namespace {

struct Ca {
    EVP_PKEY *key = nullptr;
    X509 *certificate = nullptr;
};

std::string pem_of(X509 *certificate)
{
    BIO *bio = BIO_new(BIO_s_mem());
    PEM_write_bio_X509(bio, certificate);
    char *data = nullptr;
    const long length = BIO_get_mem_data(bio, &data);
    std::string out(data, static_cast<size_t>(length));
    BIO_free(bio);
    return out;
}

std::string pem_of(EVP_PKEY *key)
{
    BIO *bio = BIO_new(BIO_s_mem());
    PEM_write_bio_PrivateKey(bio, key, nullptr, nullptr, 0, nullptr, nullptr);
    char *data = nullptr;
    const long length = BIO_get_mem_data(bio, &data);
    std::string out(data, static_cast<size_t>(length));
    BIO_free(bio);
    return out;
}

X509 *issue(const Ca *ca, X509_NAME *subject, EVP_PKEY *public_key, bool self_signed)
{
    static long serial = 1;
    X509 *certificate = X509_new();
    X509_set_version(certificate, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(certificate), serial++);
    X509_gmtime_adj(X509_getm_notBefore(certificate), -60);
    X509_gmtime_adj(X509_getm_notAfter(certificate), 60L * 60 * 24 * 30);
    X509_set_subject_name(certificate, subject);
    X509_set_issuer_name(certificate, self_signed ? subject : X509_get_subject_name(ca->certificate));
    X509_set_pubkey(certificate, public_key);
    // OpenSSL 3 only trusts a CA that says it is one.
    X509V3_CTX context;
    X509V3_set_ctx_nodb(&context);
    X509V3_set_ctx(&context, self_signed ? certificate : ca->certificate, certificate, nullptr, nullptr, 0);
    const auto add = [&](int nid, const char *value) {
        X509_EXTENSION *extension = X509V3_EXT_conf_nid(nullptr, &context, nid, value);
        X509_add_ext(certificate, extension, -1);
        X509_EXTENSION_free(extension);
    };
    add(NID_basic_constraints, self_signed ? "critical,CA:TRUE" : "critical,CA:FALSE");
    add(NID_key_usage, self_signed ? "critical,keyCertSign,cRLSign" : "critical,digitalSignature");
    add(NID_subject_key_identifier, "hash");
    if (!self_signed) {
        add(NID_authority_key_identifier, "keyid:always");
        add(NID_ext_key_usage, "serverAuth,clientAuth");
    }
    X509_sign(certificate, self_signed ? public_key : ca->key, EVP_sha256());
    return certificate;
}

X509_NAME *name_with_cn(const std::string &cn)
{
    X509_NAME *name = X509_NAME_new();
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_UTF8, reinterpret_cast<const unsigned char *>(cn.c_str()), -1, -1, 0);
    return name;
}

const Ca &ca()
{
    static Ca made = [] {
        Ca c;
        c.key = EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "P-256");
        X509_NAME *name = name_with_cn("SysMaker Test CA");
        c.certificate = issue(nullptr, name, c.key, true);
        X509_NAME_free(name);
        return c;
    }();
    return made;
}

}  // namespace

Credentials make_credentials(const std::string &name)
{
    EVP_PKEY *key = EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "P-256");
    X509_NAME *subject = name_with_cn(name);
    X509 *certificate = issue(&ca(), subject, key, false);
    Credentials out{pem_of(key), pem_of(certificate)};
    X509_NAME_free(subject);
    X509_free(certificate);
    EVP_PKEY_free(key);
    return out;
}

std::string ca_pem()
{
    return pem_of(ca().certificate);
}

std::string sign_request(const std::string &csr_pem)
{
    BIO *bio = BIO_new_mem_buf(csr_pem.data(), static_cast<int>(csr_pem.size()));
    X509_REQ *request = PEM_read_bio_X509_REQ(bio, nullptr, nullptr, nullptr);
    BIO_free(bio);
    if (request == nullptr) {
        return "";
    }
    EVP_PKEY *public_key = X509_REQ_get_pubkey(request);
    std::string out;
    if (public_key != nullptr && X509_REQ_verify(request, public_key) == 1) {
        X509 *certificate = issue(&ca(), X509_REQ_get_subject_name(request), public_key, false);
        out = pem_of(certificate);
        X509_free(certificate);
    }
    EVP_PKEY_free(public_key);
    X509_REQ_free(request);
    return out;
}

bool verify(const std::string &certificate_pem, const std::string &message, const std::vector<uint8_t> &signature)
{
    BIO *bio = BIO_new_mem_buf(certificate_pem.data(), static_cast<int>(certificate_pem.size()));
    X509 *certificate = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
    BIO_free(bio);
    if (certificate == nullptr) {
        return false;
    }
    EVP_PKEY *key = X509_get_pubkey(certificate);
    EVP_MD_CTX *context = EVP_MD_CTX_new();
    const bool ok = key != nullptr && EVP_DigestVerifyInit(context, nullptr, EVP_sha256(), nullptr, key) == 1 &&
                    EVP_DigestVerify(context, signature.data(), signature.size(),
                                     reinterpret_cast<const unsigned char *>(message.data()), message.size()) == 1;
    EVP_MD_CTX_free(context);
    EVP_PKEY_free(key);
    X509_free(certificate);
    return ok;
}

std::vector<uint8_t> base64_decode(const std::string &text)
{
    std::vector<uint8_t> out((text.size() / 4 + 1) * 3);
    const int length = EVP_DecodeBlock(out.data(), reinterpret_cast<const unsigned char *>(text.data()),
                                       static_cast<int>(text.size()));
    if (length < 0) {
        return {};
    }
    size_t size = static_cast<size_t>(length);
    // EVP_DecodeBlock counts the padding's bytes too.
    for (size_t i = text.size(); i > 0 && text[i - 1] == '='; i--) {
        size--;
    }
    out.resize(size);
    return out;
}

// --- FakeMqtt ---------------------------------------------------------------------

bool FakeMqtt::start(const sysmaker::port::MqttConfig &c, sysmaker::port::MqttEvents *e)
{
    config = c;
    events = e;
    started = true;
    return true;
}

int FakeMqtt::enqueue(const std::string &topic, std::string_view payload, int qos, bool retain)
{
    int id;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        sent_.push_back({topic, std::string(payload), qos, retain});
        id = qos > 0 ? ++id_ : 0;
    }
    // The broker acknowledges QoS 1 a moment later, on the client's task.
    if (id > 0 && events != nullptr) {
        sysmaker::port::MqttEvents *to = events;
        std::thread([to, id] {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            to->on_published(id);
        }).detach();
    }
    return id;
}

int FakeMqtt::publish(const std::string &topic, std::string_view payload, int qos, bool retain)
{
    return enqueue(topic, payload, qos, retain);
}

void FakeMqtt::subscribe(const std::string &topic, int)
{
    std::lock_guard<std::mutex> lock(mutex_);
    subscriptions_.push_back(topic);
}

void FakeMqtt::disconnect()
{
    disconnected = true;
    if (events != nullptr) {
        events->on_disconnected();
    }
}

void FakeMqtt::connect()
{
    events->on_client_task();
    events->on_connected();
}

void FakeMqtt::deliver(const std::string &topic, const std::string &payload, bool retained)
{
    events->on_message(topic, payload, retained);
}

std::vector<FakeMqtt::Message> FakeMqtt::sent()
{
    std::lock_guard<std::mutex> lock(mutex_);
    return sent_;
}

FakeMqtt::Message FakeMqtt::last(const std::string &suffix)
{
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = sent_.rbegin(); it != sent_.rend(); ++it) {
        if (it->topic.size() >= suffix.size() &&
            it->topic.compare(it->topic.size() - suffix.size(), suffix.size(), suffix) == 0) {
            return *it;
        }
    }
    return {};
}

std::vector<std::string> FakeMqtt::subscriptions()
{
    std::lock_guard<std::mutex> lock(mutex_);
    return subscriptions_;
}

}  // namespace test
