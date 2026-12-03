#pragma once

#include <optional>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

// The debug log: when the portal turns it on (cmd/config), the board's log
// lines at or above the chosen level also go to the portal, on .../debug as
//   {"level":"warn","tag":"mqtt","message":"…","value":12.5,"ts":…}
// ("value" only from debug_report, "ts" once the clock is set). Every line
// still goes to the serial port. At most 60 lines a minute are sent, plus one
// "dropped N lines" when there were more. Lines from the MQTT/TLS/transport
// stack, from the MQTT client's task and from the sending task itself are
// never sent, so sending a line can't make more lines.

// Publishes one line (JSON) on .../debug; false when it can't now (offline).
using DebugSink = bool (*)(const char *json);

// Hooks the log (esp_log_set_vprintf). Call once at boot, before anything else.
void debug_log_start();

// ESP_LOG_NONE turns it off. Debug and verbose also raise the log level of
// every tag, so those lines are made at all (CONFIG_LOG_MAXIMUM_LEVEL).
void debug_log_set_level(esp_log_level_t level);

// Where lines go (mqtt_link). Until it is set, they wait in the queue.
void debug_log_set_sink(DebugSink sink);

// Lines logged by this task are never sent (the MQTT client's task).
void debug_log_ignore_task(TaskHandle_t task);

// An explicit reading for the debug log, with an optional number. It goes to
// the serial port as a log line too.
void debug_report(esp_log_level_t level, const char *tag, const char *message,
                  std::optional<double> value = std::nullopt);
