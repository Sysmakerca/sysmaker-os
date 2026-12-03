#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

// One firmware update the platform asked for (cmd/firmware over MQTT). The board
// never picks firmware itself.
struct OtaRequest {
    int64_t update = 0;  // the platform's id for this update
    std::string version;
    std::string url;
    size_t size = 0;
    std::string sha256;  // hex, of the whole file
};

// How an update is going: state is "downloading" (with progress in percent),
// "restarting" (written and checked; the board restarts into it) or "failed"
// (with the reason; the current firmware is unchanged).
using OtaReporter = void (*)(const OtaRequest &request, const char *state, int progress, const std::string &error);

// Who hears about progress (mqtt_link, which publishes it on .../ota).
void ota_set_reporter(OtaReporter reporter);

// Downloads and installs the request in the background, then restarts. Returns
// false when an update is already running.
bool ota_install(const OtaRequest &request);

bool ota_running();

// One line about the current or last update, for the board's page.
std::string ota_status();
