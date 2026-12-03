// Crash reports from the core dump (crash_report.h). The panic handler is
// wrapped (-Wl,--wrap=esp_panic_handler in components/sysmaker_os/CMakeLists.txt) to note the
// uptime and the clock in RTC memory, which survives the crash's reset, so the
// report can say when the board crashed.
#include "crash_report.h"

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <mutex>
#include <sys/time.h>

#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_core_dump.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "sysmaker/events.h"

namespace {

constexpr const char *TAG = "crash_report";
constexpr uint32_t kMagic = 0x43524153;  // "CRAS"

// Xtensa EXCCAUSE values, as the panic handler names them.
constexpr const char *kCauses[] = {
    "IllegalInstruction", "Syscall", "InstructionFetchError", "LoadStoreError",
    "Level1Interrupt", "Alloca", "IntegerDivideByZero", "PCValue",
    "Privileged", "LoadStoreAlignment", "res", "res",
    "InstrPDAddrError", "LoadStorePIFDataError", "InstrPIFAddrError", "LoadStorePIFAddrError",
    "InstTLBMiss", "InstTLBMultiHit", "InstFetchPrivilege", "res",
    "InstrFetchProhibited", "res", "res", "res",
    "LoadStoreTLBMiss", "LoadStoreTLBMultihit", "LoadStorePrivilege", "res",
    "LoadProhibited", "StoreProhibited", "res", "res",
    "Cp0Dis", "Cp1Dis", "Cp2Dis", "Cp3Dis",
    "Cp4Dis", "Cp5Dis", "Cp6Dis", "Cp7Dis",
};

std::mutex s_mutex;
std::string s_report;

const char *cause_text(uint32_t cause)
{
    if (cause >= std::size(kCauses) || strcmp(kCauses[cause], "res") == 0) {
        return "Unknown";
    }
    return kCauses[cause];
}

std::string hex(uint32_t value)
{
    char text[11];
    snprintf(text, sizeof text, "0x%08" PRIx32, value);
    return text;
}

}  // namespace

// Written by the panic handler, read after the reset (garbage after power-on,
// hence the check).
static RTC_NOINIT_ATTR uint32_t s_rtc_magic;
static RTC_NOINIT_ATTR uint32_t s_rtc_check;
static RTC_NOINIT_ATTR int64_t s_rtc_uptime_us;   // when it crashed
static RTC_NOINIT_ATTR int64_t s_rtc_offset_us;   // UTC minus uptime then; 0 when the clock wasn't set
// UTC minus uptime, in µs, from crash_report_note_time; 0 until the clock is set.
static int64_t s_clock_offset_us = 0;

FORCE_INLINE_ATTR uint32_t rtc_check(int64_t uptime, int64_t offset)
{
    return kMagic ^ static_cast<uint32_t>(uptime) ^ static_cast<uint32_t>(uptime >> 32) ^
           static_cast<uint32_t>(offset) ^ static_cast<uint32_t>(offset >> 32);
}

extern "C" void __real_esp_panic_handler(void *info);

// Runs on every panic (crash, watchdog, abort), before the core dump.
extern "C" IRAM_ATTR void __wrap_esp_panic_handler(void *info)
{
    const int64_t uptime = esp_timer_get_time();
    const int64_t offset = s_clock_offset_us;
    s_rtc_uptime_us = uptime;
    s_rtc_offset_us = offset;
    s_rtc_check = rtc_check(uptime, offset);
    s_rtc_magic = kMagic;
    __real_esp_panic_handler(info);
}

void crash_report_load()
{
    esp_err_t err = esp_core_dump_image_check();
    if (err == ESP_ERR_NOT_FOUND) {
        s_rtc_magic = 0;
        return;  // no crash since the last report (or no coredump partition)
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "the core dump is damaged (%s); erasing it", esp_err_to_name(err));
        esp_core_dump_image_erase();
        s_rtc_magic = 0;
        return;
    }
    auto *summary = static_cast<esp_core_dump_summary_t *>(calloc(1, sizeof(esp_core_dump_summary_t)));
    if (summary == nullptr) {
        return;
    }
    err = esp_core_dump_get_summary(summary);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "can't read the core dump (%s); erasing it", esp_err_to_name(err));
        free(summary);
        esp_core_dump_image_erase();
        s_rtc_magic = 0;
        return;
    }

    char running_sha[APP_ELF_SHA256_SZ] = "";
    esp_app_get_elf_sha256(running_sha, sizeof running_sha);
    char dump_sha[APP_ELF_SHA256_SZ] = "";
    memcpy(dump_sha, summary->app_elf_sha256, sizeof dump_sha - 1);

    cJSON *report = cJSON_CreateObject();
    if (strcmp(dump_sha, running_sha) == 0) {
        cJSON_AddStringToObject(report, "firmware", esp_app_get_description()->version);
    } else {
        cJSON_AddNullToObject(report, "firmware");  // another build: elf_sha256 says which
    }
    cJSON_AddStringToObject(report, "elf_sha256", dump_sha);
    char task[sizeof summary->exc_task + 1] = "";
    memcpy(task, summary->exc_task, sizeof summary->exc_task);
    cJSON_AddStringToObject(report, "task", task);
    cJSON_AddStringToObject(report, "pc", hex(summary->exc_pc).c_str());
    cJSON_AddNumberToObject(report, "cause", summary->ex_info.exc_cause);
    cJSON_AddStringToObject(report, "cause_text", cause_text(summary->ex_info.exc_cause));
    cJSON_AddStringToObject(report, "vaddr", hex(summary->ex_info.exc_vaddr).c_str());
    cJSON *backtrace = cJSON_AddArrayToObject(report, "backtrace");
    const uint32_t depth = std::min<uint32_t>(summary->exc_bt_info.depth, std::size(summary->exc_bt_info.bt));
    for (uint32_t i = 0; i < depth; i++) {
        cJSON_AddItemToArray(backtrace, cJSON_CreateString(hex(summary->exc_bt_info.bt[i]).c_str()));
    }
    cJSON_AddBoolToObject(report, "corrupted", summary->exc_bt_info.corrupted);
    char reason[200] = "";
    if (esp_core_dump_get_panic_reason(reason, sizeof reason) == ESP_OK && reason[0] != '\0') {
        cJSON_AddStringToObject(report, "panic_reason", reason);
    }
    if (s_rtc_magic == kMagic && s_rtc_check == rtc_check(s_rtc_uptime_us, s_rtc_offset_us)) {
        if (s_rtc_offset_us != 0) {
            cJSON_AddNumberToObject(report, "ts", static_cast<double>((s_rtc_offset_us + s_rtc_uptime_us) / 1000000));
        }
        cJSON_AddNumberToObject(report, "uptime", static_cast<double>(s_rtc_uptime_us / 1000000));
    }
    char *text = cJSON_PrintUnformatted(report);
    cJSON_Delete(report);
    ESP_LOGW(TAG, "the board crashed in task %s at %s (%s); reporting it once connected", task,
             hex(summary->exc_pc).c_str(), cause_text(summary->ex_info.exc_cause));
    free(summary);
    if (text != nullptr) {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_report = text;
        cJSON_free(text);
    }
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
    s_rtc_magic = 0;
    const esp_err_t err = esp_core_dump_image_erase();
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "crash report delivered; core dump erased");
    } else {
        ESP_LOGW(TAG, "couldn't erase the core dump (%s)", esp_err_to_name(err));
    }
}

void crash_report_note_time()
{
    if (board_time() == 0) {
        return;
    }
    timeval now = {};
    gettimeofday(&now, nullptr);
    s_clock_offset_us = static_cast<int64_t>(now.tv_sec) * 1000000 + now.tv_usec - esp_timer_get_time();
}

// Reads from an address nothing is mapped at (LoadProhibited). Its own
// function, kept out of line, so the report's backtrace names it.
static volatile uintptr_t s_bad_address = 0x4;

__attribute__((noinline)) void crash_report_test_fault()
{
    ESP_LOGW(TAG, "test crash: reading address 0x%08" PRIxPTR, s_bad_address);
    const uint32_t value = *reinterpret_cast<volatile uint32_t *>(s_bad_address);
    ESP_LOGE(TAG, "the test crash didn't crash (read 0x%08" PRIx32 ")", value);
    abort();
}
