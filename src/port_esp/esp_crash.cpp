// ESP-IDF port: crash reports from the core dump. The panic handler is
// wrapped (-Wl,--wrap=esp_panic_handler, set by the component's
// CMakeLists.txt as SYSMAKER_PANIC_WRAP) to note the uptime and the clock in
// RTC memory, which survives the crash's reset, so the report can say when the
// board crashed. Without the wrap (Arduino), reports have no time.
#include "port_esp/esp_port.h"

#if defined(ESP_PLATFORM)

#include <algorithm>
#include <cinttypes>
#include <cstdlib>
#include <cstring>
#include <iterator>

#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"

// ESP-IDF 6.1 only writes ELF core dumps (ESP_COREDUMP_ENABLE selects the format).
#if CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH
#define SYSMAKER_HAS_COREDUMP 1
#include "esp_core_dump.h"
#endif

namespace {

constexpr const char *TAG = "crash_report";
constexpr uint32_t kMagic = 0x43524153;  // "CRAS"

#if CONFIG_IDF_TARGET_ARCH_XTENSA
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
#else
// RISC-V mcause values (exceptions).
constexpr const char *kCauses[] = {
    "InstructionAddressMisaligned", "InstructionAccessFault", "IllegalInstruction", "Breakpoint",
    "LoadAddressMisaligned", "LoadAccessFault", "StoreAddressMisaligned", "StoreAccessFault",
    "EnvironmentCallU", "EnvironmentCallS", "res", "EnvironmentCallM",
    "InstructionPageFault", "LoadPageFault", "res", "StorePageFault",
};
#endif

[[maybe_unused]] const char *cause_text(uint32_t cause)
{
    if (cause >= std::size(kCauses) || strcmp(kCauses[cause], "res") == 0) {
        return "Unknown";
    }
    return kCauses[cause];
}

}  // namespace

// Written by the panic handler, read after the reset (garbage after power-on,
// hence the check).
static RTC_NOINIT_ATTR uint32_t s_rtc_magic;
static RTC_NOINIT_ATTR uint32_t s_rtc_check;
static RTC_NOINIT_ATTR int64_t s_rtc_uptime_us;  // when it crashed
static RTC_NOINIT_ATTR int64_t s_rtc_offset_us;  // UTC minus uptime then; 0 when the clock wasn't set
// UTC minus uptime, in µs, from note_clock; 0 until the clock is set.
static int64_t s_clock_offset_us = 0;

FORCE_INLINE_ATTR uint32_t rtc_check(int64_t uptime, int64_t offset)
{
    return kMagic ^ static_cast<uint32_t>(uptime) ^ static_cast<uint32_t>(uptime >> 32) ^
           static_cast<uint32_t>(offset) ^ static_cast<uint32_t>(offset >> 32);
}

#if defined(SYSMAKER_PANIC_WRAP)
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
#endif

// Reads from an address nothing is mapped at (LoadProhibited on Xtensa,
// LoadAccessFault on RISC-V). Its own function, kept out of line, so the
// report's backtrace names it.
static volatile uintptr_t s_bad_address = 0x4;

namespace sysmaker::esp {

namespace {

[[maybe_unused]] std::string text(const char *raw, size_t max)
{
    return std::string(raw, strnlen(raw, max));
}

class EspCrash : public port::Crash {
public:
    std::optional<port::CrashSummary> load() override
    {
#if defined(SYSMAKER_HAS_COREDUMP)
        esp_err_t err = esp_core_dump_image_check();
        if (err == ESP_ERR_NOT_FOUND) {
            s_rtc_magic = 0;
            return std::nullopt;  // no crash since the last report (or no coredump partition)
        }
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "the core dump is damaged (%s); erasing it", esp_err_to_name(err));
            esp_core_dump_image_erase();
            s_rtc_magic = 0;
            return std::nullopt;
        }
        auto *summary = static_cast<esp_core_dump_summary_t *>(calloc(1, sizeof(esp_core_dump_summary_t)));
        if (summary == nullptr) {
            return std::nullopt;
        }
        err = esp_core_dump_get_summary(summary);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "can't read the core dump (%s); erasing it", esp_err_to_name(err));
            free(summary);
            esp_core_dump_image_erase();
            s_rtc_magic = 0;
            return std::nullopt;
        }

        char running_sha[APP_ELF_SHA256_SZ] = "";
        esp_app_get_elf_sha256(running_sha, sizeof running_sha);
        char dump_sha[APP_ELF_SHA256_SZ] = "";
        memcpy(dump_sha, summary->app_elf_sha256, sizeof dump_sha - 1);

        port::CrashSummary crash;
        crash.same_build = strcmp(dump_sha, running_sha) == 0;
        crash.elf_sha256 = dump_sha;
        crash.task = text(summary->exc_task, sizeof summary->exc_task);
        crash.pc = summary->exc_pc;
#if CONFIG_IDF_TARGET_ARCH_XTENSA
        crash.cause = summary->ex_info.exc_cause;
        crash.vaddr = summary->ex_info.exc_vaddr;
        const uint32_t depth = std::min<uint32_t>(summary->exc_bt_info.depth, std::size(summary->exc_bt_info.bt));
        crash.backtrace.assign(summary->exc_bt_info.bt, summary->exc_bt_info.bt + depth);
        crash.corrupted = summary->exc_bt_info.corrupted;
#else
        // RISC-V has no backtrace in the summary: the PC and the return address.
        crash.cause = summary->ex_info.mcause;
        crash.vaddr = summary->ex_info.mtval;
        crash.backtrace = {summary->exc_pc, summary->ex_info.ra};
        crash.corrupted = false;
#endif
        crash.cause_text = cause_text(crash.cause);
        char reason[200] = "";
        if (esp_core_dump_get_panic_reason(reason, sizeof reason) == ESP_OK && reason[0] != '\0') {
            crash.panic_reason = reason;
        }
        if (s_rtc_magic == kMagic && s_rtc_check == rtc_check(s_rtc_uptime_us, s_rtc_offset_us)) {
            if (s_rtc_offset_us != 0) {
                crash.ts = (s_rtc_offset_us + s_rtc_uptime_us) / 1000000;
            }
            crash.uptime = s_rtc_uptime_us / 1000000;
        }
        free(summary);
        return crash;
#else
        return std::nullopt;
#endif
    }

    bool erase() override
    {
        s_rtc_magic = 0;
#if defined(SYSMAKER_HAS_COREDUMP)
        const esp_err_t err = esp_core_dump_image_erase();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "couldn't erase the core dump (%s)", esp_err_to_name(err));
            return false;
        }
        return true;
#else
        return false;
#endif
    }

    void note_clock(int64_t offset_us) override { s_clock_offset_us = offset_us; }

    __attribute__((noinline)) [[noreturn]] void test_fault() override
    {
        ESP_LOGW(TAG, "test crash: reading address 0x%08" PRIxPTR, s_bad_address);
        const uint32_t value = *reinterpret_cast<volatile uint32_t *>(s_bad_address);
        ESP_LOGE(TAG, "the test crash didn't crash (read 0x%08" PRIx32 ")", value);
        abort();
    }
};

}  // namespace

port::Crash *crash()
{
    static EspCrash crash;
    return &crash;
}

}  // namespace sysmaker::esp

#endif  // ESP_PLATFORM
