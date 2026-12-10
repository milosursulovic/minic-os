#pragma once

#include <stdbool.h>
#include <stdint.h>

// X25519 (RFC 7748 section 5). Constant time in the scalar.

#pragma GCC visibility push(hidden)

// out = scalar * point (u-coordinates, little-endian). Returns false if
// the result is all zeros (a low-order peer point) - TLS 1.3 requires
// rejecting that (RFC 8446 7.4.2); out is still written.
bool x25519(uint8_t out[32], const uint8_t scalar[32], const uint8_t point[32]);
// out = scalar * 9 (the public key for a private scalar).
void x25519_base(uint8_t out[32], const uint8_t scalar[32]);

#pragma GCC visibility pop
