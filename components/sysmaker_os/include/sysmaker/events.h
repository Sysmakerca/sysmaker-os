#pragma once

#include <cstdint>

#include "cJSON.h"
#include "freertos/FreeRTOS.h"

// Events: everything the board tells the portal goes on
// sysmaker/<product>/<device ID>/events as
//   {"type":"<code>","ts":<UTC seconds>,"message":"…","data":{…}}
// "ts" is there once SNTP has set the clock; "message" and "data" only when
// given. The portal decides each type's severity (its message types), so the
// board only says what happened.

// Creates the queue. Call once at boot, before anything raises an event.
void events_init();

// Raises an event. `message` may be null; `data` (may be null) is taken over.
// Never blocks: the event waits in a queue that mqtt_link hands to the MQTT
// client's outbox, which sends it once the board is (back) online.
void event_raise(const char *type, const char *message = nullptr, cJSON *data = nullptr);

// For an event that happens right before a restart (BOOT held, setup saved):
// kept in NVS, and raised after the next connect (events_raise_saved).
void event_raise_after_restart(const char *type, const char *message = nullptr, cJSON *data = nullptr);

// Raises the events kept by event_raise_after_restart, and forgets them.
void events_raise_saved();

// The JSON text of an event, for sending it right away (free it with cJSON_free).
char *event_json(const char *type, const char *message, cJSON *data);

// For mqtt_link: waits up to `wait` for the next event. False when the wait
// ran out; otherwise `text` is the event's JSON text (free it with
// cJSON_free), or nullptr when it was events_wake() instead.
bool events_next(TickType_t wait, char *&text);

// Makes a waiting events_next() return now (with no event).
void events_wake();

// Starts SNTP (pool.ntp.org). Call once the station has an IP address.
void board_clock_start();

// UTC seconds since 1970 once SNTP has set the clock (2026 or later), else 0.
int64_t board_time();

// Adds "ts" (board_time) to a JSON object, when the clock is set.
void add_board_time(cJSON *json);
