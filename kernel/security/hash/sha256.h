#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Hand-written SHA-256 (FIPS 180-4) - the published, standard round
// constants/algorithm, not someone else's code, same category as
// proc/lib/inflate/inflate.c's RFC1951 tables or kernel/lib/rand.c's
// xorshift32 constants. Streaming API (init/update/final) so a caller
// never needs a second full copy of whatever it's hashing. Deliberately
// portable (stdint.h only, no kernel globals/freestanding-only
// constructs) - this same .c file compiles both into the kernel and into
// tools/sign_exec.c's plain host-gcc build, so signer and verifier are
// always the exact same code, never two hand-copies that could drift.

#pragma GCC visibility push(hidden)

typedef struct {
    uint32_t state[8];
    uint64_t bit_count;
    uint8_t buffer[64];
    uint32_t buffer_len;
} sha256_ctx;

void sha256_init(sha256_ctx* ctx);
void sha256_update(sha256_ctx* ctx, const uint8_t* data, uint32_t len);
void sha256_final(sha256_ctx* ctx, uint8_t out[32]);

#pragma GCC visibility pop
