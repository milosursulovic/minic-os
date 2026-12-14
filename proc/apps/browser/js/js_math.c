// Number arithmetic the language needs beyond + - * /: the exact remainder
// (%), exponentiation (**), rounding, and the transcendental functions
// behind Math. Exact operations are integer code; the transcendental ones
// use the x87's own instructions (fyl2x, f2xm1, fscale, fsin, fcos,
// fptan, fpatan) in 80-bit precision, so the rounded double results are
// within an ulp. Ring3 code owns its FPU state (CLAUDE.md: the kernel
// never touches it), and the host build is x86-64 too.

#include "js_rt.h"

typedef union {
    double d;
    uint64_t u;
} dbits;

#define FRAC_MASK ((1ull << 52) - 1)

static double mk(uint64_t u) {
    dbits b;
    b.u = u;
    return b.d;
}

static uint64_t bits(double d) {
    dbits b;
    b.d = d;
    return b.u;
}

static bool is_nan(double d) {
    return d != d;
}

static bool is_inf(double d) {
    return (bits(d) & ~(1ull << 63)) == 0x7FF0000000000000ull;
}

double js_trunc(double d) {
    uint64_t u = bits(d);
    int e = (int) ((u >> 52) & 0x7FF) - 1023;
    if (e >= 52) return d;                       // integral, infinite or NaN
    if (e < 0) return mk(u & (1ull << 63));      // |d| < 1: a signed zero
    return mk(u & ~(FRAC_MASK >> e));
}

double js_floor(double d) {
    double t = js_trunc(d);
    if (t != d && d < 0) t -= 1;
    return t == 0 && (bits(d) >> 63) ? mk(1ull << 63) : t;
}

double js_ceil(double d) {
    double t = js_trunc(d);
    if (t != d && d > 0) t += 1;
    if (t == 0 && (bits(d) >> 63)) return mk(1ull << 63);  // ceil(-0.5) is -0
    return t;
}

double js_sqrt(double d) {
    double r;
    __asm__("sqrtsd %1, %0" : "=x"(r) : "x"(d));
    return r;
}

// a % b, exactly: shift-and-subtract on the significands.
double js_fmod(double a, double b) {
    if (is_nan(a) || is_nan(b) || is_inf(a) || b == 0) return mk(0x7FF8000000000000ull);
    if (is_inf(b) || a == 0) return a;
    uint64_t ua = bits(a), ub = bits(b);
    uint64_t sign = ua & (1ull << 63);
    int ea = (int) ((ua >> 52) & 0x7FF), eb = (int) ((ub >> 52) & 0x7FF);
    uint64_t ma = ua & FRAC_MASK, mb = ub & FRAC_MASK;
    if (ea) ma |= 1ull << 52;
    else for (ea = 1; !(ma & (1ull << 52)); ea--) ma <<= 1;
    if (eb) mb |= 1ull << 52;
    else for (eb = 1; !(mb & (1ull << 52)); eb--) mb <<= 1;
    if (ea < eb || (ea == eb && ma < mb)) return a;  // |a| < |b|
    for (; ea > eb; ea--) {
        if (ma >= mb) ma -= mb;
        ma <<= 1;
    }
    if (ma >= mb) ma -= mb;
    if (ma == 0) return mk(sign);
    while (!(ma & (1ull << 52))) {
        ma <<= 1;
        ea--;
    }
    if (ea > 0) return mk(sign | ((uint64_t) ea << 52) | (ma & FRAC_MASK));
    return mk(sign | (ma >> (1 - ea)));  // subnormal: exact (a remainder of representable values)
}

// ---- x87 ----

static long double x87_exp2(long double z) {
    if (z > 20000) z = 20000;
    if (z < -20000) z = -20000;
    long double i, r;
    __asm__("frndint" : "=t"(i) : "0"(z));
    long double f = z - i;  // [-0.5, 0.5]
    __asm__("f2xm1" : "=t"(r) : "0"(f));
    r += 1.0L;
    __asm__("fscale" : "=t"(r) : "0"(r), "u"(i));
    return r;
}

// y * log2(x), x > 0
static long double x87_ylog2x(long double y, long double x) {
    long double r;
    __asm__("fyl2x" : "=t"(r) : "0"(x), "u"(y) : "st(1)");
    return r;
}

static long double x87_atan2(long double y, long double x) {
    long double r;
    __asm__("fpatan" : "=t"(r) : "0"(x), "u"(y) : "st(1)");
    return r;
}

static long double ld_ln2(void) {
    long double r;
    __asm__("fldln2" : "=t"(r));
    return r;
}

static long double ld_log2e(void) {
    long double r;
    __asm__("fldl2e" : "=t"(r));
    return r;
}

static long double ld_pi(void) {
    long double r;
    __asm__("fldpi" : "=t"(r));
    return r;
}

// x reduced into the range fsin/fcos/fptan accept (|x| < 2^63).
static long double reduce(long double x) {
    if (x < 9.2e18L && x > -9.2e18L) return x;
    long double two_pi = 2 * ld_pi();
    unsigned short sw;
    do {
        __asm__("fprem1\n\tfnstsw %%ax" : "=t"(x), "=a"(sw) : "0"(x), "u"(two_pi));
    } while (sw & 0x400);
    return x;
}

double js_exp(double d) {
    if (is_nan(d)) return d;
    if (is_inf(d)) return d > 0 ? d : 0;
    return (double) x87_exp2((long double) d * ld_log2e());
}

double js_log(double d) {
    if (is_nan(d) || d < 0) return mk(0x7FF8000000000000ull);
    if (d == 0) return mk(0xFFF0000000000000ull);
    if (is_inf(d)) return d;
    return (double) x87_ylog2x(ld_ln2(), d);
}

double js_sin(double d) {
    if (is_nan(d) || is_inf(d)) return mk(0x7FF8000000000000ull);
    if (d == 0) return d;
    long double r, x = reduce(d);
    __asm__("fsin" : "=t"(r) : "0"(x));
    return (double) r;
}

double js_cos(double d) {
    if (is_nan(d) || is_inf(d)) return mk(0x7FF8000000000000ull);
    long double r, x = reduce(d);
    __asm__("fcos" : "=t"(r) : "0"(x));
    return (double) r;
}

double js_tan(double d) {
    if (is_nan(d) || is_inf(d)) return mk(0x7FF8000000000000ull);
    if (d == 0) return d;
    long double one, t, x = reduce(d);
    __asm__("fptan" : "=t"(one), "=u"(t) : "0"(x));
    (void) one;
    return (double) t;
}

double js_atan2(double y, double x) {
    if (is_nan(y) || is_nan(x)) return mk(0x7FF8000000000000ull);
    return (double) x87_atan2(y, x);
}

double js_atan(double d) {
    if (is_nan(d)) return d;
    if (d == 0) return d;
    return (double) x87_atan2(d, 1.0L);
}

double js_asin(double d) {
    if (is_nan(d) || d > 1 || d < -1) return mk(0x7FF8000000000000ull);
    if (d == 0) return d;
    long double x = d;
    long double c = 1.0L - x * x, s;
    __asm__("fsqrt" : "=t"(s) : "0"(c));
    return (double) x87_atan2(x, s);
}

double js_acos(double d) {
    if (is_nan(d) || d > 1 || d < -1) return mk(0x7FF8000000000000ull);
    long double x = d;
    long double c = 1.0L - x * x, s;
    __asm__("fsqrt" : "=t"(s) : "0"(c));
    return (double) x87_atan2(s, x);
}

// Number::exponentiate (6.1.6.1.3).
double js_pow(double x, double y) {
    if (is_nan(y)) return y;
    if (y == 0) return 1;
    if (is_nan(x)) return x;
    double ax = x < 0 ? -x : x;
    if (is_inf(y)) {
        if (ax == 1) return mk(0x7FF8000000000000ull);
        if (ax > 1) return y > 0 ? y : 0;
        return y > 0 ? 0 : mk(0x7FF0000000000000ull);
    }
    bool yint = js_trunc(y) == y;
    bool yodd = yint && js_fmod(y, 2) != 0;
    if (is_inf(x)) {
        if (x > 0) return y > 0 ? x : 0;
        if (y > 0) return yodd ? x : -x;
        return yodd ? mk(1ull << 63) : 0;
    }
    if (x == 0) {
        bool neg = (bits(x) >> 63) != 0;
        if (y > 0) return neg && yodd ? mk(1ull << 63) : 0;
        return neg && yodd ? mk(0xFFF0000000000000ull) : mk(0x7FF0000000000000ull);
    }
    if (x < 0 && !yint) return mk(0x7FF8000000000000ull);
    bool negate = x < 0 && yodd;
    long double r;
    double ay = y < 0 ? -y : y;
    if (yint && ay < 9.2e18) {
        // square-and-multiply in 80 bits: exact whenever the result fits
        uint64_t n = (uint64_t) ay;
        long double b = ax, acc = 1.0L;
        while (n) {
            if (n & 1) acc *= b;
            n >>= 1;
            if (n) b *= b;
        }
        r = y < 0 ? 1.0L / acc : acc;
        if (acc == 0 || r != r || r * 0 != 0) r = x87_exp2(x87_ylog2x(y, ax));  // left the 80-bit range
    } else {
        r = x87_exp2(x87_ylog2x(y, ax));
    }
    double d = (double) r;
    return negate ? -d : d;
}
