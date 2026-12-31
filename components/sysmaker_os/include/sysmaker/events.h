#pragma once

// SysMaker OS 1.x's event calls, kept in 2.0 so 1.x devices build unchanged
// (ESP-IDF only). New code uses sysmaker::events::raise (sysmaker/os.h).
//
// Events: everything the board tells the portal goes on
// sysmaker/<product>/<device ID>/events as
//   {"type":"<code>","ts":<UTC seconds>,"message":"…","data":{…}}
// "ts" is there once SNTP has set the clock; "message" and "data" only when
// given. The portal decides each type's severity (its message types), so the
// board only says what happened.
//
// The OS-internal calls of 1.x (events_init, events_next, events_wake,
// events_raise_saved, board_clock_start) are gone: the OS does those itself.

#include <cstdint>

#include "cJSON.h"

// Raises an event. `message` may be null; `data` (may be null) is taken over.
// Never blocks: the event waits in a queue that the OS hands to the MQTT
// client's outbox, which sends it once the board is (back) online.
void event_raise(const char *type, const char *message = nullptr, cJSON *data = nullptr);

// For an event that happens right before a restart: kept in NVS, and raised
// after the next connect.
void event_raise_after_restart(const char *type, const char *message = nullptr, cJSON *data = nullptr);

// The JSON text of an event, for sending it right away (free it with cJSON_free).
char *event_json(const char *type, const char *message, cJSON *data);

// UTC seconds since 1970 once SNTP has set the clock (2026 or later), else 0.
int64_t board_time();

// Adds "ts" (board_time) to a JSON object, when the clock is set.
void add_board_time(cJSON *json);
