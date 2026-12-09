#pragma once

#include <stdint.h>

// Hand-written ChaCha20 block function (RFC 8439 section 2.3): the
// published quarter-round and constants, nothing else. Portable
// (stdint.h only), like kernel/security/hash/sha256.c. Used by the
// kernel CSPRNG (kernel/security/random/) and, later, ChaCha20-Poly1305.

#pragma GCC visibility push(hidden)

// One 64-byte keystream block for (key, counter, nonce), little-endian
// words as the RFC defines them.
void chacha20_block(const uint32_t key[8], uint32_t counter, const uint32_t nonce[3], uint8_t out[64]);

#pragma GCC visibility pop
