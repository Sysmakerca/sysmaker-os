// Installs the firmware the platform sends (cmd/firmware) into the inactive app
// slot. Before the board switches to it, the image must be this project's, the
// version asked for, and the exact file: its size and SHA-256 must match the
// release's. Each download request says which board is asking (device ID,
// hardware revision, running version), so the firmware server's log shows it.
// The bootloader's rollback (net.cpp confirm_firmware) covers an image that
// installs fine but doesn't come up. Once installed, the board restarts with
// restart_board("firmware update"), which tells the portal first.
//
// The state machine is here; the port downloads and writes the slot.
#include "core/internal.h"

namespace sysmaker::core {

namespace {

constexpr const char *TAG = "ota";

std::mutex s_mutex;
std::string s_status = "No update since the board started.";
std::atomic<bool> s_running{false};
OtaReporter s_reporter = nullptr;
OtaRequest s_request;  // the one running; only touched while s_running

void set_status(const std::string &text)
{
    SM_LOGI(TAG, "%s", text.c_str());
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

// A download that broke (connection, timeout) is worth trying again; a wrong
// or damaged file isn't.
enum class Outcome { Installed, Retry, Failed };

constexpr int kAttempts = 3;
constexpr uint32_t kRetryDelaysMs[] = {10000, 30000};

Outcome try_update(const OtaRequest &request, std::string &reason)
{
    std::unique_ptr<port::OtaDownload> ota = P().ota->download();
    if (ota == nullptr) {
        reason = "couldn't download it (no memory).";
        return Outcome::Retry;
    }
    std::vector<std::pair<std::string, std::string>> headers;
    const DeviceIdentity &device = identity();
    if (device.provisioned()) {
        headers.emplace_back("X-SysMaker-Device-Id", device.device_id);
        headers.emplace_back("X-SysMaker-Hardware-Revision", device.hardware_revision);
    }
    headers.emplace_back("X-SysMaker-Firmware-Version", firmware().version);

    set_status("Downloading version " + request.version + "...");
    report(request, "downloading", 0);
    port::OtaResult result = ota->begin(request.url, headers, 20000);
    if (!result.ok) {
        reason = "couldn't download it (" + result.error + ").";
        return Outcome::Retry;
    }

    std::string incoming_project;
    std::string incoming_version;
    if (!ota->image(incoming_project, incoming_version)) {
        ota->abort();
        reason = "the file isn't firmware for this chip.";
        return Outcome::Failed;
    }
    if (incoming_project != firmware().project) {
        ota->abort();
        reason = "the file is firmware for \"" + incoming_project + "\".";
        return Outcome::Failed;
    }
    if (incoming_version != request.version) {
        ota->abort();
        reason = "the file is version " + incoming_version + ", not " + request.version + ".";
        return Outcome::Failed;
    }

    const int64_t total = request.size > 0 ? static_cast<int64_t>(request.size) : ota->image_size();
    int shown = 0;
    result = port::OtaResult{};
    while (ota->step(result)) {
        if (total > 0) {
            const int percent = static_cast<int>(100LL * static_cast<int64_t>(ota->received()) / total);
            if (percent / 10 > shown / 10) {
                shown = percent;
                set_status("Downloading version " + request.version + ": " + std::to_string(percent) + "%");
                report(request, "downloading", percent);
            }
        }
    }
    if (!result.ok || !ota->complete()) {
        ota->abort();
        reason = "the download was interrupted at " + std::to_string(shown) + "% (" + result.error + ").";
        return Outcome::Retry;
    }
    const size_t received = ota->received();

    result = ota->finish();  // validates the image and makes it the boot slot
    if (!result.ok) {
        reason = result.damaged ? std::string("the downloaded image is damaged.")
                                : "couldn't finish it (" + result.error + ").";
        return Outcome::Failed;
    }

    // The exact release file, or back to the running firmware.
    const std::string sha256 = P().ota->written_sha256(received);
    if ((request.size > 0 && received != request.size) || sha256 != request.sha256) {
        P().ota->keep_running();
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
        const uint32_t delay = kRetryDelaysMs[attempt - 1];
        set_status("Download of " + request.version + " broke: " + reason + " Trying again in " +
                   std::to_string(delay / 1000) + " s.");
        P().system->sleep_ms(delay);
    }

    set_status("Installed version " + request.version + ". Restarting...");
    report(request, "restarting", 100);
    P().system->sleep_ms(1500);  // let the page show it
    restart_board("firmware update");  // the report goes out before the goodbye
}

void ota_task(void *)
{
    run_update(s_request);
    s_running = false;
}

}  // namespace

void ota_set_reporter(OtaReporter reporter)
{
    s_reporter = reporter;
}

bool ota_install(const OtaRequest &request)
{
    if (P().ota == nullptr) {
        fail(request, "this board can't install firmware over the air.");
        return true;
    }
    bool expected = false;
    if (!s_running.compare_exchange_strong(expected, true)) {
        return false;
    }
    s_request = request;
    // TLS needs a large stack.
    if (!P().system->start_task("ota", 8192, 5, ota_task, nullptr)) {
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

}  // namespace sysmaker::core
