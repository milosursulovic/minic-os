#include "ec.h"
#include "mp.h"
#include "crypto_util.h"

// Curve parameters (SEC 2 2.4.2 / 2.5.1): p, the group order n, b and
// the generator G, big-endian.
static const uint8_t P256_P[32] = {
    0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
};
static const uint8_t P256_N[32] = {
    0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xbc, 0xe6, 0xfa, 0xad, 0xa7, 0x17, 0x9e, 0x84, 0xf3, 0xb9, 0xca, 0xc2, 0xfc, 0x63, 0x25, 0x51,
};
static const uint8_t P256_B[32] = {
    0x5a, 0xc6, 0x35, 0xd8, 0xaa, 0x3a, 0x93, 0xe7, 0xb3, 0xeb, 0xbd, 0x55, 0x76, 0x98, 0x86, 0xbc,
    0x65, 0x1d, 0x06, 0xb0, 0xcc, 0x53, 0xb0, 0xf6, 0x3b, 0xce, 0x3c, 0x3e, 0x27, 0xd2, 0x60, 0x4b,
};
static const uint8_t P256_GX[32] = {
    0x6b, 0x17, 0xd1, 0xf2, 0xe1, 0x2c, 0x42, 0x47, 0xf8, 0xbc, 0xe6, 0xe5, 0x63, 0xa4, 0x40, 0xf2,
    0x77, 0x03, 0x7d, 0x81, 0x2d, 0xeb, 0x33, 0xa0, 0xf4, 0xa1, 0x39, 0x45, 0xd8, 0x98, 0xc2, 0x96,
};
static const uint8_t P256_GY[32] = {
    0x4f, 0xe3, 0x42, 0xe2, 0xfe, 0x1a, 0x7f, 0x9b, 0x8e, 0xe7, 0xeb, 0x4a, 0x7c, 0x0f, 0x9e, 0x16,
    0x2b, 0xce, 0x33, 0x57, 0x6b, 0x31, 0x5e, 0xce, 0xcb, 0xb6, 0x40, 0x68, 0x37, 0xbf, 0x51, 0xf5,
};
static const uint8_t P384_P[48] = {
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xfe,
    0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff,
};
static const uint8_t P384_N[48] = {
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xc7, 0x63, 0x4d, 0x81, 0xf4, 0x37, 0x2d, 0xdf,
    0x58, 0x1a, 0x0d, 0xb2, 0x48, 0xb0, 0xa7, 0x7a, 0xec, 0xec, 0x19, 0x6a, 0xcc, 0xc5, 0x29, 0x73,
};
static const uint8_t P384_B[48] = {
    0xb3, 0x31, 0x2f, 0xa7, 0xe2, 0x3e, 0xe7, 0xe4, 0x98, 0x8e, 0x05, 0x6b, 0xe3, 0xf8, 0x2d, 0x19,
    0x18, 0x1d, 0x9c, 0x6e, 0xfe, 0x81, 0x41, 0x12, 0x03, 0x14, 0x08, 0x8f, 0x50, 0x13, 0x87, 0x5a,
    0xc6, 0x56, 0x39, 0x8d, 0x8a, 0x2e, 0xd1, 0x9d, 0x2a, 0x85, 0xc8, 0xed, 0xd3, 0xec, 0x2a, 0xef,
};
static const uint8_t P384_GX[48] = {
    0xaa, 0x87, 0xca, 0x22, 0xbe, 0x8b, 0x05, 0x37, 0x8e, 0xb1, 0xc7, 0x1e, 0xf3, 0x20, 0xad, 0x74,
    0x6e, 0x1d, 0x3b, 0x62, 0x8b, 0xa7, 0x9b, 0x98, 0x59, 0xf7, 0x41, 0xe0, 0x82, 0x54, 0x2a, 0x38,
    0x55, 0x02, 0xf2, 0x5d, 0xbf, 0x55, 0x29, 0x6c, 0x3a, 0x54, 0x5e, 0x38, 0x72, 0x76, 0x0a, 0xb7,
};
static const uint8_t P384_GY[48] = {
    0x36, 0x17, 0xde, 0x4a, 0x96, 0x26, 0x2c, 0x6f, 0x5d, 0x9e, 0x98, 0xbf, 0x92, 0x92, 0xdc, 0x29,
    0xf8, 0xf4, 0x1d, 0xbd, 0x28, 0x9a, 0x14, 0x7c, 0xe9, 0xda, 0x31, 0x13, 0xb5, 0xf0, 0xb8, 0xc0,
    0x0a, 0x60, 0xb1, 0xce, 0x1d, 0x7e, 0x81, 0x9d, 0x7a, 0x43, 0x1d, 0x7c, 0x90, 0xea, 0x0e, 0x5f,
};

#define L 6  // limbs for the largest curve (P-384)

typedef struct {
    int n;            // limbs: 4 or 6
    size_t bytes;     // 32 or 48
    mp_mont p;        // the field
    mp_mont q;        // the group order
    uint64_t b[L];    // Montgomery form
    uint64_t gx[L];
    uint64_t gy[L];
} curve_ctx;

// Projective (X : Y : Z) in Montgomery form; infinity is (0 : 1 : 0).
typedef struct {
    uint64_t x[L], y[L], z[L];
} point;

size_t ec_bytes(ec_curve curve) {
    return curve == EC_P256 ? 32 : curve == EC_P384 ? 48 : 0;
}

static bool curve_setup(curve_ctx* c, ec_curve curve) {
    const uint8_t *p, *n, *b, *gx, *gy;
    if (curve == EC_P256) {
        p = P256_P, n = P256_N, b = P256_B, gx = P256_GX, gy = P256_GY;
    } else if (curve == EC_P384) {
        p = P384_P, n = P384_N, b = P384_B, gx = P384_GX, gy = P384_GY;
    } else {
        return false;
    }
    c->bytes = ec_bytes(curve);
    c->n = (int) c->bytes / 8;
    mp_mont_init(&c->p, p, c->bytes);
    mp_mont_init(&c->q, n, c->bytes);
    uint64_t t[L];
    mp_from_bytes(t, c->n, b, c->bytes);
    mp_to_mont(&c->p, c->b, t);
    mp_from_bytes(t, c->n, gx, c->bytes);
    mp_to_mont(&c->p, c->gx, t);
    mp_from_bytes(t, c->n, gy, c->bytes);
    mp_to_mont(&c->p, c->gy, t);
    return true;
}

static void copy(uint64_t* r, const uint64_t* a, int n) {
    for (int i = 0; i < n; i++) {
        r[i] = a[i];
    }
}

// Renes-Costello-Batina 2016, algorithm 4 (complete addition, a = -3).
// r may alias p1 or p2.
static void point_add(const curve_ctx* c, point* r, const point* p1, const point* p2) {
    const mp_mont* f = &c->p;
    const uint64_t *X1 = p1->x, *Y1 = p1->y, *Z1 = p1->z;
    const uint64_t *X2 = p2->x, *Y2 = p2->y, *Z2 = p2->z;
    uint64_t t0[L], t1[L], t2[L], t3[L], t4[L], X3[L], Y3[L], Z3[L];

    mp_mont_mul(f, t0, X1, X2);
    mp_mont_mul(f, t1, Y1, Y2);
    mp_mont_mul(f, t2, Z1, Z2);
    mp_mod_add(f, t3, X1, Y1);
    mp_mod_add(f, t4, X2, Y2);
    mp_mont_mul(f, t3, t3, t4);
    mp_mod_add(f, t4, t0, t1);
    mp_mod_sub(f, t3, t3, t4);
    mp_mod_add(f, t4, Y1, Z1);
    mp_mod_add(f, X3, Y2, Z2);
    mp_mont_mul(f, t4, t4, X3);
    mp_mod_add(f, X3, t1, t2);
    mp_mod_sub(f, t4, t4, X3);
    mp_mod_add(f, X3, X1, Z1);
    mp_mod_add(f, Y3, X2, Z2);
    mp_mont_mul(f, X3, X3, Y3);
    mp_mod_add(f, Y3, t0, t2);
    mp_mod_sub(f, Y3, X3, Y3);
    mp_mont_mul(f, Z3, c->b, t2);
    mp_mod_sub(f, X3, Y3, Z3);
    mp_mod_add(f, Z3, X3, X3);
    mp_mod_add(f, X3, X3, Z3);
    mp_mod_sub(f, Z3, t1, X3);
    mp_mod_add(f, X3, t1, X3);
    mp_mont_mul(f, Y3, c->b, Y3);
    mp_mod_add(f, t1, t2, t2);
    mp_mod_add(f, t2, t1, t2);
    mp_mod_sub(f, Y3, Y3, t2);
    mp_mod_sub(f, Y3, Y3, t0);
    mp_mod_add(f, t1, Y3, Y3);
    mp_mod_add(f, Y3, t1, Y3);
    mp_mod_add(f, t1, t0, t0);
    mp_mod_add(f, t0, t1, t0);
    mp_mod_sub(f, t0, t0, t2);
    mp_mont_mul(f, t1, t4, Y3);
    mp_mont_mul(f, t2, t0, Y3);
    mp_mont_mul(f, Y3, X3, Z3);
    mp_mod_add(f, Y3, Y3, t2);
    mp_mont_mul(f, X3, t3, X3);
    mp_mod_sub(f, X3, X3, t1);
    mp_mont_mul(f, Z3, t4, Z3);
    mp_mont_mul(f, t1, t3, t0);
    mp_mod_add(f, Z3, Z3, t1);

    copy(r->x, X3, c->n);
    copy(r->y, Y3, c->n);
    copy(r->z, Z3, c->n);
}

// r = k * pt, k big-endian of c->bytes bytes. Double-and-add-always with a
// masked select: the same work for every bit of k.
static void point_mul(const curve_ctx* c, point* r, const point* pt, const uint8_t* k) {
    point acc, sum;
    for (int i = 0; i < c->n; i++) {
        acc.x[i] = 0;
        acc.y[i] = c->p.one[i];
        acc.z[i] = 0;
    }
    for (size_t byte = 0; byte < c->bytes; byte++) {
        for (int bit = 7; bit >= 0; bit--) {
            point_add(c, &acc, &acc, &acc);
            point_add(c, &sum, &acc, pt);
            uint64_t mask = 0 - (uint64_t) ((k[byte] >> bit) & 1);
            mp_cselect(acc.x, sum.x, acc.x, mask, c->n);
            mp_cselect(acc.y, sum.y, acc.y, mask, c->n);
            mp_cselect(acc.z, sum.z, acc.z, mask, c->n);
        }
    }
    *r = acc;
    secure_zero(&acc, sizeof(acc));
    secure_zero(&sum, sizeof(sum));
}

static void generator(const curve_ctx* c, point* g) {
    copy(g->x, c->gx, c->n);
    copy(g->y, c->gy, c->n);
    copy(g->z, c->p.one, c->n);
}

// Affine x and y as plain (non-Montgomery) numbers; false at infinity.
static bool to_affine(const curve_ctx* c, const point* pt, uint64_t* x, uint64_t* y) {
    if (mp_is_zero(pt->z, c->n)) {
        return false;
    }
    uint64_t zinv[L];
    mp_mont_inv_prime(&c->p, zinv, pt->z);
    mp_mont_mul(&c->p, x, pt->x, zinv);
    mp_from_mont(&c->p, x, x);
    if (y) {
        mp_mont_mul(&c->p, y, pt->y, zinv);
        mp_from_mont(&c->p, y, y);
    }
    return true;
}

// 0x04 | X | Y with X, Y < p and y^2 = x^3 - 3x + b.
static bool decode_point(const curve_ctx* c, const uint8_t* in, size_t len, point* pt) {
    if (len != 1 + 2 * c->bytes || in[0] != 0x04) {
        return false;
    }
    uint64_t x[L], y[L];
    mp_from_bytes(x, c->n, in + 1, c->bytes);
    mp_from_bytes(y, c->n, in + 1 + c->bytes, c->bytes);
    if (mp_cmp(x, c->p.m, c->n) >= 0 || mp_cmp(y, c->p.m, c->n) >= 0) {
        return false;
    }
    mp_to_mont(&c->p, pt->x, x);
    mp_to_mont(&c->p, pt->y, y);
    copy(pt->z, c->p.one, c->n);

    uint64_t lhs[L], rhs[L], t[L];
    mp_mont_mul(&c->p, lhs, pt->y, pt->y);
    mp_mont_mul(&c->p, rhs, pt->x, pt->x);
    mp_mont_mul(&c->p, rhs, rhs, pt->x);
    mp_mod_add(&c->p, t, pt->x, pt->x);
    mp_mod_add(&c->p, t, t, pt->x);
    mp_mod_sub(&c->p, rhs, rhs, t);
    mp_mod_add(&c->p, rhs, rhs, c->b);
    return mp_cmp(lhs, rhs, c->n) == 0;
}

// A scalar in [1, n-1].
static bool scalar_ok(const curve_ctx* c, const uint8_t* k) {
    uint64_t v[L];
    mp_from_bytes(v, c->n, k, c->bytes);
    bool ok = !mp_is_zero(v, c->n) && mp_cmp(v, c->q.m, c->n) < 0;
    secure_zero(v, sizeof(v));
    return ok;
}

bool ec_ecdh(ec_curve curve, const uint8_t* private_key, const uint8_t* peer_point, size_t peer_len,
             uint8_t* shared) {
    curve_ctx c;
    point peer, r;
    if (!curve_setup(&c, curve) || !scalar_ok(&c, private_key) || !decode_point(&c, peer_point, peer_len, &peer)) {
        return false;
    }
    point_mul(&c, &r, &peer, private_key);
    uint64_t x[L];
    bool ok = to_affine(&c, &r, x, NULL);
    if (ok) {
        mp_to_bytes(shared, c.bytes, x, c.n);
    }
    secure_zero(&r, sizeof(r));
    secure_zero(x, sizeof(x));
    return ok;
}

bool ec_public_key(ec_curve curve, const uint8_t* private_key, uint8_t* public_point) {
    curve_ctx c;
    point g, r;
    if (!curve_setup(&c, curve) || !scalar_ok(&c, private_key)) {
        return false;
    }
    generator(&c, &g);
    point_mul(&c, &r, &g, private_key);
    uint64_t x[L], y[L];
    if (!to_affine(&c, &r, x, y)) {
        return false;
    }
    public_point[0] = 0x04;
    mp_to_bytes(public_point + 1, c.bytes, x, c.n);
    mp_to_bytes(public_point + 1 + c.bytes, c.bytes, y, c.n);
    secure_zero(&r, sizeof(r));
    return true;
}

bool ec_ecdsa_verify(ec_curve curve, const uint8_t* public_point, size_t public_len,
                     const uint8_t* hash, size_t hash_len, const uint8_t* r, const uint8_t* s) {
    curve_ctx c;
    point q, g;
    if (!curve_setup(&c, curve) || !decode_point(&c, public_point, public_len, &q)) {
        return false;
    }
    if (!scalar_ok(&c, r) || !scalar_ok(&c, s)) {
        return false;
    }
    const mp_mont* o = &c.q;

    // e = the leftmost bits of the hash, as many as n has (both curves'
    // orders are a whole number of bytes long), reduced mod n.
    uint64_t e[L], rv[L], sv[L];
    size_t take = hash_len < c.bytes ? hash_len : c.bytes;
    mp_from_bytes(e, c.n, hash, take);
    mp_reduce_once(o, e);
    mp_from_bytes(rv, c.n, r, c.bytes);
    mp_from_bytes(sv, c.n, s, c.bytes);

    // w = s^-1, u1 = e*w, u2 = r*w (mod n).
    uint64_t w[L], u1[L], u2[L], t[L];
    mp_to_mont(o, w, sv);
    mp_mont_inv_prime(o, w, w);
    mp_to_mont(o, t, e);
    mp_mont_mul(o, u1, t, w);
    mp_from_mont(o, u1, u1);
    mp_to_mont(o, t, rv);
    mp_mont_mul(o, u2, t, w);
    mp_from_mont(o, u2, u2);

    uint8_t u1b[EC_MAX_BYTES], u2b[EC_MAX_BYTES];
    mp_to_bytes(u1b, c.bytes, u1, c.n);
    mp_to_bytes(u2b, c.bytes, u2, c.n);

    point a, b;
    generator(&c, &g);
    point_mul(&c, &a, &g, u1b);
    point_mul(&c, &b, &q, u2b);
    point_add(&c, &a, &a, &b);

    uint64_t x[L];
    if (!to_affine(&c, &a, x, NULL)) {
        return false;
    }
    // x < p < 2n for both curves: one subtraction reduces it mod n.
    mp_reduce_once(o, x);
    return mp_cmp(x, rv, c.n) == 0;
}

// One DER INTEGER at der[*pos], written zero-padded to `bytes`.
static bool der_integer(const uint8_t* der, size_t end, size_t* pos, uint8_t* out, size_t bytes) {
    if (*pos + 2 > end || der[*pos] != 0x02) {
        return false;
    }
    size_t len = der[*pos + 1];
    if (len == 0 || len >= 0x80 || *pos + 2 + len > end) {
        return false;
    }
    const uint8_t* v = der + *pos + 2;
    if (v[0] & 0x80) {
        return false;  // negative
    }
    if (v[0] == 0 && len > 1 && !(v[1] & 0x80)) {
        return false;  // a leading zero DER doesn't need
    }
    *pos += 2 + len;
    if (v[0] == 0 && len > 1) {
        v++;
        len--;
    }
    if (len > bytes) {
        return false;
    }
    for (size_t i = 0; i < bytes; i++) {
        out[i] = i < bytes - len ? 0 : v[i - (bytes - len)];
    }
    return true;
}

bool ec_ecdsa_sig_from_der(ec_curve curve, const uint8_t* der, size_t der_len, uint8_t* r, uint8_t* s) {
    size_t bytes = ec_bytes(curve);
    // Both curves' signatures are under 128 bytes, so DER requires the
    // one-byte length form.
    if (bytes == 0 || der_len < 2 || der[0] != 0x30 || der[1] >= 0x80 || (size_t) der[1] + 2 != der_len) {
        return false;
    }
    size_t pos = 2;
    return der_integer(der, der_len, &pos, r, bytes) && der_integer(der, der_len, &pos, s, bytes) && pos == der_len;
}
