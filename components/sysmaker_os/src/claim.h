#pragma once

#include <string>
#include <string_view>

// Claiming: the customer's app, on the board's setup network, gets a nonce
// from the portal and has the board sign it (POST /api/v1/claim, portal.cpp).
// The portal checks the signature against the board's certificate, so the
// claim proves the phone was at the board.
//
// The signature is ECDSA P-256 over SHA-256 of the UTF-8 bytes
// "sysmaker-claim:<device ID>:<nonce>", made with the board's MQTT private key
// (factory data), DER-encoded.

// 16 to 64 characters of [A-Za-z0-9_-].
bool claim_nonce_valid(std::string_view nonce);

// The signature in base64; "" when the board has no key or signing failed.
std::string claim_signature(std::string_view nonce);
