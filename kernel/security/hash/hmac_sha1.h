#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Hand-written HMAC (RFC 2104) over sha1.h's SHA-1 - mirrors
// hmac_sha256.h's own structure exactly, same construction, different
// underlying hash. Needed by kernel/net/rtw89/wpa2.c for the real
// WPA2-PSK PRF (key derivation) and EAPOL-Key MIC (both spec-mandated
// HMAC-SHA1 for a CCMP/AES-based network, not this project's choice).

#pragma GCC visibility push(hidden)

void hmac_sha1(const uint8_t* key, uint32_t key_len, const uint8_t* data, uint32_t data_len, uint8_t out[20]);

#pragma GCC visibility pop
