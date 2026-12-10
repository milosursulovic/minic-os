#include "rsa.h"
#include "mp.h"
#include "crypto_util.h"

#define RSA_MAX_BYTES (MP_MAX_LIMBS * 8)

// RFC 8017 9.2 note 1: DER of DigestInfo { AlgorithmIdentifier, OCTET
// STRING } up to the digest itself.
static const uint8_t DI_SHA256[19] = {0x30, 0x31, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01,
                                      0x65, 0x03, 0x04, 0x02, 0x01, 0x05, 0x00, 0x04, 0x20};
static const uint8_t DI_SHA384[19] = {0x30, 0x41, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01,
                                      0x65, 0x03, 0x04, 0x02, 0x02, 0x05, 0x00, 0x04, 0x30};
static const uint8_t DI_SHA512[19] = {0x30, 0x51, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01,
                                      0x65, 0x03, 0x04, 0x02, 0x03, 0x05, 0x00, 0x04, 0x40};

// RSAVP1 (RFC 8017 5.2.2): em = sig^e mod n as k bytes, k = the length of
// n without leading zeros. Also returns n's bit length.
static bool rsa_public(const uint8_t* n, size_t n_len, const uint8_t* e, size_t e_len, const uint8_t* sig,
                       size_t sig_len, uint8_t* em, size_t* k_out, int* bits_out) {
    while (n_len > 0 && n[0] == 0) {
        n++;
        n_len--;
    }
    while (e_len > 0 && e[0] == 0) {
        e++;
        e_len--;
    }
    mp_mont ctx;
    if (n_len < 128 || sig_len != n_len || e_len == 0 || e_len > n_len || !mp_mont_init(&ctx, n, n_len)) {
        return false;
    }
    uint64_t s[MP_MAX_LIMBS];
    mp_from_bytes(s, ctx.n, sig, sig_len);
    if (mp_cmp(s, ctx.m, ctx.n) >= 0) {
        return false;
    }
    mp_to_mont(&ctx, s, s);
    mp_mont_pow(&ctx, s, s, e, e_len);
    mp_from_mont(&ctx, s, s);
    mp_to_bytes(em, n_len, s, ctx.n);
    *k_out = n_len;
    *bits_out = mp_bit_length(ctx.m, ctx.n);
    return true;
}

bool rsa_pkcs1_verify(const uint8_t* n, size_t n_len, const uint8_t* e, size_t e_len, hash_alg alg,
                      const uint8_t* hash, const uint8_t* sig, size_t sig_len) {
    const uint8_t* prefix = alg == HASH_SHA256 ? DI_SHA256 : alg == HASH_SHA384 ? DI_SHA384 : DI_SHA512;
    size_t h_len = hash_len(alg);
    uint8_t em[RSA_MAX_BYTES];
    size_t k;
    int bits;
    if (h_len == 0 || !rsa_public(n, n_len, e, e_len, sig, sig_len, em, &k, &bits)) {
        return false;
    }
    size_t t_len = sizeof(DI_SHA256) + h_len;
    if (k < t_len + 11) {
        return false;
    }
    // Build the one valid encoding and compare (RFC 8017 8.2.2 step 3-4):
    // 00 01 FF..FF 00 DigestInfo hash. Never parse the decrypted block.
    uint8_t expected[RSA_MAX_BYTES];
    size_t pad_end = k - t_len - 1;
    expected[0] = 0x00;
    expected[1] = 0x01;
    for (size_t i = 2; i < pad_end; i++) {
        expected[i] = 0xff;
    }
    expected[pad_end] = 0x00;
    for (size_t i = 0; i < sizeof(DI_SHA256); i++) {
        expected[pad_end + 1 + i] = prefix[i];
    }
    for (size_t i = 0; i < h_len; i++) {
        expected[pad_end + 1 + sizeof(DI_SHA256) + i] = hash[i];
    }
    return ct_equal(em, expected, k);
}

// MGF1 (RFC 8017 B.2.1), XORed into out.
static void mgf1_xor(hash_alg alg, const uint8_t* seed, size_t seed_len, uint8_t* out, size_t len) {
    size_t h_len = hash_len(alg);
    uint8_t block[HASH_MAX_LEN];
    for (uint32_t counter = 0; len > 0; counter++) {
        uint8_t c[4];
        store_be32(c, counter);
        hash_ctx ctx;
        hash_init(&ctx, alg);
        hash_update(&ctx, seed, seed_len);
        hash_update(&ctx, c, 4);
        hash_final(&ctx, block);
        size_t take = len < h_len ? len : h_len;
        for (size_t i = 0; i < take; i++) {
            out[i] ^= block[i];
        }
        out += take;
        len -= take;
    }
}

// EMSA-PSS-VERIFY (RFC 8017 9.1.2).
bool rsa_pss_verify(const uint8_t* n, size_t n_len, const uint8_t* e, size_t e_len, hash_alg alg,
                    size_t salt_len, const uint8_t* hash, const uint8_t* sig, size_t sig_len) {
    size_t h_len = hash_len(alg);
    uint8_t m[RSA_MAX_BYTES];
    size_t k;
    int bits;
    if (h_len == 0 || !rsa_public(n, n_len, e, e_len, sig, sig_len, m, &k, &bits)) {
        return false;
    }
    size_t em_bits = (size_t) bits - 1;
    size_t em_len = (em_bits + 7) / 8;
    // When em_bits is a multiple of 8, EM is one byte shorter than the
    // modulus and the dropped top byte must be zero (RFC 8017 8.1.2).
    if (em_len < k && m[0] != 0) {
        return false;
    }
    const uint8_t* em = m + (k - em_len);
    if (em_len < h_len + salt_len + 2 || em[em_len - 1] != 0xbc) {
        return false;
    }
    size_t db_len = em_len - h_len - 1;
    const uint8_t* h = em + db_len;
    uint8_t top_mask = (uint8_t) (0xff >> (8 * em_len - em_bits));
    if (em[0] & ~top_mask) {
        return false;
    }
    uint8_t db[RSA_MAX_BYTES];
    for (size_t i = 0; i < db_len; i++) {
        db[i] = em[i];
    }
    mgf1_xor(alg, h, h_len, db, db_len);
    db[0] &= top_mask;

    size_t ps_len = db_len - salt_len - 1;
    for (size_t i = 0; i < ps_len; i++) {
        if (db[i] != 0) {
            return false;
        }
    }
    if (db[ps_len] != 0x01) {
        return false;
    }

    // H' = Hash(00 x 8 | mHash | salt).
    uint8_t zeros[8] = {0};
    uint8_t h2[HASH_MAX_LEN];
    hash_ctx ctx;
    hash_init(&ctx, alg);
    hash_update(&ctx, zeros, 8);
    hash_update(&ctx, hash, h_len);
    hash_update(&ctx, db + db_len - salt_len, salt_len);
    hash_final(&ctx, h2);
    return ct_equal(h, h2, h_len);
}
