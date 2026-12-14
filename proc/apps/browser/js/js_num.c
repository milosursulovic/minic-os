// Numbers <-> text, exactly: the shortest round-trip digits of a double
// (Burger & Dybvig's free-format algorithm over a small bignum), correctly
// rounded decimal -> double (the fast exact path, else bignum division),
// the exact decimal expansion for toFixed / toExponential / toPrecision,
// and other radixes.

#include "js_rt.h"

// ---- bignum: little-endian 32-bit words ----
#define BN_WORDS 200
typedef struct {
    uint32_t n;
    uint32_t w[BN_WORDS];
} bn;

static void bn_set(bn* a, uint64_t v) {
    a->n = 0;
    while (v) {
        a->w[a->n++] = (uint32_t) v;
        v >>= 32;
    }
}

static void bn_mul_small(bn* a, uint32_t m) {
    uint64_t carry = 0;
    for (uint32_t i = 0; i < a->n; i++) {
        uint64_t t = (uint64_t) a->w[i] * m + carry;
        a->w[i] = (uint32_t) t;
        carry = t >> 32;
    }
    if (carry && a->n < BN_WORDS) a->w[a->n++] = (uint32_t) carry;
}

static void bn_add_small(bn* a, uint32_t v) {
    uint64_t carry = v;
    for (uint32_t i = 0; i < a->n && carry; i++) {
        uint64_t t = (uint64_t) a->w[i] + carry;
        a->w[i] = (uint32_t) t;
        carry = t >> 32;
    }
    if (carry && a->n < BN_WORDS) a->w[a->n++] = (uint32_t) carry;
}

static void bn_shl(bn* a, uint32_t s) {
    if (a->n == 0) return;
    uint32_t words = s / 32, bits = s % 32;
    if (a->n + words + 1 > BN_WORDS) return;
    if (bits) {
        uint32_t carry = 0;
        for (uint32_t i = 0; i < a->n; i++) {
            uint32_t t = a->w[i];
            a->w[i] = (t << bits) | carry;
            carry = t >> (32 - bits);
        }
        if (carry) a->w[a->n++] = carry;
    }
    if (words) {
        for (uint32_t i = a->n; i-- > 0;) a->w[i + words] = a->w[i];
        for (uint32_t i = 0; i < words; i++) a->w[i] = 0;
        a->n += words;
    }
}

static void bn_pow10(bn* a, uint32_t e) {
    while (e >= 9) {
        bn_mul_small(a, 1000000000u);
        e -= 9;
    }
    static const uint32_t p[9] = {1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000};
    if (e) bn_mul_small(a, p[e]);
}

static void bn_pow5(bn* a, uint32_t e) {
    while (e >= 13) {
        bn_mul_small(a, 1220703125u);  // 5^13
        e -= 13;
    }
    uint32_t m = 1;
    while (e--) m *= 5;
    if (m > 1) bn_mul_small(a, m);
}

static int bn_cmp(const bn* a, const bn* b) {
    if (a->n != b->n) return a->n < b->n ? -1 : 1;
    for (uint32_t i = a->n; i-- > 0;)
        if (a->w[i] != b->w[i]) return a->w[i] < b->w[i] ? -1 : 1;
    return 0;
}

static void bn_add(bn* r, const bn* a, const bn* b) {  // r may alias a
    uint32_t n = a->n > b->n ? a->n : b->n;
    uint64_t carry = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t t = carry + (i < a->n ? a->w[i] : 0) + (i < b->n ? b->w[i] : 0);
        r->w[i] = (uint32_t) t;
        carry = t >> 32;
    }
    r->n = n;
    if (carry && n < BN_WORDS) r->w[r->n++] = (uint32_t) carry;
}

static void bn_sub(bn* a, const bn* b) {  // a -= b, a >= b
    int64_t borrow = 0;
    for (uint32_t i = 0; i < a->n; i++) {
        int64_t t = (int64_t) a->w[i] - (i < b->n ? b->w[i] : 0) - borrow;
        borrow = t < 0;
        a->w[i] = (uint32_t) (t + (borrow << 32));
    }
    while (a->n && a->w[a->n - 1] == 0) a->n--;
}

static uint32_t bn_bits(const bn* a) {
    if (a->n == 0) return 0;
    return (a->n - 1) * 32 + (32 - (uint32_t) __builtin_clz(a->w[a->n - 1]));
}

// q = a / b (q < 2^32 assumed small), a %= b.
static uint32_t bn_divmod_small_q(bn* a, const bn* b) {
    uint32_t q = 0;
    // estimate with the top bits, then correct
    while (bn_cmp(a, b) >= 0) {
        uint32_t ab = bn_bits(a), bb = bn_bits(b);
        if (ab > bb + 1) {
            bn t = *b;
            bn_shl(&t, ab - bb - 1);
            bn_sub(a, &t);
            q += 1u << (ab - bb - 1);
        } else {
            bn_sub(a, b);
            q++;
        }
    }
    return q;
}

static uint32_t bn_div_small(bn* a, uint32_t d) {  // a /= d, returns remainder
    uint64_t r = 0;
    for (uint32_t i = a->n; i-- > 0;) {
        uint64_t t = (r << 32) | a->w[i];
        a->w[i] = (uint32_t) (t / d);
        r = t % d;
    }
    while (a->n && a->w[a->n - 1] == 0) a->n--;
    return (uint32_t) r;
}

// ---- double parts ----
static uint64_t dbits(double d) {
    union { double d; uint64_t u; } x = {d};
    return x.u;
}
static double from_bits(uint64_t u) {
    union { uint64_t u; double d; } x = {u};
    return x.d;
}

// Rounds q * 2^e2 (q != 0, sticky: bits below q were nonzero) to the
// nearest double, ties to even.
static double make_double(uint64_t q, int e2, bool sticky) {
    if (q == 0) return 0.0;
    int lz = __builtin_clzll(q);
    q <<= lz;
    e2 -= lz;  // value = q * 2^e2, q has its top bit set (bit 63)
    // the double's exponent: value in [2^(e2+63), 2^(e2+64))
    int exp = e2 + 63;  // unbiased exponent of the leading bit
    int shift = 11;     // bits to drop to keep 53
    if (exp < -1022) shift += -1022 - exp;  // subnormal
    if (shift > 64) return 0.0;
    uint64_t keep = shift == 64 ? 0 : q >> shift;
    uint64_t rest = shift == 64 ? q : q & ((1ull << shift) - 1);
    uint64_t half = 1ull << (shift - 1);
    if (rest > half || (rest == half && (sticky || (keep & 1)))) keep++;
    else if (rest == half && !sticky && !(keep & 1)) {}
    // keep is the mantissa with the implicit bit (normal) or the subnormal fraction
    if (exp < -1022) {
        // subnormal: keep counts units of 2^-1074; may round up into normal
        return from_bits(keep);  // keep == 2^52 gives the smallest normal's bits
    }
    if (keep == (1ull << 53)) {
        keep >>= 1;
        exp++;
    }
    if (exp > 1023) return from_bits(0x7FF0000000000000ull);
    return from_bits(((uint64_t) (exp + 1023) << 52) | (keep & ((1ull << 52) - 1)));
}

// digits (ASCII '0'-'9', no leading zeros needed) * 10^exp10.
double js_parse_decimal(const char* digits, uint32_t nd, int32_t exp10) {
    while (nd && digits[0] == '0') digits++, nd--;
    while (nd && digits[nd - 1] == '0') nd--, exp10++;
    if (nd == 0) return 0.0;
    if ((int64_t) nd + exp10 > 310) return from_bits(0x7FF0000000000000ull);
    if ((int64_t) nd + exp10 < -330) return 0.0;
    // fast path: exactly representable digits and power of ten
    if (nd <= 15) {
        uint64_t m = 0;
        for (uint32_t i = 0; i < nd; i++) m = m * 10 + (uint64_t) (digits[i] - '0');
        static const double p10[23] = {1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11,
                                       1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22};
        if (exp10 >= 0 && exp10 <= 22) return (double) m * p10[exp10];
        if (exp10 < 0 && exp10 >= -22) return (double) m / p10[-exp10];
    }
    bool sticky = false;
    if (nd > 780) {
        for (uint32_t i = 780; i < nd; i++)
            if (digits[i] != '0') sticky = true;
        exp10 += (int32_t) (nd - 780);
        nd = 780;
    }
    bn a, b;
    a.n = 0;
    for (uint32_t i = 0; i < nd; i++) {
        bn_mul_small(&a, 10);
        bn_add_small(&a, (uint32_t) (digits[i] - '0'));
    }
    if (sticky) {  // a digit past the cut: below any representable halfway point
        bn_mul_small(&a, 10);
        bn_add_small(&a, 1);
        exp10--;
    }
    if (exp10 >= 0) {
        bn_pow10(&a, (uint32_t) exp10);
        uint32_t bits = bn_bits(&a);
        int drop = (int) bits - 64;
        if (drop <= 0) {
            uint64_t q = a.n > 1 ? ((uint64_t) a.w[1] << 32) | a.w[0] : a.w[0];
            return make_double(q, 0, false);
        }
        // top 64 bits + sticky
        bool st = false;
        uint64_t q = 0;
        for (int i = 63; i >= 0; i--) {
            uint32_t bit = (uint32_t) (drop + i);
            q |= (uint64_t) ((a.w[bit / 32] >> (bit % 32)) & 1) << i;
        }
        for (int i = 0; i < drop; i++)
            if ((a.w[i / 32] >> (i % 32)) & 1) {
                st = true;
                break;
            }
        return make_double(q, drop, st);
    }
    // a / 10^-exp10: scale a by 2^s so the quotient lands in [2^62, 2^64)
    bn_set(&b, 1);
    bn_pow10(&b, (uint32_t) -exp10);
    int s = (int) bn_bits(&b) - (int) bn_bits(&a) + 63;
    if (s > 0) bn_shl(&a, (uint32_t) s);
    else if (s < 0) bn_shl(&b, (uint32_t) -s);
    uint64_t q = 0;
    for (int i = 63; i >= 0; i--) {
        bn t = b;
        bn_shl(&t, (uint32_t) i);
        if (bn_cmp(&a, &t) >= 0) {
            bn_sub(&a, &t);
            q |= 1ull << i;
        }
    }
    return make_double(q, -s, a.n != 0);
}

// ---- shortest digits (Burger & Dybvig free-format) ----
// Writes the digits of finite d > 0, returns their count and sets *point
// so that value = 0.digits * 10^point.
static uint32_t shortest(double d, char* out, int* point) {
    uint64_t u = dbits(d);
    int be = (int) ((u >> 52) & 0x7FF);
    uint64_t f = u & ((1ull << 52) - 1);
    int e;
    if (be == 0) {
        e = -1074;
    } else {
        f |= 1ull << 52;
        e = be - 1075;
    }
    bool even = (f & 1) == 0;
    bn r, s, mp, mm, t;
    bool unequal = f == (1ull << 52) && be > 1;
    if (e >= 0) {
        bn_set(&r, f);
        bn_shl(&r, (uint32_t) e + (unequal ? 2 : 1));
        bn_set(&s, unequal ? 4 : 2);
        bn_set(&mp, 1);
        bn_shl(&mp, (uint32_t) e + (unequal ? 1 : 0));
        bn_set(&mm, 1);
        bn_shl(&mm, (uint32_t) e);
    } else {
        bn_set(&r, f);
        bn_shl(&r, unequal ? 2 : 1);
        bn_set(&s, 1);
        bn_shl(&s, (uint32_t) (-e) + (unequal ? 2 : 1));
        bn_set(&mp, unequal ? 2 : 1);
        bn_set(&mm, 1);
    }
    // k = ceil(log10(d)) estimate
    int k = 0;
    {
        int bits = (be == 0 ? -1074 + 63 - __builtin_clzll(f) : be - 1023);
        double est = (bits + 1) * 0.30102999566398114 - 1e-10;
        k = (int) est;
        if (est > 0 && est != (double) k) k++;
        if (est < 0) k = (int) est;  // trunc toward zero = ceil for negatives
    }
    if (k >= 0) {
        bn_pow10(&s, (uint32_t) k);
    } else {
        bn_pow10(&r, (uint32_t) -k);
        bn_pow10(&mp, (uint32_t) -k);
        bn_pow10(&mm, (uint32_t) -k);
    }
    // fixup: make sure r + m+ (>|>=) s means k is one too small
    for (;;) {
        bn_add(&t, &r, &mp);
        int c = bn_cmp(&t, &s);
        if (even ? c >= 0 : c > 0) {
            k++;
            bn_mul_small(&s, 10);
            continue;
        }
        break;
    }
    // and not too big
    for (;;) {
        bn_add(&t, &r, &mp);
        bn tt = t;
        bn_mul_small(&tt, 10);
        int c = bn_cmp(&tt, &s);
        if (even ? c >= 0 : c > 0) break;
        k--;
        bn_mul_small(&r, 10);
        bn_mul_small(&mp, 10);
        bn_mul_small(&mm, 10);
    }
    uint32_t n = 0;
    for (;;) {
        bn_mul_small(&r, 10);
        bn_mul_small(&mp, 10);
        bn_mul_small(&mm, 10);
        uint32_t dig = bn_divmod_small_q(&r, &s);
        int c1 = bn_cmp(&r, &mm);
        bool tc1 = even ? c1 <= 0 : c1 < 0;
        bn_add(&t, &r, &mp);
        int c2 = bn_cmp(&t, &s);
        bool tc2 = even ? c2 >= 0 : c2 > 0;
        if (!tc1 && !tc2) {
            out[n++] = (char) ('0' + dig);
            if (n > 30) break;
            continue;
        }
        if (tc1 && tc2) {
            bn rr = r;
            bn_shl(&rr, 1);
            int c3 = bn_cmp(&rr, &s);
            if (c3 > 0 || (c3 == 0 && (dig & 1))) dig++;
        } else if (tc2) {
            dig++;
        }
        out[n++] = (char) ('0' + dig);
        break;
    }
    *point = k;
    return n;
}

static uint32_t put_int(char* out, int v) {
    char t[12];
    uint32_t n = 0, k = 0;
    if (v < 0) {
        out[n++] = '-';
        v = -v;
    }
    do {
        t[k++] = (char) ('0' + v % 10);
        v /= 10;
    } while (v);
    while (k) out[n++] = t[--k];
    return n;
}

uint32_t js_dtoa(double d, char* out) {
    if (d != d) {
        for (int i = 0; i < 3; i++) out[i] = "NaN"[i];
        return 3;
    }
    uint32_t n = 0;
    if (d == 0) {
        out[0] = '0';
        return 1;
    }
    if (d < 0) {
        out[n++] = '-';
        d = -d;
    }
    if (d == from_bits(0x7FF0000000000000ull)) {
        for (int i = 0; i < 8; i++) out[n + i] = "Infinity"[i];
        return n + 8;
    }
    char dg[40];
    int pt;
    uint32_t k = shortest(d, dg, &pt);  // value = 0.dg * 10^pt; ECMAScript n = pt
    int nn = pt;
    if ((int) k <= nn && nn <= 21) {
        for (uint32_t i = 0; i < k; i++) out[n++] = dg[i];
        for (int i = (int) k; i < nn; i++) out[n++] = '0';
    } else if (0 < nn && nn <= 21) {
        for (int i = 0; i < nn; i++) out[n++] = dg[i];
        out[n++] = '.';
        for (uint32_t i = (uint32_t) nn; i < k; i++) out[n++] = dg[i];
    } else if (-6 < nn && nn <= 0) {
        out[n++] = '0';
        out[n++] = '.';
        for (int i = 0; i < -nn; i++) out[n++] = '0';
        for (uint32_t i = 0; i < k; i++) out[n++] = dg[i];
    } else {
        out[n++] = dg[0];
        if (k > 1) {
            out[n++] = '.';
            for (uint32_t i = 1; i < k; i++) out[n++] = dg[i];
        }
        out[n++] = 'e';
        out[n++] = nn - 1 >= 0 ? '+' : '-';
        n += put_int(out + n, nn - 1 >= 0 ? nn - 1 : 1 - nn);
    }
    return n;
}

// ---- exact decimal expansion (toFixed, toExponential, toPrecision) ----
// All digits of finite d > 0: value = 0.digits * 10^point. Up to ~770.
static uint32_t exact_digits(double d, char* out, int* point) {
    uint64_t u = dbits(d);
    int be = (int) ((u >> 52) & 0x7FF);
    uint64_t f = u & ((1ull << 52) - 1);
    int e;
    if (be == 0) e = -1074;
    else {
        f |= 1ull << 52;
        e = be - 1075;
    }
    bn a;
    bn_set(&a, f);
    int dexp = 0;  // value = a * 10^dexp
    if (e >= 0) bn_shl(&a, (uint32_t) e);
    else {
        bn_pow5(&a, (uint32_t) -e);
        dexp = e;
    }
    // a -> decimal
    char tmp[1200];
    uint32_t n = 0;
    while (a.n) {
        uint32_t r = bn_div_small(&a, 1000000000u);
        for (int i = 0; i < 9; i++) {
            tmp[n++] = (char) ('0' + r % 10);
            r /= 10;
        }
    }
    while (n > 1 && tmp[n - 1] == '0') n--;
    for (uint32_t i = 0; i < n; i++) out[i] = tmp[n - 1 - i];
    *point = (int) n + dexp;
    // drop trailing zeros
    while (n > 1 && out[n - 1] == '0') n--;
    return n;
}

// Rounds digits[0..n) to keep `keep` digits, half up; may carry into a
// new leading digit (then *point grows). Returns the digit count (== keep,
// zero padded).
static uint32_t round_half_up(char* dg, uint32_t n, int keep, int* point) {
    if (keep < 0) {
        dg[0] = '0';
        return 0;
    }
    if ((uint32_t) keep >= n) {
        for (uint32_t i = n; i < (uint32_t) keep; i++) dg[i] = '0';
        return (uint32_t) keep;
    }
    bool up = dg[keep] >= '5';
    if (up) {
        int i = keep - 1;
        while (i >= 0 && dg[i] == '9') dg[i--] = '0';
        if (i < 0) {
            for (int j = keep; j > 0; j--) dg[j] = dg[j - 1];
            dg[0] = '1';
            (*point)++;
        } else {
            dg[i]++;
        }
    }
    return (uint32_t) keep;
}

uint32_t js_fmt_fixed(double x, int f, char* out) {
    // x finite, |x| < 1e21, 0 <= f <= 100
    uint32_t n = 0;
    if (x < 0) {
        out[n++] = '-';
        x = -x;
    }
    char dg[1300];
    int pt = 1;
    uint32_t nd = 0;
    if (x == 0) {
        dg[0] = '0';
        nd = 1;
        pt = 1;
    } else {
        nd = exact_digits(x, dg, &pt);
    }
    // keep digits up to f places after the point: pt + f digits
    int keep = pt + f;
    if (keep < 0) {
        nd = 0;
        pt = 0;
    } else if (keep == 0) {
        // 0.000ddd: rounds to 10^-f or 0
        bool up = x != 0 && dg[0] >= '5';
        nd = 1;
        dg[0] = up ? '1' : '0';
        pt = up ? 1 - f : 1 - f;
        if (!up) {
            nd = 0;
            pt = 0;
        }
    } else {
        nd = round_half_up(dg, nd, keep, &pt);
    }
    // print integer part and f decimals from 0.dg * 10^pt
    if (pt <= 0) out[n++] = '0';
    for (int i = 0; i < pt; i++) out[n++] = i < (int) nd ? dg[i] : '0';
    if (f > 0) {
        out[n++] = '.';
        for (int i = 0; i < f; i++) {
            int idx = pt + i;
            out[n++] = idx >= 0 && idx < (int) nd ? dg[idx] : '0';
        }
    }
    // a result of all zeros keeps the sign only if x was negative and nonzero ("-0.00")
    return n;
}

uint32_t js_fmt_exp(double x, int f, char* out) {
    uint32_t n = 0;
    if (x < 0) {
        out[n++] = '-';
        x = -x;
    }
    char dg[1300];
    int pt = 1;
    uint32_t nd;
    if (x == 0) {
        dg[0] = '0';
        nd = 1;
        if (f < 0) f = 0;
        for (int i = 1; i <= f; i++) dg[i] = '0';
        nd = (uint32_t) f + 1;
        pt = 1;
    } else if (f < 0) {
        nd = shortest(x, dg, &pt);
    } else {
        nd = exact_digits(x, dg, &pt);
        nd = round_half_up(dg, nd, f + 1, &pt);
    }
    out[n++] = dg[0];
    if (nd > 1) {
        out[n++] = '.';
        for (uint32_t i = 1; i < nd; i++) out[n++] = dg[i];
    }
    out[n++] = 'e';
    int e = pt - 1;
    out[n++] = e >= 0 ? '+' : '-';
    n += put_int(out + n, e >= 0 ? e : -e);
    return n;
}

uint32_t js_fmt_precision(double x, int p, char* out) {
    uint32_t n = 0;
    if (x < 0) {
        out[n++] = '-';
        x = -x;
    }
    char dg[1300] = {0};
    int pt = 1;
    uint32_t nd;
    if (x == 0) {
        for (int i = 0; i < p; i++) dg[i] = '0';
        nd = (uint32_t) p;
        pt = 1;
    } else {
        nd = exact_digits(x, dg, &pt);
        nd = round_half_up(dg, nd, p, &pt);
    }
    int e = pt - 1;
    if (e < -6 || e >= p) {
        out[n++] = dg[0];
        if (p > 1) {
            out[n++] = '.';
            for (int i = 1; i < p; i++) out[n++] = dg[i];
        }
        out[n++] = 'e';
        out[n++] = e >= 0 ? '+' : '-';
        n += put_int(out + n, e >= 0 ? e : -e);
        return n;
    }
    if (e == p - 1) {
        for (int i = 0; i < p; i++) out[n++] = dg[i];
        return n;
    }
    if (e >= 0) {
        for (int i = 0; i <= e; i++) out[n++] = dg[i];
        out[n++] = '.';
        for (int i = e + 1; i < p; i++) out[n++] = dg[i];
        return n;
    }
    out[n++] = '0';
    out[n++] = '.';
    for (int i = 0; i < -(e + 1); i++) out[n++] = '0';
    for (int i = 0; i < p; i++) out[n++] = dg[i];
    return n;
}

jsv js_num_to_str(js_vm* vm, double d) {
    char b[64];
    uint32_t n = js_dtoa(d, b);
    return js_str_from_utf8(vm, b, n);
}

// Other radixes: the integer part exactly, the fraction until it is the
// shortest that reads back (within half the distance to the next double).
jsv js_num_to_str_radix(js_vm* vm, double d, int radix) {
    if (radix == 10 || d != d || d == from_bits(0x7FF0000000000000ull) || d == -from_bits(0x7FF0000000000000ull))
        return js_num_to_str(vm, d);
    char buf[2200];
    uint32_t n = 1100, m = 1100;  // integer digits grow left from n, fraction right from m
    bool neg = d < 0;
    if (neg) d = -d;
    double ip = (double) (int64_t) 0;
    // integer part
    if (d >= 9007199254740992.0) {
        // exact big integer: f * 2^e
        uint64_t u = dbits(d);
        uint64_t f = (u & ((1ull << 52) - 1)) | (1ull << 52);
        int e = (int) ((u >> 52) & 0x7FF) - 1075;
        bn a;
        bn_set(&a, f);
        bn_shl(&a, (uint32_t) e);
        while (a.n) buf[--n] = "0123456789abcdefghijklmnopqrstuvwxyz"[bn_div_small(&a, (uint32_t) radix)];
        ip = d;
    } else {
        uint64_t iv = (uint64_t) d;
        ip = (double) iv;
        do {
            buf[--n] = "0123456789abcdefghijklmnopqrstuvwxyz"[iv % (uint64_t) radix];
            iv /= (uint64_t) radix;
        } while (iv);
    }
    double frac = d - ip;
    if (frac > 0) {
        // delta: half the distance to the next double (at least the smallest subnormal)
        double next = from_bits(dbits(d) + 1);
        double delta = 0.5 * (next - d);
        double tiny = from_bits(1);
        if (delta < tiny) delta = tiny;
        if (frac >= delta) {
            buf[m++] = '.';
            uint32_t start = m;
            do {
                frac *= radix;
                delta *= radix;
                int digit = (int) frac;
                buf[m++] = "0123456789abcdefghijklmnopqrstuvwxyz"[digit];
                frac -= digit;
                if (frac > 0.5 || (frac == 0.5 && (digit & 1))) {
                    if (frac + delta > 1) {
                        // round up, propagating carries
                        for (;;) {
                            m--;
                            if (m == start - 1) {
                                ip += 1;  // carry into the integer part (rare): recompute it
                                break;
                            }
                            char c = buf[m];
                            int v = c <= '9' ? c - '0' : c - 'a' + 10;
                            if (v + 1 < radix) {
                                buf[m++] = "0123456789abcdefghijklmnopqrstuvwxyz"[v + 1];
                                break;
                            }
                        }
                        break;
                    }
                }
            } while (frac >= delta && m < 2190);
            if (m == start) m--;  // nothing after the point
        }
    }
    if (neg) buf[--n] = '-';
    return js_str_from_utf8(vm, buf + n, m - n);
}

// ---- text -> number ----
static bool is_ws16(uint16_t c) {
    return c == 9 || c == 10 || c == 11 || c == 12 || c == 13 || c == 32 || c == 0xA0 || c == 0x2028 ||
           c == 0x2029 || c == 0xFEFF || js_is_space(c);
}

static int digit_val(uint32_t c) {
    if (c >= '0' && c <= '9') return (int) c - '0';
    if (c >= 'a' && c <= 'z') return (int) c - 'a' + 10;
    if (c >= 'A' && c <= 'Z') return (int) c - 'A' + 10;
    return 99;
}

// Digits of a power-of-two radix (2, 8, 16), correctly rounded.
static double radix_pow2(const uint16_t* u, uint32_t len, int bits_per) {
    uint64_t q = 0;
    int e2 = 0;
    bool sticky = false;
    bool started = false;
    for (uint32_t i = 0; i < len; i++) {
        int v = digit_val(u[i]);
        if (!started && v == 0) continue;
        started = true;
        if (q >> (64 - bits_per)) {
            // no room: shift into the exponent
            e2 += bits_per;
            if (v) sticky = true;
            continue;
        }
        q = (q << bits_per) | (uint64_t) v;
    }
    if (!started) return 0.0;
    return make_double(q, e2, sticky);
}

// [digits][.digits][(e|E)[+-]digits] over 8- or 16-bit text; literals
// skip numeric separators.
#define CH(i) (wide ? ((const uint16_t*) p)[i] : ((const uint8_t*) p)[i])
static double decimal_any(const void* p, uint32_t len, bool wide, bool seps, bool* ok) {
    char dg[1100];
    uint32_t nd = 0, i = 0;
    int64_t exp = 0;
    bool any = false, sticky = false;
    for (int part = 0; part < 2; part++) {
        if (part == 1) {
            if (i < len && CH(i) == '.') i++;
            else break;
        }
        while (i < len && ((CH(i) >= '0' && CH(i) <= '9') || (seps && CH(i) == '_'))) {
            uint32_t c = CH(i++);
            if (c == '_') continue;
            any = true;
            if (nd == 0 && c == '0') {
                if (part == 1) exp--;
                continue;
            }
            if (nd < 1000) {
                dg[nd++] = (char) c;
                if (part == 1) exp--;
            } else {
                if (c != '0') sticky = true;
                if (part == 0) exp++;
            }
        }
    }
    if (!any) {
        *ok = false;
        return 0;
    }
    if (i < len && (CH(i) == 'e' || CH(i) == 'E')) {
        i++;
        bool neg = false;
        if (i < len && (CH(i) == '+' || CH(i) == '-')) neg = CH(i++) == '-';
        if (i >= len || CH(i) < '0' || CH(i) > '9') {
            *ok = false;
            return 0;
        }
        int64_t ev = 0;
        while (i < len && ((CH(i) >= '0' && CH(i) <= '9') || (seps && CH(i) == '_'))) {
            if (CH(i) != '_' && ev < 100000000) ev = ev * 10 + (CH(i) - '0');
            i++;
        }
        exp += neg ? -ev : ev;
    }
    if (i != len) {
        *ok = false;
        return 0;
    }
    *ok = true;
    if (sticky && nd == 1000) {  // a nonzero digit past the cut: a 1 below everything kept
        dg[nd++] = '1';
        exp--;
    }
    if (exp > 100000) exp = 100000;
    if (exp < -100000) exp = -100000;
    return js_parse_decimal(dg, nd, (int32_t) exp);
}
#undef CH

double js_str_to_num(const uint16_t* u, uint32_t len) {
    while (len && is_ws16(u[0])) u++, len--;
    while (len && is_ws16(u[len - 1])) len--;
    if (len == 0) return 0.0;
    if (len > 2 && u[0] == '0') {
        int bp = (u[1] | 32) == 'x' ? 4 : (u[1] | 32) == 'o' ? 3 : (u[1] | 32) == 'b' ? 1 : 0;
        if (bp) {
            int radix = 1 << bp;
            for (uint32_t i = 2; i < len; i++)
                if (digit_val(u[i]) >= radix) return from_bits(JSV_NAN);
            if (bp == 3) {
                // octal digits: 3 bits each
                return radix_pow2(u + 2, len - 2, 3);
            }
            return radix_pow2(u + 2, len - 2, bp);
        }
    }
    bool neg = false;
    const uint16_t* s = u;
    uint32_t n = len;
    if (s[0] == '+' || s[0] == '-') {
        neg = s[0] == '-';
        s++;
        n--;
    }
    static const char inf[] = "Infinity";
    if (n == 8) {
        bool m = true;
        for (int i = 0; i < 8; i++)
            if (s[i] != (uint16_t) inf[i]) m = false;
        if (m) return neg ? -from_bits(0x7FF0000000000000ull) : from_bits(0x7FF0000000000000ull);
    }
    bool ok;
    double d = decimal_any(s, n, true, false, &ok);
    if (!ok) return from_bits(JSV_NAN);
    return neg ? -d : d;
}

double js_lit_number(const uint8_t* s, uint32_t len) {
    uint16_t u[1100];
    uint32_t n = 0;
    if (len > 1 && s[0] == '0' && s[1] >= '0' && s[1] <= '9') {
        bool octal = true;
        for (uint32_t i = 1; i < len; i++)
            if (s[i] > '7') octal = false;
        if (octal) {
            for (uint32_t i = 1; i < len && n < 1100; i++) u[n++] = s[i];
            return radix_pow2(u, n, 3);
        }
        // NonOctalDecimalIntegerLiteral: decimal
    }
    if (len > 2 && s[0] == '0' && ((s[1] | 32) == 'x' || (s[1] | 32) == 'o' || (s[1] | 32) == 'b')) {
        int bp = (s[1] | 32) == 'x' ? 4 : (s[1] | 32) == 'o' ? 3 : 1;
        // leading zeros don't count toward the 1100
        uint32_t i = 2;
        while (i < len && (s[i] == '0' || s[i] == '_')) i++;
        for (; i < len; i++) {
            if (s[i] == '_') continue;
            if (n < 1100) u[n++] = s[i];
            else return from_bits(0x7FF0000000000000ull);  // > 2^1100
        }
        return radix_pow2(u, n, bp);
    }
    bool ok;
    return decimal_any(s, len, false, true, &ok);
}
