#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Hand-written SHA-1 (FIPS 180-4) - same category/discipline as
// sha256.h's own comment (published, standard algorithm/constants, not
// someone else's code). Needed for kernel/net/rtw89/wpa2.c's real
// WPA2-PSK key derivation (PBKDF2-SHA1 + the PRF/MIC, both HMAC-SHA1
// based per 802.11i - a fixed, standards-mandated hash choice for
// WPA2-PSK/CCMP, not a preference). Same streaming init/update/final
// shape as sha256.h, deliberately portable (stdint.h only).

#pragma GCC visibility push(hidden)

typedef struct {
    uint32_t state[5];
    uint64_t bit_count;
    uint8_t buffer[64];
    uint32_t buffer_len;
} sha1_ctx;

void sha1_init(sha1_ctx* ctx);
void sha1_update(sha1_ctx* ctx, const uint8_t* data, uint32_t len);
void sha1_final(sha1_ctx* ctx, uint8_t out[20]);

#pragma GCC visibility pop
