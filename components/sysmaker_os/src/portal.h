#pragma once

#include <string>

// Setup mode web page, served on the board's own network (Wi-Fi must already be
// in AP+STA mode). Phones open it automatically as a captive portal.
// `failure` explains why the saved network didn't work; empty if none was saved.
void portal_start(const std::string &failure);
