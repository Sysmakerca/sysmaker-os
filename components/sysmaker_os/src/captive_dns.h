#pragma once

#include <cstdint>

// DNS server for the setup network: every address (A) lookup is answered with
// `ip` (network byte order), so a phone's "am I online?" check reaches the
// setup page. Other record types get an empty answer, so phones fall back to A.
void captive_dns_start(uint32_t ip);
