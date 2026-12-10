#include "hash.h"
#include "crypto_util.h"

size_t hash_len(hash_alg alg) {
    switch (alg) {
        case HASH_SHA256: return 32;
        case HASH_SHA384: return 48;
        case HASH_SHA512: return 64;
    }
    return 0;
}

size_t hash_block_len(hash_alg alg) {
    return alg == HASH_SHA256 ? 64 : 128;
}

void hash_init(hash_ctx* ctx, hash_alg alg) {
    ctx->alg = alg;
    if (alg == HASH_SHA256) {
        sha256_init(&ctx->u.s256);
    } else if (alg == HASH_SHA384) {
        sha384_init(&ctx->u.s512);
    } else {
        sha512_init(&ctx->u.s512);
    }
}

void hash_update(hash_ctx* ctx, const uint8_t* data, size_t len) {
    if (ctx->alg != HASH_SHA256) {
        sha512_update(&ctx->u.s512, data, len);
        return;
    }
    // sha256_update takes a 32-bit length.
    while (len > 0) {
        uint32_t part = len > 0x40000000u ? 0x40000000u : (uint32_t) len;
        sha256_update(&ctx->u.s256, data, part);
        data += part;
        len -= part;
    }
}

void hash_final(hash_ctx* ctx, uint8_t* out) {
    if (ctx->alg == HASH_SHA256) {
        sha256_final(&ctx->u.s256, out);
    } else {
        sha512_final(&ctx->u.s512, out);
    }
    secure_zero(ctx, sizeof(*ctx));
}

void hash_once(hash_alg alg, const uint8_t* data, size_t len, uint8_t* out) {
    hash_ctx ctx;
    hash_init(&ctx, alg);
    hash_update(&ctx, data, len);
    hash_final(&ctx, out);
}

void hmac_init(hmac_ctx* ctx, hash_alg alg, const uint8_t* key, size_t key_len) {
    size_t block = hash_block_len(alg);
    uint8_t k[HASH_MAX_BLOCK];
    for (size_t i = 0; i < block; i++) {
        k[i] = 0;
    }
    if (key_len > block) {
        hash_once(alg, key, key_len, k);
    } else {
        for (size_t i = 0; i < key_len; i++) {
            k[i] = key[i];
        }
    }

    uint8_t pad[HASH_MAX_BLOCK];
    for (size_t i = 0; i < block; i++) {
        pad[i] = k[i] ^ 0x36;
    }
    hash_init(&ctx->inner, alg);
    hash_update(&ctx->inner, pad, block);
    for (size_t i = 0; i < block; i++) {
        pad[i] = k[i] ^ 0x5c;
    }
    hash_init(&ctx->outer, alg);
    hash_update(&ctx->outer, pad, block);
    secure_zero(k, sizeof(k));
    secure_zero(pad, sizeof(pad));
}

void hmac_update(hmac_ctx* ctx, const uint8_t* data, size_t len) {
    hash_update(&ctx->inner, data, len);
}

void hmac_final(hmac_ctx* ctx, uint8_t* out) {
    uint8_t inner[HASH_MAX_LEN];
    size_t len = hash_len(ctx->inner.alg);
    hash_final(&ctx->inner, inner);
    hash_update(&ctx->outer, inner, len);
    hash_final(&ctx->outer, out);
    secure_zero(inner, sizeof(inner));
}

void hmac_once(hash_alg alg, const uint8_t* key, size_t key_len, const uint8_t* data, size_t len, uint8_t* out) {
    hmac_ctx ctx;
    hmac_init(&ctx, alg, key, key_len);
    hmac_update(&ctx, data, len);
    hmac_final(&ctx, out);
}

void hkdf_extract(hash_alg alg, const uint8_t* salt, size_t salt_len, const uint8_t* ikm, size_t ikm_len, uint8_t* prk) {
    uint8_t zeros[HASH_MAX_LEN] = {0};
    if (salt_len == 0) {
        salt = zeros;
        salt_len = hash_len(alg);
    }
    hmac_once(alg, salt, salt_len, ikm, ikm_len, prk);
}

// T(i) = HMAC(PRK, T(i-1) | info | i), output = T(1) | T(2) | ...
bool hkdf_expand(hash_alg alg, const uint8_t* prk, size_t prk_len, const uint8_t* info, size_t info_len,
                 uint8_t* out, size_t out_len) {
    size_t hl = hash_len(alg);
    if (hl == 0 || out_len > 255 * hl) {
        return false;
    }
    uint8_t t[HASH_MAX_LEN];
    size_t t_len = 0;
    size_t done = 0;
    for (uint8_t i = 1; done < out_len; i++) {
        hmac_ctx ctx;
        hmac_init(&ctx, alg, prk, prk_len);
        hmac_update(&ctx, t, t_len);
        hmac_update(&ctx, info, info_len);
        hmac_update(&ctx, &i, 1);
        hmac_final(&ctx, t);
        t_len = hl;
        size_t take = out_len - done < hl ? out_len - done : hl;
        for (size_t j = 0; j < take; j++) {
            out[done + j] = t[j];
        }
        done += take;
    }
    secure_zero(t, sizeof(t));
    return true;
}
