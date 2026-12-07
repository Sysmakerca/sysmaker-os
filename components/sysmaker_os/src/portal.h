#pragma once

#include <string>

// Setup mode web page, served on the board's own network (Wi-Fi must already be
// in AP+STA mode). Phones open it automatically as a captive portal.
// `failure` explains why the saved network didn't work; empty if none was saved.
void portal_start(const std::string &failure);

// Setup over Bluetooth (bluetooth.cpp): runs `request`, a JSON object
// {"op":"info"|"claim"|"networks"|"wifi", …} (README, "Setting up over
// Bluetooth"), on the portal's task, where the HTTP API's requests run, then
// calls `done` there with the answer (JSON, at most kSetupAnswerMax bytes).
// False when the portal isn't running (the board isn't in setup mode).
constexpr size_t kSetupAnswerMax = 512;
bool portal_setup_request(std::string request, void (*done)(void *context, const std::string &answer), void *context);
