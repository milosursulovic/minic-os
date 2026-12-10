#include "aes.h"
#include "crypto_util.h"

// FIPS-197 figure 7: the multiplicative inverse in GF(2^8) followed by the
// affine transform.
static const uint8_t SBOX[256] = {
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
    0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
    0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
    0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
    0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
    0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
    0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
    0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
    0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
    0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
    0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
    0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
    0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
    0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
    0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
    0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16,
};

static inline uint8_t xtime(uint8_t x) {
    return (uint8_t) ((x << 1) ^ (0x1b & (uint8_t) -(x >> 7)));
}

// FIPS-197 5.2.
bool aes_init(aes_key* key, const uint8_t* bytes, size_t key_len) {
    if (key_len != 16 && key_len != 24 && key_len != 32) {
        return false;
    }
    int nk = (int) key_len / 4;
    key->rounds = nk + 6;
    int words = 4 * (key->rounds + 1);
    uint8_t* w = key->rk;
    for (size_t i = 0; i < key_len; i++) {
        w[i] = bytes[i];
    }
    uint8_t rcon = 1;
    for (int i = nk; i < words; i++) {
        uint8_t t[4] = {w[(i - 1) * 4], w[(i - 1) * 4 + 1], w[(i - 1) * 4 + 2], w[(i - 1) * 4 + 3]};
        if (i % nk == 0) {
            uint8_t first = t[0];
            t[0] = SBOX[t[1]] ^ rcon;
            t[1] = SBOX[t[2]];
            t[2] = SBOX[t[3]];
            t[3] = SBOX[first];
            rcon = xtime(rcon);
        } else if (nk > 6 && i % nk == 4) {
            for (int j = 0; j < 4; j++) {
                t[j] = SBOX[t[j]];
            }
        }
        for (int j = 0; j < 4; j++) {
            w[i * 4 + j] = w[(i - nk) * 4 + j] ^ t[j];
        }
    }
    return true;
}

// The state is the 16 input bytes in order: s[r + 4c] is row r, column c.
void aes_encrypt_block(const aes_key* key, const uint8_t in[16], uint8_t out[16]) {
    uint8_t s[16];
    for (int i = 0; i < 16; i++) {
        s[i] = in[i] ^ key->rk[i];
    }
    for (int round = 1; round <= key->rounds; round++) {
        uint8_t t[16];
        // SubBytes + ShiftRows: row r moves left by r columns.
        for (int c = 0; c < 4; c++) {
            for (int r = 0; r < 4; r++) {
                t[r + 4 * c] = SBOX[s[r + 4 * ((c + r) & 3)]];
            }
        }
        if (round != key->rounds) {
            for (int c = 0; c < 4; c++) {
                uint8_t a0 = t[4 * c], a1 = t[4 * c + 1], a2 = t[4 * c + 2], a3 = t[4 * c + 3];
                uint8_t all = a0 ^ a1 ^ a2 ^ a3;
                t[4 * c] = a0 ^ all ^ xtime(a0 ^ a1);
                t[4 * c + 1] = a1 ^ all ^ xtime(a1 ^ a2);
                t[4 * c + 2] = a2 ^ all ^ xtime(a2 ^ a3);
                t[4 * c + 3] = a3 ^ all ^ xtime(a3 ^ a0);
            }
        }
        for (int i = 0; i < 16; i++) {
            s[i] = t[i] ^ key->rk[round * 16 + i];
        }
    }
    for (int i = 0; i < 16; i++) {
        out[i] = s[i];
    }
}

// GHASH (SP 800-38D 6.4): Y = (Y ^ X) * H in GF(2^128), bit 0 = the most
// significant bit of the first byte. Bit by bit with masks, no
// data-dependent branches or table lookups.
typedef struct {
    uint64_t h_hi, h_lo;
    uint64_t y_hi, y_lo;
} ghash;

static void ghash_block(ghash* g, const uint8_t block[16]) {
    uint64_t x_hi = g->y_hi ^ load_be64(block);
    uint64_t x_lo = g->y_lo ^ load_be64(block + 8);
    uint64_t z_hi = 0, z_lo = 0;
    uint64_t v_hi = g->h_hi, v_lo = g->h_lo;
    for (int i = 0; i < 128; i++) {
        uint64_t bit = i < 64 ? (x_hi >> (63 - i)) & 1 : (x_lo >> (127 - i)) & 1;
        uint64_t mask = 0 - bit;
        z_hi ^= v_hi & mask;
        z_lo ^= v_lo & mask;
        uint64_t lsb = 0 - (v_lo & 1);
        v_lo = (v_lo >> 1) | (v_hi << 63);
        v_hi = (v_hi >> 1) ^ (0xe100000000000000ULL & lsb);
    }
    g->y_hi = z_hi;
    g->y_lo = z_lo;
}

// Absorbs data zero-padded to a multiple of 16 bytes.
static void ghash_padded(ghash* g, const uint8_t* data, size_t len) {
    while (len >= 16) {
        ghash_block(g, data);
        data += 16;
        len -= 16;
    }
    if (len > 0) {
        uint8_t last[16] = {0};
        for (size_t i = 0; i < len; i++) {
            last[i] = data[i];
        }
        ghash_block(g, last);
    }
}

static void ghash_lengths(ghash* g, uint64_t a_bytes, uint64_t c_bytes) {
    uint8_t block[16];
    store_be64(block, a_bytes * 8);
    store_be64(block + 8, c_bytes * 8);
    ghash_block(g, block);
}

static void inc32(uint8_t counter[16]) {
    uint32_t c = load_be32(counter + 12) + 1;
    store_be32(counter + 12, c);
}

// Shared by encrypt and decrypt: H, J0 and the tag mask E(K, J0).
static bool gcm_setup(aes_key* aes, ghash* g, uint8_t j0[16], const uint8_t* key, size_t key_len,
                      const uint8_t* iv, size_t iv_len) {
    if (iv_len == 0 || !aes_init(aes, key, key_len)) {
        return false;
    }
    uint8_t h[16] = {0};
    aes_encrypt_block(aes, h, h);
    g->h_hi = load_be64(h);
    g->h_lo = load_be64(h + 8);
    g->y_hi = 0;
    g->y_lo = 0;
    if (iv_len == 12) {
        for (int i = 0; i < 12; i++) {
            j0[i] = iv[i];
        }
        j0[12] = 0;
        j0[13] = 0;
        j0[14] = 0;
        j0[15] = 1;
    } else {
        ghash_padded(g, iv, iv_len);
        ghash_lengths(g, 0, iv_len);
        store_be64(j0, g->y_hi);
        store_be64(j0 + 8, g->y_lo);
        g->y_hi = 0;
        g->y_lo = 0;
    }
    return true;
}

static void gcm_ctr(const aes_key* aes, const uint8_t j0[16], const uint8_t* in, size_t len, uint8_t* out) {
    uint8_t counter[16];
    for (int i = 0; i < 16; i++) {
        counter[i] = j0[i];
    }
    while (len > 0) {
        uint8_t ks[16];
        inc32(counter);
        aes_encrypt_block(aes, counter, ks);
        size_t take = len < 16 ? len : 16;
        for (size_t i = 0; i < take; i++) {
            out[i] = in[i] ^ ks[i];
        }
        in += take;
        out += take;
        len -= take;
    }
}

static void gcm_tag(const aes_key* aes, ghash* g, const uint8_t j0[16], const uint8_t* aad, size_t aad_len,
                    const uint8_t* ct, size_t len, uint8_t full[16]) {
    ghash_padded(g, aad, aad_len);
    ghash_padded(g, ct, len);
    ghash_lengths(g, aad_len, len);
    aes_encrypt_block(aes, j0, full);
    store_be64(full, load_be64(full) ^ g->y_hi);
    store_be64(full + 8, load_be64(full + 8) ^ g->y_lo);
}

bool aes_gcm_encrypt(const uint8_t* key, size_t key_len, const uint8_t* iv, size_t iv_len,
                     const uint8_t* aad, size_t aad_len, const uint8_t* in, size_t len,
                     uint8_t* out, uint8_t* tag, size_t tag_len) {
    aes_key aes;
    ghash g;
    uint8_t j0[16];
    if (tag_len < 4 || tag_len > 16 || !gcm_setup(&aes, &g, j0, key, key_len, iv, iv_len)) {
        return false;
    }
    gcm_ctr(&aes, j0, in, len, out);
    uint8_t full[16];
    gcm_tag(&aes, &g, j0, aad, aad_len, out, len, full);
    for (size_t i = 0; i < tag_len; i++) {
        tag[i] = full[i];
    }
    secure_zero(&aes, sizeof(aes));
    secure_zero(&g, sizeof(g));
    return true;
}

bool aes_gcm_decrypt(const uint8_t* key, size_t key_len, const uint8_t* iv, size_t iv_len,
                     const uint8_t* aad, size_t aad_len, const uint8_t* in, size_t len,
                     const uint8_t* tag, size_t tag_len, uint8_t* out) {
    aes_key aes;
    ghash g;
    uint8_t j0[16];
    if (tag_len < 4 || tag_len > 16 || !gcm_setup(&aes, &g, j0, key, key_len, iv, iv_len)) {
        return false;
    }
    uint8_t full[16];
    gcm_tag(&aes, &g, j0, aad, aad_len, in, len, full);
    bool ok = ct_equal(full, tag, tag_len);
    if (ok) {
        gcm_ctr(&aes, j0, in, len, out);
    }
    secure_zero(&aes, sizeof(aes));
    secure_zero(&g, sizeof(g));
    return ok;
}
