// Minimal DNS responder for the captive portal (RFC 1035 wire format).
//
// Replaces the IDF captive_portal example's dns_server, which drops queries
// that have the AD or CD flag set (it masks the flags without byte-swapping)
// and appends its answer after any EDNS record, so modern phones never
// resolve their connectivity-check host and never show the portal.
#include "captive_dns.h"

#include <cstddef>
#include <cstring>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

namespace {

constexpr const char *TAG = "dns";
constexpr uint16_t kPort = 53;
constexpr size_t kHeaderLen = 12;
constexpr size_t kAnswerLen = 16;      // name pointer, type, class, TTL, length, IPv4
constexpr uint16_t kTypeA = 1;
constexpr uint16_t kTypeAny = 255;
constexpr uint16_t kClassIn = 1;
constexpr uint8_t kTtlSeconds = 10;    // short, so nothing sticks once setup is done

uint32_t s_ip;  // network byte order

uint16_t read16(const uint8_t *p)
{
    return static_cast<uint16_t>(p[0] << 8 | p[1]);
}

void write16(uint8_t *p, uint16_t value)
{
    p[0] = static_cast<uint8_t>(value >> 8);
    p[1] = static_cast<uint8_t>(value & 0xFF);
}

struct Question {
    char name[96];
    uint16_t type;
    size_t end;  // offset just past the first question
};

// Reads the first question. False for anything that isn't a plain query.
bool parse_query(const uint8_t *msg, size_t len, Question &q)
{
    if (len < kHeaderLen) {
        return false;
    }
    const uint16_t flags = read16(msg + 2);
    const bool is_response = flags & 0x8000;
    const unsigned opcode = (flags >> 11) & 0xF;
    if (is_response || opcode != 0 || read16(msg + 4) == 0) {
        return false;
    }

    size_t pos = kHeaderLen;
    size_t name_len = 0;
    while (true) {
        if (pos >= len) {
            return false;
        }
        const uint8_t label = msg[pos];
        if (label == 0) {
            pos++;
            break;
        }
        if (label > 63 || pos + 1 + label > len) {
            return false;  // compression or a truncated packet: not in a normal query
        }
        if (name_len + label + 2 < sizeof q.name) {
            if (name_len > 0) {
                q.name[name_len++] = '.';
            }
            memcpy(q.name + name_len, msg + pos + 1, label);
            name_len += label;
        }
        pos += 1 + label;
    }
    q.name[name_len] = '\0';

    if (pos + 4 > len) {
        return false;
    }
    q.type = read16(msg + pos);
    const uint16_t qclass = read16(msg + pos + 2);
    if (qclass != kClassIn) {
        q.type = 0;  // answered, but with no records
    }
    q.end = pos + 4;
    return true;
}

// Reply = header + the question as asked + (for A lookups) one answer.
// The EDNS record a phone may have added is not echoed back.
size_t build_reply(const uint8_t *query, const Question &q, uint8_t *out, size_t out_size)
{
    const bool answer = q.type == kTypeA || q.type == kTypeAny;
    const size_t reply_len = q.end + (answer ? kAnswerLen : 0);
    if (reply_len > out_size) {
        return 0;
    }
    memcpy(out, query, q.end);
    const uint16_t rd = read16(query + 2) & 0x0100;
    write16(out + 2, 0x8000 | 0x0400 | rd | 0x0080);  // response, authoritative, RD echoed, RA, no error
    write16(out + 4, 1);                               // one question
    write16(out + 6, answer ? 1 : 0);                  // answers
    write16(out + 8, 0);                               // authority records
    write16(out + 10, 0);                              // additional records
    if (answer) {
        uint8_t *a = out + q.end;
        write16(a, 0xC000 | kHeaderLen);  // name: pointer to the question's name
        write16(a + 2, kTypeA);
        write16(a + 4, kClassIn);
        a[6] = 0;
        a[7] = 0;
        a[8] = 0;
        a[9] = kTtlSeconds;
        write16(a + 10, 4);
        memcpy(a + 12, &s_ip, 4);
    }
    return reply_len;
}

void dns_task(void *)
{
    const int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "socket failed: errno %d", errno);
        vTaskDelete(nullptr);
        return;
    }
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(kPort);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(sock, reinterpret_cast<sockaddr *>(&addr), sizeof addr) < 0) {
        ESP_LOGE(TAG, "bind to port 53 failed: errno %d", errno);
        close(sock);
        vTaskDelete(nullptr);
        return;
    }
    ESP_LOGI(TAG, "answering lookups on port 53");

    static uint8_t query[512];
    static uint8_t reply[512];
    while (true) {
        sockaddr_in from = {};
        socklen_t from_len = sizeof from;
        const int len = recvfrom(sock, query, sizeof query, 0, reinterpret_cast<sockaddr *>(&from), &from_len);
        if (len <= 0) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        Question q = {};
        if (!parse_query(query, static_cast<size_t>(len), q)) {
            continue;
        }
        const size_t n = build_reply(query, q, reply, sizeof reply);
        if (n > 0) {
            sendto(sock, reply, n, 0, reinterpret_cast<sockaddr *>(&from), from_len);
        }
        const bool answered = q.type == kTypeA || q.type == kTypeAny;
        ESP_LOGI(TAG, "%s type %u %s", q.name, q.type, answered ? "-> setup page" : "(no records)");
    }
}

}  // namespace

void captive_dns_start(uint32_t ip)
{
    s_ip = ip;
    xTaskCreate(dns_task, "captive_dns", 3072, nullptr, 5, nullptr);
}
