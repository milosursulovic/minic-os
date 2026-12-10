#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../../kernel/security/hash/sha256.h"
#include "sha512.h"

// One interface over SHA-256/384/512, plus HMAC (RFC 2104) and HKDF
// (RFC 5869) on top of it. The algorithm is an enum, not a table of
// function pointers: ring3 images have no relocations, so initialised
// data must not hold absolute addresses (CLAUDE.md, -O2 apps).

#pragma GCC visibility push(hidden)

typedef enum {
    HASH_SHA256 = 1,
    HASH_SHA384 = 2,
    HASH_SHA512 = 3,
} hash_alg;

#define HASH_MAX_LEN 64
#define HASH_MAX_BLOCK 128

typedef struct {
    hash_alg alg;
    union {
        sha256_ctx s256;
        sha512_ctx s512;
    } u;
} hash_ctx;

// 0 for an unknown algorithm.
size_t hash_len(hash_alg alg);
size_t hash_block_len(hash_alg alg);

void hash_init(hash_ctx* ctx, hash_alg alg);
void hash_update(hash_ctx* ctx, const uint8_t* data, size_t len);
void hash_final(hash_ctx* ctx, uint8_t* out);  // hash_len(alg) bytes
void hash_once(hash_alg alg, const uint8_t* data, size_t len, uint8_t* out);

typedef struct {
    hash_ctx inner;
    hash_ctx outer;
} hmac_ctx;

void hmac_init(hmac_ctx* ctx, hash_alg alg, const uint8_t* key, size_t key_len);
void hmac_update(hmac_ctx* ctx, const uint8_t* data, size_t len);
void hmac_final(hmac_ctx* ctx, uint8_t* out);  // hash_len(alg) bytes
void hmac_once(hash_alg alg, const uint8_t* key, size_t key_len, const uint8_t* data, size_t len, uint8_t* out);

// HKDF-Extract: prk gets hash_len(alg) bytes. An empty salt means
// hash_len(alg) zero bytes (RFC 5869 2.2).
void hkdf_extract(hash_alg alg, const uint8_t* salt, size_t salt_len, const uint8_t* ikm, size_t ikm_len, uint8_t* prk);
// HKDF-Expand: false if out_len > 255 * hash_len(alg) (RFC 5869 2.3).
bool hkdf_expand(hash_alg alg, const uint8_t* prk, size_t prk_len, const uint8_t* info, size_t info_len,
                 uint8_t* out, size_t out_len);

#pragma GCC visibility pop
