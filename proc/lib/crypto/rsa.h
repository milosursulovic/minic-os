#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "hash.h"

// RSA signature verification (RFC 8017): RSASSA-PKCS1-v1_5 and
// RSASSA-PSS with MGF1 over the same hash. Moduli from 1024 up to 4096
// bits. Only public-key operations - a TLS client never signs.

#pragma GCC visibility push(hidden)

// n and e are big-endian (leading zero bytes allowed). sig must be
// exactly as long as the modulus. `hash` is the message's digest.
bool rsa_pkcs1_verify(const uint8_t* n, size_t n_len, const uint8_t* e, size_t e_len, hash_alg alg,
                      const uint8_t* hash, const uint8_t* sig, size_t sig_len);
bool rsa_pss_verify(const uint8_t* n, size_t n_len, const uint8_t* e, size_t e_len, hash_alg alg,
                    size_t salt_len, const uint8_t* hash, const uint8_t* sig, size_t sig_len);

#pragma GCC visibility pop
