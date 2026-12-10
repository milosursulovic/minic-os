#include "x25519.h"
#include "mp.h"
#include "crypto_util.h"

// p = 2^255 - 19, big-endian.
static const uint8_t P25519[32] = {
    0x7f, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xed,
};

#define N 4

static void cswap(uint64_t* a, uint64_t* b, uint64_t mask) {
    for (int i = 0; i < N; i++) {
        uint64_t t = (a[i] ^ b[i]) & mask;
        a[i] ^= t;
        b[i] ^= t;
    }
}

// Little-endian bytes -> limbs.
static void from_le(uint64_t* out, const uint8_t in[32]) {
    for (int i = 0; i < N; i++) {
        out[i] = load_le64(in + 8 * i);
    }
}

bool x25519(uint8_t out[32], const uint8_t scalar[32], const uint8_t point[32]) {
    mp_mont f;
    mp_mont_init(&f, P25519, sizeof(P25519));

    uint8_t k[32];
    for (int i = 0; i < 32; i++) {
        k[i] = scalar[i];
    }
    k[0] &= 248;
    k[31] &= 127;
    k[31] |= 64;

    // The top bit of u is ignored; values in [p, 2^255) are reduced.
    uint64_t u[N];
    from_le(u, point);
    u[3] &= 0x7fffffffffffffffULL;
    mp_reduce_once(&f, u);

    uint64_t x1[N], x2[N], z2[N], x3[N], z3[N], a24[N];
    mp_to_mont(&f, x1, u);
    for (int i = 0; i < N; i++) {
        x2[i] = f.one[i];
        z2[i] = 0;
        x3[i] = x1[i];
        z3[i] = f.one[i];
    }
    uint64_t a24_plain[N] = {121665, 0, 0, 0};
    mp_to_mont(&f, a24, a24_plain);

    uint64_t swap = 0;
    for (int t = 254; t >= 0; t--) {
        uint64_t bit = (k[t >> 3] >> (t & 7)) & 1;
        swap ^= bit;
        cswap(x2, x3, 0 - swap);
        cswap(z2, z3, 0 - swap);
        swap = bit;

        uint64_t a[N], aa[N], b[N], bb[N], e[N], c[N], d[N], da[N], cb[N];
        mp_mod_add(&f, a, x2, z2);
        mp_mont_mul(&f, aa, a, a);
        mp_mod_sub(&f, b, x2, z2);
        mp_mont_mul(&f, bb, b, b);
        mp_mod_sub(&f, e, aa, bb);
        mp_mod_add(&f, c, x3, z3);
        mp_mod_sub(&f, d, x3, z3);
        mp_mont_mul(&f, da, d, a);
        mp_mont_mul(&f, cb, c, b);
        mp_mod_add(&f, x3, da, cb);
        mp_mont_mul(&f, x3, x3, x3);
        mp_mod_sub(&f, z3, da, cb);
        mp_mont_mul(&f, z3, z3, z3);
        mp_mont_mul(&f, z3, z3, x1);
        mp_mont_mul(&f, x2, aa, bb);
        mp_mont_mul(&f, z2, a24, e);
        mp_mod_add(&f, z2, z2, aa);
        mp_mont_mul(&f, z2, z2, e);
    }
    cswap(x2, x3, 0 - swap);
    cswap(z2, z3, 0 - swap);

    mp_mont_inv_prime(&f, z2, z2);
    mp_mont_mul(&f, x2, x2, z2);
    mp_from_mont(&f, x2, x2);
    for (int i = 0; i < N; i++) {
        store_le64(out + 8 * i, x2[i]);
    }

    uint8_t any = 0;
    for (int i = 0; i < 32; i++) {
        any |= out[i];
    }
    secure_zero(k, sizeof(k));
    secure_zero(x2, sizeof(x2));
    secure_zero(z2, sizeof(z2));
    secure_zero(x3, sizeof(x3));
    secure_zero(z3, sizeof(z3));
    return any != 0;
}

void x25519_base(uint8_t out[32], const uint8_t scalar[32]) {
    uint8_t nine[32] = {9};
    x25519(out, scalar, nine);
}
