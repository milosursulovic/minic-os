// BigInt values (ECMAScript 6.1.6.2): immutable sign + magnitude cells,
// magnitude in 32-bit limbs, least significant first, no leading zero
// limbs (zero: no limbs, never negative). 32-bit limbs keep every step in
// 64-bit arithmetic - ring3 images have no libgcc for 128-bit division.
// Results past BIG_MAX_LIMBS are a RangeError.

#include "js_rt.h"

#define BIG_MAX_LIMBS (1u << 20)  // 32M bits

static js_bigint* B(jsv v) {
    return (js_bigint*) jsv_ptr(v);
}

static jsv mk_big(js_bigint* b) {
    return JSV_MK(JSV_TAG_BIG, (uintptr_t) b);
}

static int too_big(js_vm* vm) {
    return js_throw_error(vm, JS_ERR_RANGE, "Maximum BigInt size exceeded");
}

// a cell for n limbs (uninitialized magnitude), or NULL with an exception
static js_bigint* alloc_big(js_vm* vm, uint64_t n) {
    if (n > BIG_MAX_LIMBS) {
        too_big(vm);
        return 0;
    }
    js_bigint* b = (js_bigint*) js_cell_alloc(vm, JS_CELL_BIGINT, sizeof(js_bigint) + n * 4);
    if (!b) {
        js_throw_error(vm, JS_ERR_RANGE, "out of memory");
        return 0;
    }
    b->n = (uint32_t) n;
    b->neg = 0;
    return b;
}

// trims leading zero limbs; zero is never negative
static jsv finish(js_bigint* b) {
    while (b->n && !b->d[b->n - 1]) b->n--;
    if (!b->n) b->neg = 0;
    return mk_big(b);
}

static jsv from_mag(js_vm* vm, const uint32_t* d, uint32_t n, bool neg) {
    js_bigint* b = alloc_big(vm, n);
    if (!b) return JSV_UNDEF;
    for (uint32_t i = 0; i < n; i++) b->d[i] = d[i];
    b->neg = neg;
    return finish(b);
}

jsv js_big_from_u64(js_vm* vm, uint64_t v, bool neg) {
    uint32_t d[2] = {(uint32_t) v, (uint32_t) (v >> 32)};
    return from_mag(vm, d, 2, neg);
}

jsv js_big_from_i64(js_vm* vm, int64_t v) {
    return v < 0 ? js_big_from_u64(vm, (uint64_t) 0 - (uint64_t) v, true) : js_big_from_u64(vm, (uint64_t) v, false);
}

// an integral double, exactly
jsv js_big_from_double(js_vm* vm, double d) {
    union { double d; uint64_t u; } x = {d};
    bool neg = (x.u >> 63) != 0;
    int e = (int) ((x.u >> 52) & 0x7FF);
    if (e == 0) return from_mag(vm, 0, 0, false);  // zero (an integral subnormal is impossible)
    uint64_t m = (x.u & (((uint64_t) 1 << 52) - 1)) | ((uint64_t) 1 << 52);
    int shift = e - 1075;  // value = m * 2^shift
    if (shift <= 0) return js_big_from_u64(vm, m >> -shift, neg);
    uint32_t limbs = (uint32_t) (shift / 32) + 3;
    js_bigint* b = alloc_big(vm, limbs);
    if (!b) return JSV_UNDEF;
    for (uint32_t i = 0; i < limbs; i++) b->d[i] = 0;
    uint32_t w = (uint32_t) shift / 32, s = (uint32_t) shift % 32;
    unsigned __int128 v = (unsigned __int128) m << s;
    for (uint32_t i = 0; i < 3 && w + i < limbs; i++) b->d[w + i] = (uint32_t) (v >> (32 * i));
    b->neg = neg;
    return finish(b);
}

bool js_big_is_zero(jsv v) {
    return B(v)->n == 0;
}

static uint64_t bitlen(const js_bigint* b) {
    if (!b->n) return 0;
    return (uint64_t) (b->n - 1) * 32 + (32 - (uint64_t) __builtin_clz(b->d[b->n - 1]));
}

// the nearest double (ties to even)
double js_big_to_double(jsv v) {
    js_bigint* b = B(v);
    uint64_t bits = bitlen(b);
    double r;
    if (bits == 0) return 0;
    if (bits > 1024) {
        r = 1.0 / 0.0;
    } else if (bits <= 64) {
        uint64_t m = b->d[0] | (b->n > 1 ? (uint64_t) b->d[1] << 32 : 0);
        r = (double) m;
    } else {
        // the top 64 bits, with everything below folded into a sticky bit
        uint64_t lo = bits - 64, m = 0;
        for (int k = 63; k >= 0; k--) {
            uint64_t bit = lo + (uint64_t) k;
            m = (m << 1) | ((b->d[bit / 32] >> (bit % 32)) & 1);
        }
        bool sticky = false;
        for (uint64_t i = 0; i < lo / 32 && !sticky; i++) sticky = b->d[i] != 0;
        if (!sticky && lo % 32) sticky = (b->d[lo / 32] & ((1u << (lo % 32)) - 1)) != 0;
        r = (double) (m | (sticky ? 1 : 0));
        for (uint64_t e = lo; e; e--) r *= 2;  // exact until it overflows to infinity
    }
    return b->neg ? -r : r;
}

// ---- magnitudes ----

static int mag_cmp(const uint32_t* a, uint32_t an, const uint32_t* b, uint32_t bn) {
    if (an != bn) return an < bn ? -1 : 1;
    for (uint32_t i = an; i-- > 0;)
        if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    return 0;
}

int js_big_cmp(jsv x, jsv y) {
    js_bigint* a = B(x);
    js_bigint* b = B(y);
    if (a->neg != b->neg) return a->neg ? -1 : 1;
    int c = mag_cmp(a->d, a->n, b->d, b->n);
    return a->neg ? -c : c;
}

bool js_big_eq(jsv a, jsv b) {
    return js_big_cmp(a, b) == 0;
}

// -1/0/1 against a number; 2 for NaN
int js_big_cmp_num(js_vm* vm, jsv x, double d) {
    if (d != d) return 2;
    if (d - d != 0) return d > 0 ? -1 : 1;
    double f = js_floor(d);
    jsv fb = js_big_from_double(vm, f);
    if (fb == JSV_UNDEF) {
        vm->has_exc = false;
        vm->exc = JSV_UNDEF;
        return 2;
    }
    int c = js_big_cmp(x, fb);
    if (f == d) return c;
    return c <= 0 ? -1 : 1;  // x <= floor(d) < d
}

uint32_t js_big_hash(jsv v) {
    js_bigint* b = B(v);
    uint32_t h = b->neg ? 0x9E3779B9u : 0x85EBCA6Bu;
    for (uint32_t i = 0; i < b->n; i++) h = (h ^ b->d[i]) * 16777619u;
    return h;
}

// r = |a| + |b|
static jsv mag_add(js_vm* vm, js_bigint* a, js_bigint* b, bool neg) {
    if (a->n < b->n) {
        js_bigint* t = a;
        a = b;
        b = t;
    }
    js_bigint* r = alloc_big(vm, (uint64_t) a->n + 1);
    if (!r) return JSV_UNDEF;
    uint64_t c = 0;
    for (uint32_t i = 0; i < a->n; i++) {
        c += (uint64_t) a->d[i] + (i < b->n ? b->d[i] : 0);
        r->d[i] = (uint32_t) c;
        c >>= 32;
    }
    r->d[a->n] = (uint32_t) c;
    r->neg = neg;
    return finish(r);
}

// r = |a| - |b|, |a| >= |b|
static jsv mag_sub(js_vm* vm, js_bigint* a, js_bigint* b, bool neg) {
    js_bigint* r = alloc_big(vm, a->n);
    if (!r) return JSV_UNDEF;
    int64_t c = 0;
    for (uint32_t i = 0; i < a->n; i++) {
        c += (int64_t) a->d[i] - (int64_t) (i < b->n ? b->d[i] : 0);
        r->d[i] = (uint32_t) c;
        c = c < 0 ? -1 : 0;
    }
    r->neg = neg;
    return finish(r);
}

static jsv big_add(js_vm* vm, js_bigint* a, js_bigint* b, bool bneg) {
    if (a->neg == bneg) return mag_add(vm, a, b, a->neg);
    int c = mag_cmp(a->d, a->n, b->d, b->n);
    if (c >= 0) return mag_sub(vm, a, b, a->neg);
    return mag_sub(vm, b, a, bneg);
}

static jsv big_mul(js_vm* vm, js_bigint* a, js_bigint* b) {
    js_bigint* r = alloc_big(vm, (uint64_t) a->n + b->n);
    if (!r) return JSV_UNDEF;
    for (uint32_t i = 0; i < r->n; i++) r->d[i] = 0;
    for (uint32_t i = 0; i < a->n; i++) {
        uint64_t c = 0;
        for (uint32_t j = 0; j < b->n; j++) {
            c += (uint64_t) a->d[i] * b->d[j] + r->d[i + j];
            r->d[i + j] = (uint32_t) c;
            c >>= 32;
        }
        r->d[i + b->n] = (uint32_t) c;
    }
    r->neg = a->neg != b->neg;
    return finish(r);
}

// Knuth D: q = |a| / |b|, rem = |a| % |b| (either may be NULL); b nonzero
static int mag_divmod(js_vm* vm, js_bigint* a, js_bigint* b, jsv* q, jsv* rem) {
    if (mag_cmp(a->d, a->n, b->d, b->n) < 0) {
        if (q) *q = from_mag(vm, 0, 0, false);
        if (rem) *rem = from_mag(vm, a->d, a->n, false);
        return 0;
    }
    uint32_t n = b->n, m = a->n - b->n;
    js_bigint* qq = alloc_big(vm, (uint64_t) m + 1);
    if (!qq) return -1;
    if (n == 1) {
        uint64_t r = 0, dv = b->d[0];
        for (uint32_t i = a->n; i-- > 0;) {
            uint64_t cur = (r << 32) | a->d[i];
            qq->d[i] = (uint32_t) (cur / dv);
            r = cur % dv;
        }
        if (q) *q = finish(qq);
        if (rem) *rem = js_big_from_u64(vm, r, false);
        return 0;
    }
    // normalize so the divisor's top bit is set
    int s = __builtin_clz(b->d[n - 1]);
    uint32_t* vn = (uint32_t*) js_buf_alloc(vm, (uint64_t) n * 4);
    uint32_t* un = (uint32_t*) js_buf_alloc(vm, ((uint64_t) a->n + 1) * 4);
    if (!vn || !un) {
        js_buf_free(vm, vn);
        js_buf_free(vm, un);
        return js_throw_error(vm, JS_ERR_RANGE, "out of memory");
    }
    for (uint32_t i = n; i-- > 0;)
        vn[i] = (b->d[i] << s) | (s && i ? (uint32_t) ((uint64_t) b->d[i - 1] >> (32 - s)) : 0);
    un[a->n] = s ? (uint32_t) ((uint64_t) a->d[a->n - 1] >> (32 - s)) : 0;
    for (uint32_t i = a->n; i-- > 0;)
        un[i] = (a->d[i] << s) | (s && i ? (uint32_t) ((uint64_t) a->d[i - 1] >> (32 - s)) : 0);
    for (uint32_t j = m + 1; j-- > 0;) {
        uint64_t num = ((uint64_t) un[j + n] << 32) | un[j + n - 1];
        uint64_t qhat = num / vn[n - 1], rhat = num % vn[n - 1];
        while (qhat >> 32 || qhat * vn[n - 2] > ((rhat << 32) | un[j + n - 2])) {
            qhat--;
            rhat += vn[n - 1];
            if (rhat >> 32) break;
        }
        int64_t borrow = 0;
        uint64_t carry = 0;
        for (uint32_t i = 0; i < n; i++) {
            uint64_t p = qhat * vn[i] + carry;
            carry = p >> 32;
            int64_t t = (int64_t) un[i + j] - (int64_t) (uint32_t) p + borrow;
            un[i + j] = (uint32_t) t;
            borrow = t >> 32;
        }
        int64_t t = (int64_t) un[j + n] - (int64_t) carry + borrow;
        un[j + n] = (uint32_t) t;
        if (t < 0) {  // added back once
            qhat--;
            uint64_t c = 0;
            for (uint32_t i = 0; i < n; i++) {
                c += (uint64_t) un[i + j] + vn[i];
                un[i + j] = (uint32_t) c;
                c >>= 32;
            }
            un[j + n] += (uint32_t) c;
        }
        qq->d[j] = (uint32_t) qhat;
    }
    int st = 0;
    if (rem) {
        js_bigint* r = alloc_big(vm, n);
        if (!r) st = -1;
        else {
            for (uint32_t i = 0; i < n; i++)
                r->d[i] = (un[i] >> s) | (s && i + 1 <= n ? (uint32_t) ((uint64_t) un[i + 1] << (32 - s)) : 0);
            *rem = finish(r);
        }
    }
    js_buf_free(vm, vn);
    js_buf_free(vm, un);
    if (q) *q = finish(qq);
    return st;
}

// ---- two's complement for the bitwise operators ----

// value as n two's-complement limbs (sign-extended)
static void to_twos(const js_bigint* b, uint32_t* out, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) out[i] = i < b->n ? b->d[i] : 0;
    if (b->neg) {
        uint64_t c = 1;
        for (uint32_t i = 0; i < n; i++) {
            c += (uint32_t) ~out[i];
            out[i] = (uint32_t) c;
            c >>= 32;
        }
    }
}

static jsv from_twos(js_vm* vm, uint32_t* t, uint32_t n) {
    bool neg = n && (t[n - 1] >> 31);
    if (neg) {
        uint64_t c = 1;
        for (uint32_t i = 0; i < n; i++) {
            c += (uint32_t) ~t[i];
            t[i] = (uint32_t) c;
            c >>= 32;
        }
    }
    return from_mag(vm, t, n, neg);
}

static jsv big_bitwise(js_vm* vm, int op, js_bigint* a, js_bigint* b) {
    uint32_t n = (a->n > b->n ? a->n : b->n) + 1;
    uint32_t* x = (uint32_t*) js_buf_alloc(vm, (uint64_t) n * 8);
    if (!x) return js_throw_error(vm, JS_ERR_RANGE, "out of memory"), JSV_UNDEF;
    uint32_t* y = x + n;
    to_twos(a, x, n);
    to_twos(b, y, n);
    for (uint32_t i = 0; i < n; i++) x[i] = op == 0 ? x[i] & y[i] : op == 1 ? x[i] | y[i] : x[i] ^ y[i];
    jsv r = from_twos(vm, x, n);
    js_buf_free(vm, x);
    return r;
}

// a << s (s may be negative: an arithmetic right shift, rounding toward -infinity)
static jsv big_shift(js_vm* vm, js_bigint* a, int64_t s) {
    if (!a->n) return mk_big(a);
    if (s > 0) {
        if ((uint64_t) s / 32 + a->n + 1 > BIG_MAX_LIMBS) return too_big(vm), JSV_UNDEF;
        uint32_t w = (uint32_t) (s / 32), bs = (uint32_t) (s % 32);
        js_bigint* r = alloc_big(vm, (uint64_t) a->n + w + 1);
        if (!r) return JSV_UNDEF;
        for (uint32_t i = 0; i < r->n; i++) r->d[i] = 0;
        for (uint32_t i = 0; i < a->n; i++) {
            uint64_t v = (uint64_t) a->d[i] << bs;
            r->d[i + w] |= (uint32_t) v;
            r->d[i + w + 1] |= (uint32_t) (v >> 32);
        }
        r->neg = a->neg;
        return finish(r);
    }
    uint64_t rs = (uint64_t) -s;
    if (rs / 32 >= a->n) return a->neg ? js_big_from_i64(vm, -1) : from_mag(vm, 0, 0, false);
    uint32_t w = (uint32_t) (rs / 32), bs = (uint32_t) (rs % 32);
    bool lost = false;  // bits shifted out (a negative value then rounds down one more)
    for (uint32_t i = 0; i < w && !lost; i++) lost = a->d[i] != 0;
    if (!lost && bs) lost = (a->d[w] & ((1u << bs) - 1)) != 0;
    js_bigint* r = alloc_big(vm, a->n - w);
    if (!r) return JSV_UNDEF;
    for (uint32_t i = 0; i < r->n; i++) {
        uint64_t v = a->d[i + w] | (i + w + 1 < a->n ? (uint64_t) a->d[i + w + 1] << 32 : 0);
        r->d[i] = (uint32_t) (v >> bs);
    }
    r->neg = a->neg;
    jsv rv = finish(r);
    if (a->neg && lost && rv != JSV_UNDEF) {
        jsv one = js_big_from_u64(vm, 1, false);
        if (one == JSV_UNDEF) return one;
        rv = big_add(vm, B(rv), B(one), true);  // one more toward -infinity
    }
    return rv;
}

// ---- the operators ----

// shift count: a small bigint as int64 (saturating)
static int64_t small(js_bigint* b) {
    if (b->n > 2) return b->neg ? INT64_MIN / 2 : INT64_MAX / 2;
    uint64_t m = b->d[0] | (b->n > 1 ? (uint64_t) b->d[1] << 32 : 0);
    if (m > (uint64_t) INT64_MAX / 2) m = (uint64_t) INT64_MAX / 2;
    return b->neg ? -(int64_t) m : (int64_t) m;
}

int js_big_binop(js_vm* vm, int op, jsv x, jsv y, jsv* out) {
    js_bigint* a = B(x);
    js_bigint* b = B(y);
    jsv r = JSV_UNDEF;
    switch (op) {
    case JS_BIG_ADD: r = big_add(vm, a, b, b->neg); break;
    case JS_BIG_SUB: r = big_add(vm, a, b, b->n ? !b->neg : false); break;
    case JS_BIG_MUL: r = big_mul(vm, a, b); break;
    case JS_BIG_DIV: case JS_BIG_MOD: {
        if (!b->n) return js_throw_error(vm, JS_ERR_RANGE, "Division by zero");
        jsv q = JSV_UNDEF, m = JSV_UNDEF;
        if (mag_divmod(vm, a, b, op == JS_BIG_DIV ? &q : 0, op == JS_BIG_MOD ? &m : 0) < 0) return -1;
        r = op == JS_BIG_DIV ? q : m;
        if (r == JSV_UNDEF) return -1;
        bool neg = op == JS_BIG_DIV ? a->neg != b->neg : a->neg;  // truncating division, remainder takes the dividend's sign
        if (neg && B(r)->n) B(r)->neg = 1;
        break;
    }
    case JS_BIG_EXP: {
        if (b->neg) return js_throw_error(vm, JS_ERR_RANGE, "Exponent must be non-negative");
        if (!b->n) return *out = js_big_from_u64(vm, 1, false), *out == JSV_UNDEF ? -1 : 0;
        if (a->n == 0 || (a->n == 1 && a->d[0] == 1)) {
            // 0 and +-1: the sign follows the exponent's parity
            r = from_mag(vm, a->d, a->n, a->neg && (b->d[0] & 1));
            break;
        }
        if (b->n > 1 || bitlen(a) * b->d[0] > (uint64_t) BIG_MAX_LIMBS * 32) return too_big(vm);
        uint32_t e = b->d[0];
        jsv base = x, acc = js_big_from_u64(vm, 1, false);
        for (;;) {
            if (acc == JSV_UNDEF || base == JSV_UNDEF) return -1;
            if (e & 1) acc = big_mul(vm, B(acc), B(base));
            e >>= 1;
            if (!e) break;
            base = big_mul(vm, B(base), B(base));
        }
        r = acc;
        break;
    }
    case JS_BIG_SHL: case JS_BIG_SAR: {
        int64_t s = small(b);
        r = big_shift(vm, a, op == JS_BIG_SHL ? s : -s);
        break;
    }
    case JS_BIG_SHR: return js_throw_error(vm, JS_ERR_TYPE, "BigInts have no unsigned right shift, use >> instead");
    case JS_BIG_AND: r = big_bitwise(vm, 0, a, b); break;
    case JS_BIG_OR: r = big_bitwise(vm, 1, a, b); break;
    case JS_BIG_XOR: r = big_bitwise(vm, 2, a, b); break;
    }
    if (r == JSV_UNDEF) return -1;
    *out = r;
    return 0;
}

// -x, ~x, x+1, x-1
int js_big_unop(js_vm* vm, int op, jsv x, jsv* out) {
    js_bigint* a = B(x);
    jsv r;
    if (op == JS_BIG_NEG) {
        r = from_mag(vm, a->d, a->n, !a->neg);
    } else {
        jsv one = js_big_from_u64(vm, 1, false);
        if (one == JSV_UNDEF) return -1;
        if (op == JS_BIG_INC) r = big_add(vm, a, B(one), false);
        else if (op == JS_BIG_DEC) r = big_add(vm, a, B(one), true);
        else r = big_add(vm, a, B(one), false), r = r == JSV_UNDEF ? r : from_mag(vm, B(r)->d, B(r)->n, !B(r)->neg);  // ~x = -(x + 1)
    }
    if (r == JSV_UNDEF) return -1;
    *out = r;
    return 0;
}

// BigInt.asIntN / asUintN
int js_big_as_n(js_vm* vm, uint64_t bits, jsv x, bool is_signed, jsv* out) {
    js_bigint* a = B(x);
    if (bits == 0) {
        *out = from_mag(vm, 0, 0, false);
        return *out == JSV_UNDEF ? -1 : 0;
    }
    if (!a->neg && bitlen(a) < bits + (is_signed ? 0 : 1)) {  // already in range
        *out = x;
        return 0;
    }
    if (bits > (uint64_t) BIG_MAX_LIMBS * 32) {
        if (!a->neg) {
            *out = x;
            return 0;
        }
        return too_big(vm);
    }
    uint32_t n = (uint32_t) ((bits + 31) / 32) + 1;
    uint32_t* t = (uint32_t*) js_buf_alloc(vm, (uint64_t) n * 4);
    if (!t) return js_throw_error(vm, JS_ERR_RANGE, "out of memory");
    to_twos(a, t, n);
    // keep `bits` bits, then sign- or zero-extend
    uint32_t top = (uint32_t) ((bits - 1) / 32), tb = (uint32_t) ((bits - 1) % 32);
    bool sign = is_signed && ((t[top] >> tb) & 1);
    uint32_t mask = tb == 31 ? 0xFFFFFFFFu : (1u << (tb + 1)) - 1;
    t[top] = sign ? t[top] | ~mask : t[top] & mask;
    for (uint32_t i = top + 1; i < n; i++) t[i] = sign ? 0xFFFFFFFFu : 0;
    *out = from_twos(vm, t, n);
    js_buf_free(vm, t);
    return *out == JSV_UNDEF ? -1 : 0;
}

// the low 64 bits in two's complement (BigInt64Array / BigUint64Array)
uint64_t js_big_to_u64(jsv x) {
    js_bigint* a = B(x);
    uint64_t m = (a->n ? a->d[0] : 0) | (a->n > 1 ? (uint64_t) a->d[1] << 32 : 0);
    return a->neg ? (uint64_t) 0 - m : m;
}

// ---- text ----

static int digit(uint16_t c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'z') return c - 'a' + 10;
    if (c >= 'A' && c <= 'Z') return c - 'A' + 10;
    return 99;
}

// digits in radix (underscores skipped when allowed) -> magnitude; false: invalid
static bool parse_digits(js_vm* vm, const uint16_t* u, uint32_t len, int radix, bool neg, bool seps, jsv* out) {
    uint64_t limbs = (uint64_t) len * 6 / 32 + 2;  // log2(36) < 6
    js_bigint* b = alloc_big(vm, limbs);
    if (!b) return false;
    for (uint32_t i = 0; i < b->n; i++) b->d[i] = 0;
    uint32_t used = 0;
    bool any = false;
    for (uint32_t i = 0; i < len; i++) {
        if (seps && u[i] == '_') continue;
        int dv = digit(u[i]);
        if (dv >= radix) return false;
        any = true;
        uint64_t c = (uint64_t) dv;
        for (uint32_t k = 0; k < used; k++) {
            c += (uint64_t) b->d[k] * (uint32_t) radix;
            b->d[k] = (uint32_t) c;
            c >>= 32;
        }
        if (c) b->d[used++] = (uint32_t) c;
    }
    if (!any) return false;
    b->n = used;
    b->neg = neg;
    *out = finish(b);
    return true;
}

// a literal's text (prefix, separators, the trailing n)
jsv js_big_literal(js_vm* vm, const uint8_t* s, uint32_t len) {
    uint16_t buf[64] = {0};
    uint16_t* u = len <= 64 ? buf : (uint16_t*) js_buf_alloc(vm, (uint64_t) len * 2);
    if (!u) return JSV_UNDEF;
    for (uint32_t i = 0; i < len; i++) u[i] = s[i];
    if (len && u[len - 1] == 'n') len--;
    int radix = 10;
    uint32_t start = 0;
    if (len > 2 && u[0] == '0' && (u[1] | 0x20) != 'n') {
        uint16_t p = u[1] | 0x20;
        radix = p == 'x' ? 16 : p == 'o' ? 8 : p == 'b' ? 2 : 10;
        if (radix != 10) start = 2;
    }
    jsv r = JSV_UNDEF;
    if (!parse_digits(vm, u + start, len - start, radix, false, true, &r)) r = JSV_UNDEF;
    if (u != buf) js_buf_free(vm, u);
    return r;
}

static bool is_ws(uint16_t c) {
    return c == 9 || c == 10 || c == 11 || c == 12 || c == 13 || c == 32 || c == 0xA0 || c == 0x1680 ||
           (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 || c == 0x202F || c == 0x205F ||
           c == 0x3000 || c == 0xFEFF;
}

// StringToBigInt: 1 parsed, 0 not a BigInt (an exception only for out of memory: -1)
int js_big_from_string(js_vm* vm, jsv str, jsv* out) {
    js_string* s = (js_string*) jsv_ptr(str);
    uint32_t a = 0, b = s->len;
    while (a < b && is_ws(s->u[a])) a++;
    while (b > a && is_ws(s->u[b - 1])) b--;
    if (a == b) {
        *out = from_mag(vm, 0, 0, false);
        return *out == JSV_UNDEF ? -1 : 1;
    }
    const uint16_t* u = s->u + a;
    uint32_t len = b - a;
    int radix = 10;
    bool neg = false;
    if (len > 2 && u[0] == '0' && ((u[1] | 0x20) == 'x' || (u[1] | 0x20) == 'o' || (u[1] | 0x20) == 'b')) {
        uint16_t p = u[1] | 0x20;
        radix = p == 'x' ? 16 : p == 'o' ? 8 : 2;
        u += 2;
        len -= 2;
    } else if (u[0] == '+' || u[0] == '-') {
        neg = u[0] == '-';
        u++;
        len--;
    }
    if (!len) return 0;
    if (!parse_digits(vm, u, len, radix, neg, false, out)) {
        if (vm->has_exc) return -1;
        return 0;
    }
    return 1;
}

jsv js_big_to_string(js_vm* vm, jsv x, int radix) {
    js_bigint* a = B(x);
    if (!a->n) return js_str_from_ascii(vm, "0");
    // repeated division by radix^k, k digits per chunk
    uint32_t chunk = radix, k = 1;
    while ((uint64_t) chunk * (uint32_t) radix <= 0xFFFFFFFFu) {
        chunk *= (uint32_t) radix;
        k++;
    }
    uint64_t maxd = bitlen(a) + 2;  // at most one digit per bit (radix 2)
    uint32_t* t = (uint32_t*) js_buf_alloc(vm, (uint64_t) a->n * 4);
    char* out = (char*) js_buf_alloc(vm, maxd + 2);
    if (!t || !out) {
        js_buf_free(vm, t);
        js_buf_free(vm, out);
        js_throw_error(vm, JS_ERR_RANGE, "out of memory");
        return JSV_UNDEF;
    }
    for (uint32_t i = 0; i < a->n; i++) t[i] = a->d[i];
    uint32_t n = a->n;
    uint64_t pos = maxd + 1;
    out[pos] = 0;
    while (n) {
        uint64_t r = 0;
        for (uint32_t i = n; i-- > 0;) {
            uint64_t cur = (r << 32) | t[i];
            t[i] = (uint32_t) (cur / chunk);
            r = cur % chunk;
        }
        while (n && !t[n - 1]) n--;
        for (uint32_t j = 0; j < k && (n || r); j++) {
            out[--pos] = "0123456789abcdefghijklmnopqrstuvwxyz"[r % (uint32_t) radix];
            r /= (uint32_t) radix;
        }
    }
    if (a->neg) out[--pos] = '-';
    jsv s = js_str_from_ascii(vm, out + pos);
    js_buf_free(vm, t);
    js_buf_free(vm, out);
    return s;
}
