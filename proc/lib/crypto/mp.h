#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Multi-precision arithmetic modulo an odd number, in Montgomery form.
// One implementation serves RSA (moduli up to 4096 bits), the P-256 /
// P-384 field and group orders, and the X25519 field. Numbers are arrays
// of n 64-bit limbs, least significant first.
//
// Constant time: mp_mont_mul, mp_mod_add, mp_mod_sub and mp_cselect never
// branch on or index by the values, only on n. mp_mont_pow branches on the
// exponent's bits, so it is only for public exponents (RSA e, p-2 for
// inversion).

#pragma GCC visibility push(hidden)

#define MP_MAX_LIMBS 64  // 4096 bits

typedef struct {
    int n;                        // limbs in use
    uint64_t m[MP_MAX_LIMBS];     // the modulus, odd
    uint64_t m0inv;               // -m^-1 mod 2^64
    uint64_t rr[MP_MAX_LIMBS];    // R^2 mod m, R = 2^(64n)
    uint64_t one[MP_MAX_LIMBS];   // R mod m: 1 in Montgomery form
} mp_mont;

// Big-endian bytes -> n limbs. false if the value needs more than n limbs.
bool mp_from_bytes(uint64_t* out, int n, const uint8_t* be, size_t len);
// n limbs -> len big-endian bytes. false if the value doesn't fit len.
bool mp_to_bytes(uint8_t* be, size_t len, const uint64_t* a, int n);

int mp_cmp(const uint64_t* a, const uint64_t* b, int n);  // -1/0/1, not constant time
bool mp_is_zero(const uint64_t* a, int n);
int mp_bit_length(const uint64_t* a, int n);
// r = mask ? a : b, mask all ones or zero.
void mp_cselect(uint64_t* r, const uint64_t* a, const uint64_t* b, uint64_t mask, int n);

// The modulus must be odd and > 1, at most MP_MAX_LIMBS limbs; n is the
// limb count of its own length.
bool mp_mont_init(mp_mont* ctx, const uint8_t* m_be, size_t len);

// All inputs < m. r may alias any input.
void mp_mont_mul(const mp_mont* ctx, uint64_t* r, const uint64_t* a, const uint64_t* b);
void mp_mod_add(const mp_mont* ctx, uint64_t* r, const uint64_t* a, const uint64_t* b);
void mp_mod_sub(const mp_mont* ctx, uint64_t* r, const uint64_t* a, const uint64_t* b);
void mp_to_mont(const mp_mont* ctx, uint64_t* r, const uint64_t* a);
void mp_from_mont(const mp_mont* ctx, uint64_t* r, const uint64_t* a);
// a < 2m -> a mod m.
void mp_reduce_once(const mp_mont* ctx, uint64_t* a);

// r = a^e in Montgomery form; e is big-endian bytes and public.
void mp_mont_pow(const mp_mont* ctx, uint64_t* r, const uint64_t* a, const uint8_t* e, size_t e_len);
// r = a^-1 for a prime modulus (Fermat: a^(m-2)); 0 stays 0.
void mp_mont_inv_prime(const mp_mont* ctx, uint64_t* r, const uint64_t* a);

#pragma GCC visibility pop
