#include "chacha20_poly1305.h"
#include "crypto_util.h"
#include "../../../kernel/security/chacha20/chacha20.h"

static void words_le(const uint8_t* bytes, uint32_t* words, int count) {
    for (int i = 0; i < count; i++) {
        words[i] = load_le32(bytes + 4 * i);
    }
}

void chacha20_xor(const uint8_t key[32], const uint8_t nonce[12], uint32_t counter,
                  const uint8_t* in, size_t len, uint8_t* out) {
    uint32_t k[8];
    uint32_t n[3];
    words_le(key, k, 8);
    words_le(nonce, n, 3);
    uint8_t block[64];
    while (len > 0) {
        chacha20_block(k, counter++, n, block);
        size_t take = len < 64 ? len : 64;
        for (size_t i = 0; i < take; i++) {
            out[i] = in[i] ^ block[i];
        }
        in += take;
        out += take;
        len -= take;
    }
    secure_zero(block, sizeof(block));
    secure_zero(k, sizeof(k));
}

// Poly1305 (RFC 8439 2.5) with the accumulator in three limbs of 44, 44
// and 42 bits, so every product fits a 128-bit integer. No branches on
// data.
#define M44 0xfffffffffffULL
#define M42 0x3ffffffffffULL

typedef struct {
    uint64_t r0, r1, r2, s1, s2;
    uint64_t h0, h1, h2;
    uint64_t pad0, pad1;
} poly1305;

static void poly1305_init(poly1305* p, const uint8_t key[32]) {
    uint64_t t0 = load_le64(key);
    uint64_t t1 = load_le64(key + 8);
    // r with the clamp from 2.5.1 applied.
    p->r0 = t0 & 0xffc0fffffffULL;
    p->r1 = ((t0 >> 44) | (t1 << 20)) & 0xfffffc0ffffULL;
    p->r2 = (t1 >> 24) & 0x00ffffffc0fULL;
    // 2^130 = 5 mod p, and limb weights 2^44 * 2^88 = 2^132 = 4 * 2^130.
    p->s1 = p->r1 * 20;
    p->s2 = p->r2 * 20;
    p->h0 = p->h1 = p->h2 = 0;
    p->pad0 = load_le64(key + 16);
    p->pad1 = load_le64(key + 24);
}

// One 16-byte block; hibit is 2^128 for full blocks, 0 for the padded
// last one (its 0x01 byte is already in the data).
static void poly1305_block(poly1305* p, const uint8_t m[16], uint64_t hibit) {
    uint64_t t0 = load_le64(m);
    uint64_t t1 = load_le64(m + 8);
    uint64_t h0 = p->h0 + (t0 & M44);
    uint64_t h1 = p->h1 + (((t0 >> 44) | (t1 << 20)) & M44);
    uint64_t h2 = p->h2 + (((t1 >> 24) & M42) | hibit);

    u128 d0 = (u128) h0 * p->r0 + (u128) h1 * p->s2 + (u128) h2 * p->s1;
    u128 d1 = (u128) h0 * p->r1 + (u128) h1 * p->r0 + (u128) h2 * p->s2;
    u128 d2 = (u128) h0 * p->r2 + (u128) h1 * p->r1 + (u128) h2 * p->r0;

    uint64_t c = (uint64_t) (d0 >> 44);
    h0 = (uint64_t) d0 & M44;
    d1 += c;
    c = (uint64_t) (d1 >> 44);
    h1 = (uint64_t) d1 & M44;
    d2 += c;
    c = (uint64_t) (d2 >> 42);
    h2 = (uint64_t) d2 & M42;
    h0 += c * 5;
    c = h0 >> 44;
    h0 &= M44;
    h1 += c;
    p->h0 = h0;
    p->h1 = h1;
    p->h2 = h2;
}

static void poly1305_update(poly1305* p, const uint8_t* m, size_t len) {
    while (len >= 16) {
        poly1305_block(p, m, 1ULL << 40);
        m += 16;
        len -= 16;
    }
    if (len > 0) {
        uint8_t last[16] = {0};
        for (size_t i = 0; i < len; i++) {
            last[i] = m[i];
        }
        last[len] = 1;
        poly1305_block(p, last, 0);
    }
}

// AEAD padding: zero bytes up to a 16-byte boundary, absorbed as full
// blocks (unlike the message padding in poly1305_update).
static void poly1305_update_pad16(poly1305* p, const uint8_t* m, size_t len) {
    while (len >= 16) {
        poly1305_block(p, m, 1ULL << 40);
        m += 16;
        len -= 16;
    }
    if (len > 0) {
        uint8_t last[16] = {0};
        for (size_t i = 0; i < len; i++) {
            last[i] = m[i];
        }
        poly1305_block(p, last, 1ULL << 40);
    }
}

static void poly1305_finish(poly1305* p, uint8_t tag[16]) {
    uint64_t h0 = p->h0, h1 = p->h1, h2 = p->h2;
    // Full carry.
    uint64_t c = h1 >> 44;
    h1 &= M44;
    h2 += c;
    c = h2 >> 42;
    h2 &= M42;
    h0 += c * 5;
    c = h0 >> 44;
    h0 &= M44;
    h1 += c;
    c = h1 >> 44;
    h1 &= M44;
    h2 += c;
    c = h2 >> 42;
    h2 &= M42;
    h0 += c * 5;
    c = h0 >> 44;
    h0 &= M44;
    h1 += c;

    // g = h + 5 - 2^130; take g if it didn't go negative (h >= p).
    uint64_t g0 = h0 + 5;
    c = g0 >> 44;
    g0 &= M44;
    uint64_t g1 = h1 + c;
    c = g1 >> 44;
    g1 &= M44;
    uint64_t g2 = h2 + c - (1ULL << 42);
    uint64_t take_g = (g2 >> 63) - 1;  // all ones if g2 >= 0
    h0 = (h0 & ~take_g) | (g0 & take_g);
    h1 = (h1 & ~take_g) | (g1 & take_g);
    h2 = (h2 & ~take_g) | (g2 & take_g);

    // h + s mod 2^128.
    uint64_t t0 = p->pad0, t1 = p->pad1;
    h0 += t0 & M44;
    c = h0 >> 44;
    h0 &= M44;
    h1 += (((t0 >> 44) | (t1 << 20)) & M44) + c;
    c = h1 >> 44;
    h1 &= M44;
    h2 += ((t1 >> 24) & M42) + c;
    h2 &= M42;

    store_le64(tag, h0 | (h1 << 44));
    store_le64(tag + 8, (h1 >> 20) | (h2 << 24));
    secure_zero(p, sizeof(*p));
}

void poly1305_mac(const uint8_t key[32], const uint8_t* msg, size_t len, uint8_t tag[16]) {
    poly1305 p;
    poly1305_init(&p, key);
    poly1305_update(&p, msg, len);
    poly1305_finish(&p, tag);
}

// RFC 8439 2.8: the one-time key is block 0's first 32 bytes; the MAC
// covers aad | pad16 | ciphertext | pad16 | le64(aad_len) | le64(len).
static void aead_tag(const uint8_t key[32], const uint8_t nonce[12], const uint8_t* aad, size_t aad_len,
                     const uint8_t* ct, size_t len, uint8_t tag[16]) {
    uint8_t otk[32] = {0};
    chacha20_xor(key, nonce, 0, otk, 32, otk);
    poly1305 p;
    poly1305_init(&p, otk);
    poly1305_update_pad16(&p, aad, aad_len);
    poly1305_update_pad16(&p, ct, len);
    uint8_t lengths[16];
    store_le64(lengths, aad_len);
    store_le64(lengths + 8, len);
    poly1305_update(&p, lengths, 16);
    poly1305_finish(&p, tag);
    secure_zero(otk, sizeof(otk));
}

void chacha20_poly1305_encrypt(const uint8_t key[32], const uint8_t nonce[12], const uint8_t* aad, size_t aad_len,
                               const uint8_t* in, size_t len, uint8_t* out, uint8_t tag[16]) {
    chacha20_xor(key, nonce, 1, in, len, out);
    aead_tag(key, nonce, aad, aad_len, out, len, tag);
}

bool chacha20_poly1305_decrypt(const uint8_t key[32], const uint8_t nonce[12], const uint8_t* aad, size_t aad_len,
                               const uint8_t* in, size_t len, const uint8_t tag[16], uint8_t* out) {
    uint8_t expected[16];
    aead_tag(key, nonce, aad, aad_len, in, len, expected);
    if (!ct_equal(expected, tag, 16)) {
        return false;
    }
    chacha20_xor(key, nonce, 1, in, len, out);
    return true;
}
