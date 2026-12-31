// Crash reports. On a crash (panic, watchdog) the port keeps what happened
// (ESP-IDF: a core dump in the coredump partition). On the next boot its
// summary is read, and the MQTT link sends it on .../crash once connected:
//   {"firmware":"0.6.0","elf_sha256":"…","task":"mqtt_task","pc":"0x…",
//    "cause":28,"cause_text":"LoadProhibited","vaddr":"0x…",
//    "backtrace":["0x…",…],"corrupted":false,"panic_reason":"…","ts":…,"uptime":…}
// "firmware" is null when the dump is from another build than the running one
// (elf_sha256 says which); "ts" and "uptime" are when it crashed, when known.
// The dump is erased only once the broker has acknowledged the report. A board
// without the partition (or a port without crash reports) just has none.
#include <cinttypes>
#include <cstdio>

#include "core/internal.h"

namespace sysmaker::core {

namespace {

constexpr const char *TAG = "crash_report";

std::mutex s_mutex;
std::string s_report;

std::string hex(uint32_t value)
{
    char text[11];
    snprintf(text, sizeof text, "0x%08" PRIx32, value);
    return text;
}

}  // namespace

void crash_report_load()
{
    if (P().crash == nullptr) {
        return;
    }
    const std::optional<port::CrashSummary> crash = P().crash->load();
    if (!crash) {
        return;  // no crash since the last report
    }
    cJSON *report = cJSON_CreateObject();
    if (crash->same_build) {
        cJSON_AddStringToObject(report, "firmware", firmware().version.c_str());
    } else {
        cJSON_AddNullToObject(report, "firmware");  // another build: elf_sha256 says which
    }
    cJSON_AddStringToObject(report, "elf_sha256", crash->elf_sha256.c_str());
    cJSON_AddStringToObject(report, "task", crash->task.c_str());
    cJSON_AddStringToObject(report, "pc", hex(crash->pc).c_str());
    cJSON_AddNumberToObject(report, "cause", crash->cause);
    cJSON_AddStringToObject(report, "cause_text", crash->cause_text.c_str());
    cJSON_AddStringToObject(report, "vaddr", hex(crash->vaddr).c_str());
    cJSON *backtrace = cJSON_AddArrayToObject(report, "backtrace");
    for (const uint32_t address : crash->backtrace) {
        cJSON_AddItemToArray(backtrace, cJSON_CreateString(hex(address).c_str()));
    }
    cJSON_AddBoolToObject(report, "corrupted", crash->corrupted);
    if (!crash->panic_reason.empty()) {
        cJSON_AddStringToObject(report, "panic_reason", crash->panic_reason.c_str());
    }
    if (crash->ts) {
        cJSON_AddNumberToObject(report, "ts", static_cast<double>(*crash->ts));
    }
    if (crash->uptime) {
        cJSON_AddNumberToObject(report, "uptime", static_cast<double>(*crash->uptime));
    }
    SM_LOGW(TAG, "the board crashed in task %s at %s (%s); reporting it once connected", crash->task.c_str(),
            hex(crash->pc).c_str(), crash->cause_text.c_str());
    const std::string text = print(report);
    std::lock_guard<std::mutex> lock(s_mutex);
    s_report = text;
}

std::string crash_report_json()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_report;
}

void crash_report_erase()
{
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_report.empty()) {
            return;
        }
        s_report.clear();
    }
    if (P().crash != nullptr && P().crash->erase()) {
        SM_LOGI(TAG, "crash report delivered; core dump erased");
    }
}

void crash_report_note_time()
{
    if (P().crash == nullptr || board_time() == 0) {
        return;
    }
    P().crash->note_clock(P().system->wall_us() - uptime_us());
}

void crash_report_test_fault()
{
    if (P().crash != nullptr) {
        P().crash->test_fault();
    }
    SM_LOGE(TAG, "this port can't crash on purpose; restarting instead");
    restart_now();
}

}  // namespace sysmaker::core
