#include "mp.h"
#include "crypto_util.h"

bool mp_from_bytes(uint64_t* out, int n, const uint8_t* be, size_t len) {
    for (int i = 0; i < n; i++) {
        out[i] = 0;
    }
    for (size_t k = 0; k < len; k++) {  // k = byte position from the least significant end
        uint8_t byte = be[len - 1 - k];
        if (k / 8 >= (size_t) n) {
            if (byte != 0) {
                return false;
            }
            continue;
        }
        out[k / 8] |= (uint64_t) byte << (8 * (k % 8));
    }
    return true;
}

bool mp_to_bytes(uint8_t* be, size_t len, const uint64_t* a, int n) {
    for (size_t k = len; k < (size_t) n * 8; k++) {
        if ((a[k / 8] >> (8 * (k % 8))) & 0xff) {
            return false;
        }
    }
    for (size_t k = 0; k < len; k++) {
        be[len - 1 - k] = k / 8 < (size_t) n ? (uint8_t) (a[k / 8] >> (8 * (k % 8))) : 0;
    }
    return true;
}

int mp_cmp(const uint64_t* a, const uint64_t* b, int n) {
    for (int i = n - 1; i >= 0; i--) {
        if (a[i] != b[i]) {
            return a[i] < b[i] ? -1 : 1;
        }
    }
    return 0;
}

bool mp_is_zero(const uint64_t* a, int n) {
    uint64_t any = 0;
    for (int i = 0; i < n; i++) {
        any |= a[i];
    }
    return any == 0;
}

int mp_bit_length(const uint64_t* a, int n) {
    for (int i = n - 1; i >= 0; i--) {
        if (a[i] != 0) {
            int bits = 64;
            while (!((a[i] >> (bits - 1)) & 1)) {
                bits--;
            }
            return i * 64 + bits;
        }
    }
    return 0;
}

void mp_cselect(uint64_t* r, const uint64_t* a, const uint64_t* b, uint64_t mask, int n) {
    for (int i = 0; i < n; i++) {
        r[i] = (a[i] & mask) | (b[i] & ~mask);
    }
}

// r = (top:t) mod m for a value below 2m: subtract m unless that borrows
// out of the top word.
static void final_sub(const mp_mont* ctx, uint64_t* r, const uint64_t* t, uint64_t top) {
    uint64_t d[MP_MAX_LIMBS];
    uint64_t borrow = 0;
    for (int i = 0; i < ctx->n; i++) {
        u128 diff = (u128) t[i] - ctx->m[i] - borrow;
        d[i] = (uint64_t) diff;
        borrow = (uint64_t) (diff >> 64) & 1;
    }
    uint64_t use_d = 0 - ((top | (borrow ^ 1)) & 1);
    mp_cselect(r, d, t, use_d, ctx->n);
}

// CIOS Montgomery multiplication: r = a * b / R mod m.
void mp_mont_mul(const mp_mont* ctx, uint64_t* r, const uint64_t* a, const uint64_t* b) {
    int n = ctx->n;
    if (n < 1 || n > MP_MAX_LIMBS) {
        __builtin_unreachable();  // mp_mont_init guarantees it
    }
    uint64_t t[MP_MAX_LIMBS + 2];
    for (int i = 0; i < n + 2; i++) {
        t[i] = 0;
    }
    for (int i = 0; i < n; i++) {
        uint64_t c = 0;
        for (int j = 0; j < n; j++) {
            u128 s = (u128) a[j] * b[i] + t[j] + c;
            t[j] = (uint64_t) s;
            c = (uint64_t) (s >> 64);
        }
        u128 s = (u128) t[n] + c;
        t[n] = (uint64_t) s;
        t[n + 1] = (uint64_t) (s >> 64);

        uint64_t q = t[0] * ctx->m0inv;
        s = (u128) q * ctx->m[0] + t[0];
        c = (uint64_t) (s >> 64);
        for (int j = 1; j < n; j++) {
            s = (u128) q * ctx->m[j] + t[j] + c;
            t[j - 1] = (uint64_t) s;
            c = (uint64_t) (s >> 64);
        }
        s = (u128) t[n] + c;
        t[n - 1] = (uint64_t) s;
        t[n] = t[n + 1] + (uint64_t) (s >> 64);
    }
    final_sub(ctx, r, t, t[n]);
}

void mp_mod_add(const mp_mont* ctx, uint64_t* r, const uint64_t* a, const uint64_t* b) {
    uint64_t t[MP_MAX_LIMBS];
    uint64_t carry = 0;
    for (int i = 0; i < ctx->n; i++) {
        u128 s = (u128) a[i] + b[i] + carry;
        t[i] = (uint64_t) s;
        carry = (uint64_t) (s >> 64);
    }
    final_sub(ctx, r, t, carry);
}

void mp_mod_sub(const mp_mont* ctx, uint64_t* r, const uint64_t* a, const uint64_t* b) {
    uint64_t t[MP_MAX_LIMBS];
    uint64_t borrow = 0;
    for (int i = 0; i < ctx->n; i++) {
        u128 d = (u128) a[i] - b[i] - borrow;
        t[i] = (uint64_t) d;
        borrow = (uint64_t) (d >> 64) & 1;
    }
    uint64_t mask = 0 - borrow;  // went negative: add m back
    uint64_t carry = 0;
    for (int i = 0; i < ctx->n; i++) {
        u128 s = (u128) t[i] + (ctx->m[i] & mask) + carry;
        r[i] = (uint64_t) s;
        carry = (uint64_t) (s >> 64);
    }
}

void mp_reduce_once(const mp_mont* ctx, uint64_t* a) {
    final_sub(ctx, a, a, 0);
}

void mp_to_mont(const mp_mont* ctx, uint64_t* r, const uint64_t* a) {
    mp_mont_mul(ctx, r, a, ctx->rr);
}

void mp_from_mont(const mp_mont* ctx, uint64_t* r, const uint64_t* a) {
    uint64_t one[MP_MAX_LIMBS];
    for (int i = 0; i < ctx->n; i++) {
        one[i] = i == 0;
    }
    mp_mont_mul(ctx, r, a, one);
}

bool mp_mont_init(mp_mont* ctx, const uint8_t* m_be, size_t len) {
    while (len > 0 && m_be[0] == 0) {
        m_be++;
        len--;
    }
    if (len == 0 || len > MP_MAX_LIMBS * 8 || !(m_be[len - 1] & 1)) {
        return false;
    }
    int n = (int) ((len + 7) / 8);
    ctx->n = n;
    mp_from_bytes(ctx->m, n, m_be, len);
    if (n == 1 && ctx->m[0] == 1) {
        return false;
    }

    // Newton's iteration doubles the correct low bits each step; m*m = 1
    // mod 8 for odd m gives 3 to start with.
    uint64_t inv = ctx->m[0];
    for (int i = 0; i < 5; i++) {
        inv *= 2 - ctx->m[0] * inv;
    }
    ctx->m0inv = 0 - inv;

    // R mod m and R^2 mod m by doubling 1 (64n and 128n times).
    uint64_t x[MP_MAX_LIMBS];
    for (int i = 0; i < n; i++) {
        x[i] = i == 0;
    }
    for (int i = 0; i < 64 * n; i++) {
        mp_mod_add(ctx, x, x, x);
    }
    for (int i = 0; i < n; i++) {
        ctx->one[i] = x[i];
    }
    for (int i = 0; i < 64 * n; i++) {
        mp_mod_add(ctx, x, x, x);
    }
    for (int i = 0; i < n; i++) {
        ctx->rr[i] = x[i];
    }
    return true;
}

void mp_mont_pow(const mp_mont* ctx, uint64_t* r, const uint64_t* a, const uint8_t* e, size_t e_len) {
    uint64_t base[MP_MAX_LIMBS];
    uint64_t acc[MP_MAX_LIMBS];
    for (int i = 0; i < ctx->n; i++) {
        base[i] = a[i];
        acc[i] = ctx->one[i];
    }
    for (size_t k = 0; k < e_len; k++) {
        for (int bit = 7; bit >= 0; bit--) {
            mp_mont_mul(ctx, acc, acc, acc);
            if ((e[k] >> bit) & 1) {
                mp_mont_mul(ctx, acc, acc, base);
            }
        }
    }
    for (int i = 0; i < ctx->n; i++) {
        r[i] = acc[i];
    }
}

void mp_mont_inv_prime(const mp_mont* ctx, uint64_t* r, const uint64_t* a) {
    uint64_t e[MP_MAX_LIMBS];
    uint64_t borrow = 2;
    for (int i = 0; i < ctx->n; i++) {
        u128 d = (u128) ctx->m[i] - borrow;
        e[i] = (uint64_t) d;
        borrow = (uint64_t) (d >> 64) & 1;
    }
    uint8_t e_bytes[MP_MAX_LIMBS * 8];
    size_t e_len = (size_t) ctx->n * 8;
    mp_to_bytes(e_bytes, e_len, e, ctx->n);
    mp_mont_pow(ctx, r, a, e_bytes, e_len);
}
