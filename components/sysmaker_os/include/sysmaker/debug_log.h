#pragma once

// SysMaker OS 1.x's debug report, kept in 2.0 so 1.x devices build unchanged
// (ESP-IDF only). New code uses sysmaker::log::report (sysmaker/os.h).
//
// The debug log: when the portal turns it on (cmd/config), the board's log
// lines at or above the chosen level also go to the portal, on .../debug as
//   {"level":"warn","tag":"mqtt","message":"…","value":12.5,"ts":…}
// ("value" only from debug_report, "ts" once the clock is set). Every line
// still goes to the serial port. At most 60 lines a minute are sent, plus one
// "dropped N lines" when there were more.
//
// The OS-internal calls of 1.x (debug_log_start, debug_log_set_level,
// debug_log_set_sink, debug_log_ignore_task) are gone: the OS does those itself.

#include <optional>

#include "esp_log.h"

// An explicit reading for the debug log, with an optional number. It goes to
// the serial port as a log line too.
void debug_report(esp_log_level_t level, const char *tag, const char *message,
                  std::optional<double> value = std::nullopt);
