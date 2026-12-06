#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Hand-written HMAC (RFC 2104) over sha256.h's SHA-256 - the standard,
// published construction, not someone else's code (same defense as
// sha256.h's own comment). Portable (stdint.h + sha256.h only) - shared
// verbatim between the kernel build and tools/sign_exec.c's host build.

#pragma GCC visibility push(hidden)

void hmac_sha256(const uint8_t* key, uint32_t key_len, const uint8_t* data, uint32_t data_len, uint8_t out[32]);

#pragma GCC visibility pop
