#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// NIST P-256 and P-384 (SEC 2 / FIPS 186-4 D.1.2): ECDH and ECDSA
// verification, as TLS 1.3 and X.509 chains need them. Points travel in
// uncompressed form (0x04 | X | Y), scalars and coordinates as fixed-size
// big-endian bytes (32 or 48).
//
// The arithmetic uses the complete projective addition formulas of
// Renes, Costello and Batina (2016, algorithm 4, a = -3): one formula for
// every pair of points, doubling and the point at infinity included, so
// the scalar multiplication in ECDH runs the same instructions for every
// private key.

#pragma GCC visibility push(hidden)

typedef enum {
    EC_P256 = 1,
    EC_P384 = 2,
} ec_curve;

#define EC_MAX_BYTES 48

// Coordinate / scalar size in bytes: 32 or 48 (0 for an unknown curve).
size_t ec_bytes(ec_curve curve);

// shared = x-coordinate of private_key * peer. The peer point is checked
// (on the curve, coordinates below p); false if it isn't, if the private
// key isn't in [1, n-1], or if the result is the point at infinity.
bool ec_ecdh(ec_curve curve, const uint8_t* private_key, const uint8_t* peer_point, size_t peer_len,
             uint8_t* shared);

// public_point (1 + 2 * ec_bytes) = private_key * G. false unless the key
// is in [1, n-1] - a caller drawing random bytes retries.
bool ec_public_key(ec_curve curve, const uint8_t* private_key, uint8_t* public_point);

// ECDSA verification of (r, s) over a message hash (FIPS 186-4 6.4).
bool ec_ecdsa_verify(ec_curve curve, const uint8_t* public_point, size_t public_len,
                     const uint8_t* hash, size_t hash_len, const uint8_t* r, const uint8_t* s);

// Strict DER: SEQUENCE { INTEGER r, INTEGER s } with minimal lengths and
// positive values that fit ec_bytes. r and s come out zero-padded to
// ec_bytes.
bool ec_ecdsa_sig_from_der(ec_curve curve, const uint8_t* der, size_t der_len, uint8_t* r, uint8_t* s);

#pragma GCC visibility pop
