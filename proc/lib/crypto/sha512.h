#pragma once

#include <stdint.h>
#include <stddef.h>

// SHA-512 and SHA-384 (FIPS 180-4). SHA-384 is SHA-512 with other initial
// values and the output cut to 48 bytes, so both share one context.

#pragma GCC visibility push(hidden)

typedef struct {
    uint64_t state[8];
    uint64_t byte_count;   // messages here never come near 2^64 bytes
    uint8_t buffer[128];
    uint32_t buffer_len;
    uint32_t out_len;      // 64 (SHA-512) or 48 (SHA-384)
} sha512_ctx;

void sha512_init(sha512_ctx* ctx);
void sha384_init(sha512_ctx* ctx);
void sha512_update(sha512_ctx* ctx, const uint8_t* data, size_t len);
// Writes ctx->out_len bytes.
void sha512_final(sha512_ctx* ctx, uint8_t* out);

#pragma GCC visibility pop
