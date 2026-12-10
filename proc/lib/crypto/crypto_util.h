#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Small helpers shared by every file of the userland crypto library
// (proc/lib/crypto/). The library is portable C - stdint.h and gcc's
// unsigned __int128 only, no libc - so the same sources build into ring3
// programs (-O2, Makefile) and into the host test harness
// (tools/crypto_test/), which checks them against Wycheproof and NIST
// vectors.

#pragma GCC visibility push(hidden)

typedef unsigned __int128 u128;

// Compares in time that depends only on len - for tags and MACs.
static inline bool ct_equal(const uint8_t* a, const uint8_t* b, size_t len) {
    uint8_t diff = 0;
    for (size_t i = 0; i < len; i++) {
        diff |= a[i] ^ b[i];
    }
    return diff == 0;
}

// Overwrites secrets before a stack frame is reused. The volatile store
// keeps the compiler from dropping it as dead.
static inline void secure_zero(void* p, size_t len) {
    volatile uint8_t* v = (volatile uint8_t*) p;
    for (size_t i = 0; i < len; i++) {
        v[i] = 0;
    }
}

static inline uint64_t load_be64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) {
        v = (v << 8) | p[i];
    }
    return v;
}

static inline void store_be64(uint8_t* p, uint64_t v) {
    for (int i = 7; i >= 0; i--) {
        p[i] = (uint8_t) v;
        v >>= 8;
    }
}

static inline uint32_t load_be32(const uint8_t* p) {
    return ((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16) | ((uint32_t) p[2] << 8) | p[3];
}

static inline void store_be32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t) (v >> 24);
    p[1] = (uint8_t) (v >> 16);
    p[2] = (uint8_t) (v >> 8);
    p[3] = (uint8_t) v;
}

static inline uint64_t load_le64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) {
        v = (v << 8) | p[i];
    }
    return v;
}

static inline void store_le64(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 8; i++) {
        p[i] = (uint8_t) v;
        v >>= 8;
    }
}

static inline uint32_t load_le32(const uint8_t* p) {
    return (uint32_t) p[0] | ((uint32_t) p[1] << 8) | ((uint32_t) p[2] << 16) | ((uint32_t) p[3] << 24);
}

#pragma GCC visibility pop
