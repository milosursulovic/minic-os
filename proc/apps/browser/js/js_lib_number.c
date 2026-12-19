// Number (constructor, statics, Number.prototype formatting), Math, and
// the global parseInt / parseFloat, and Atomics.pause (Atomics has only it:
// there are no shared memory agents to synchronize).

#include "js_lib.h"

enum {
    N_NUMBER = NF_NUMBER, N_IS_FINITE, N_IS_INTEGER, N_IS_NAN, N_IS_SAFE_INTEGER, N_PARSE_FLOAT, N_PARSE_INT,
    N_TO_STRING, N_TO_LOCALE_STRING, N_VALUE_OF, N_TO_FIXED, N_TO_EXPONENTIAL, N_TO_PRECISION,
    M_ABS, M_ACOS, M_ACOSH, M_ASIN, M_ASINH, M_ATAN, M_ATANH, M_ATAN2, M_CBRT, M_CEIL, M_CLZ32, M_COS, M_COSH,
    M_EXP, M_EXPM1, M_FLOOR, M_FROUND, M_HYPOT, M_IMUL, M_LOG, M_LOG1P, M_LOG10, M_LOG2, M_MAX, M_MIN, M_POW,
    M_RANDOM, M_ROUND, M_SIGN, M_SIN, M_SINH, M_SQRT, M_TAN, M_TANH, M_TRUNC, M_F16ROUND, M_SUM_PRECISE,
    B_BIGINT, B_AS_INT_N, B_AS_UINT_N, B_TO_STRING, B_TO_LOCALE_STRING, B_VALUE_OF, A_PAUSE,
};

// thisBigIntValue
static int this_bigint(js_vm* vm, jsv t, jsv* out) {
    if (jsv_is_big(t)) {
        *out = t;
        return 0;
    }
    if (jsv_is_obj(t) && OBJ(t)->h.cls == JS_CLASS_BIGINT) {
        *out = ((js_wrapper*) OBJ(t))->value;
        return 0;
    }
    return lib_type_error(vm, "BigInt.prototype method called on an incompatible receiver");
}

#define INF (1.0 / 0.0)

static bool is_fin(double d) {
    return d == d && d - d == 0;
}

static int str_result(js_vm* vm, const char* b, uint32_t n, jsv* out) {
    jsv s = js_str_from_utf8(vm, b, n);
    if (s == JSV_UNDEF) return lib_oom(vm);
    *out = s;
    return 0;
}

static bool is_ws(uint32_t c) {
    return c == 0x0A || c == 0x0D || c == 0x2028 || c == 0x2029 || c == 0xFEFF || js_is_space(c);
}

static int parse_float(js_vm* vm, jsv v, jsv* out) {
    jsv s;
    if (js_to_string(vm, v, &s) < 0) return -1;
    js_string* t = (js_string*) jsv_ptr(s);
    uint32_t i = 0;
    while (i < t->len && is_ws(t->u[i])) i++;
    uint32_t st = i;
    if (i < t->len && (t->u[i] == '+' || t->u[i] == '-')) i++;
    static const char inf[] = "Infinity";
    uint32_t j = 0;
    while (j < 8 && i + j < t->len && t->u[i + j] == (uint8_t) inf[j]) j++;
    if (j == 8) {
        *out = jsv_from_num(t->u[st] == '-' ? -INF : INF);
        return 0;
    }
    uint32_t d0 = i, nd = 0;
    while (i < t->len && t->u[i] >= '0' && t->u[i] <= '9') i++, nd++;
    if (i < t->len && t->u[i] == '.') {
        i++;
        while (i < t->len && t->u[i] >= '0' && t->u[i] <= '9') i++, nd++;
    }
    if (nd == 0) {
        *out = JSV_NAN;
        return 0;
    }
    if (i < t->len && (t->u[i] == 'e' || t->u[i] == 'E')) {
        uint32_t k = i + 1;
        if (k < t->len && (t->u[k] == '+' || t->u[k] == '-')) k++;
        if (k < t->len && t->u[k] >= '0' && t->u[k] <= '9') {
            while (k < t->len && t->u[k] >= '0' && t->u[k] <= '9') k++;
            i = k;
        }
    }
    (void) d0;
    double d = js_str_to_num(t->u + st, i - st);
    *out = jsv_from_num(d);
    return 0;
}

static int parse_int(js_vm* vm, jsv v, jsv rv, jsv* out) {
    jsv s;
    if (js_to_string(vm, v, &s) < 0) return -1;
    int32_t r;
    if (js_to_int32(vm, rv, &r) < 0) return -1;
    js_string* t = (js_string*) jsv_ptr(s);
    uint32_t i = 0;
    while (i < t->len && is_ws(t->u[i])) i++;
    bool neg = false;
    if (i < t->len && (t->u[i] == '+' || t->u[i] == '-')) neg = t->u[i++] == '-';
    bool strip = true;
    if (r != 0) {
        if (r < 2 || r > 36) {
            *out = JSV_NAN;
            return 0;
        }
        if (r != 16) strip = false;
    } else {
        r = 10;
    }
    if (strip && i + 1 < t->len && t->u[i] == '0' && (t->u[i + 1] == 'x' || t->u[i + 1] == 'X')) {
        i += 2;
        r = 16;
    }
    uint32_t st = i;
    while (i < t->len) {
        uint32_t c = t->u[i], dv;
        if (c >= '0' && c <= '9') dv = c - '0';
        else if (c >= 'a' && c <= 'z') dv = c - 'a' + 10;
        else if (c >= 'A' && c <= 'Z') dv = c - 'A' + 10;
        else break;
        if (dv >= (uint32_t) r) break;
        i++;
    }
    if (i == st) {
        *out = JSV_NAN;
        return 0;
    }
    double d;
    if (r == 10) {
        // correctly rounded through the decimal parser (20+ digits too)
        char buf[512];
        uint32_t n = i - st, k = 0;
        int32_t e = 0;
        for (uint32_t x = 0; x < n; x++) {
            if (k < sizeof(buf)) buf[k++] = (char) t->u[st + x];
            else e++;
        }
        d = js_parse_decimal(buf, k, e);
    } else {
        // power-of-two radixes are exact up to 53 bits and rounded as the spec allows beyond
        d = 0;
        for (uint32_t x = st; x < i; x++) {
            uint32_t c = t->u[x];
            uint32_t dv = c <= '9' ? c - '0' : (c | 32) - 'a' + 10;
            d = d * r + dv;
        }
    }
    *out = jsv_from_num(neg ? -d : d);
    return 0;
}

// Math.round: floor(x + 0.5) without the double-rounding error for 0.49999999999999994
static double math_round(double x) {
    if (!is_fin(x) || x == 0) return x;
    if (x > 0 && x < 0.5) return 0;
    if (x < 0 && x >= -0.5) return -0.0;
    double f = js_floor(x);
    return x - f >= 0.5 ? f + 1 : f;
}

static uint64_t g_rng[2] = {0x9E3779B97F4A7C15ull, 0xD1B54A32D192ED03ull};

static double random01(void) {
    uint64_t s1 = g_rng[0], s0 = g_rng[1];
    g_rng[0] = s0;
    s1 ^= s1 << 23;
    g_rng[1] = s1 ^ s0 ^ (s1 >> 17) ^ (s0 >> 26);
    return (double) ((g_rng[1] + s0) >> 11) / 9007199254740992.0;
}

static double cbrt_(double x) {
    if (!is_fin(x) || x == 0) return x;
    double a = x < 0 ? -x : x;
    double r = js_exp(js_log(a) / 3);
    for (int i = 0; i < 3; i++) r = r - (r * r * r - a) / (3 * r * r);  // Newton
    return x < 0 ? -r : r;
}

static double expm1_(double x) {
    if (x == 0 || x != x) return x;
    if (x > -1e-5 && x < 1e-5) return x + x * x / 2 + x * x * x / 6;
    return js_exp(x) - 1;
}

static double log1p_(double x) {
    if (x == 0 || x != x) return x;
    if (x > -1e-4 && x < 1e-4) return x - x * x / 2 + x * x * x / 3;
    return js_log(1 + x);
}

// ---- Math.sumPrecise: an exact fixed-point sum, rounded once ----
// The accumulator holds sum * 2^1074 in base-2^32 limbs kept signed and carried lazily: every
// finite double is a 53-bit integer times 2^(e - 1074), 0 <= e - 1074 + 1074 < 2098, and 2^53
// of them need 53 more bits.
#define SP_LIMBS 69

static void sp_carry(int64_t* acc) {
    for (int i = 0; i < SP_LIMBS - 1; i++) {
        int64_t c = acc[i] >> 32;  // arithmetic: floor division
        acc[i] -= c * ((int64_t) 1 << 32);
        acc[i + 1] += c;
    }
}

static void sp_add(int64_t* acc, double d) {
    union { double d; uint64_t u; } x = {d};
    int be = (int) ((x.u >> 52) & 0x7FF);
    uint64_t m = x.u & (((uint64_t) 1 << 52) - 1);
    int sh = 0;  // bit position of m's lowest bit in the accumulator
    if (be) {
        m |= (uint64_t) 1 << 52;
        sh = be - 1;
    }
    int limb = sh >> 5, off = sh & 31;
    // m << off spans at most 85 bits: three limbs
    uint64_t lo = (m << off) & 0xFFFFFFFFu;
    uint64_t mid = off ? (m >> (32 - off)) & 0xFFFFFFFFu : (m >> 32) & 0xFFFFFFFFu;
    uint64_t hi = off ? m >> (64 - off) : 0;
    int64_t sgn = (x.u >> 63) ? -1 : 1;
    acc[limb] += sgn * (int64_t) lo;
    acc[limb + 1] += sgn * (int64_t) mid;
    acc[limb + 2] += sgn * (int64_t) hi;
}

static double sp_p2(int e) {  // 2^e, -1022 <= e <= 1023
    union { uint64_t u; double d; } x = {(uint64_t) (e + 1023) << 52};
    return x.d;
}

static double sp_pow2(int e) {  // 2^e for -1074 <= e <= 1023, exact
    if (e < -1022) return sp_p2(e + 64) / 18446744073709551616.0;
    return sp_p2(e);
}

static double sp_result(int64_t* acc) {
    sp_carry(acc);
    bool neg = acc[SP_LIMBS - 1] < 0;
    if (neg) {  // negate: two's complement over the limbs
        int64_t c = 0;
        for (int i = 0; i < SP_LIMBS; i++) {
            int64_t v = -acc[i] + c;
            c = v >> 32;
            acc[i] = v - c * ((int64_t) 1 << 32);
        }
    }
    int top = -1;
    for (int i = SP_LIMBS - 1; i >= 0 && top < 0; i--)
        if (acc[i]) top = i * 32 + 31 - __builtin_clz((uint32_t) acc[i]);
    if (top < 0) return 0;  // exact zero: +0 (some nonzero terms cancelled)
#define SP_BIT(b) ((b) >= 0 && (int) ((uint32_t) acc[(b) >> 5] >> ((b) & 31) & 1))
    double r;
    if (top < 53) {
        uint64_t m = 0;
        for (int b = top; b >= 0; b--) m = m << 1 | (uint64_t) SP_BIT(b);
        r = (double) m * sp_pow2(-1074);
    } else {
        uint64_t m = 0;
        for (int b = top; b > top - 53; b--) m = m << 1 | (uint64_t) SP_BIT(b);
        int rb = SP_BIT(top - 53), sticky = 0;
        for (int b = top - 54; b >= 0 && !sticky; b--) sticky = SP_BIT(b);
        int e = top - 52 - 1074;
        if (rb && (sticky || (m & 1))) {
            m++;
            if (m >> 53) {
                m >>= 1;
                e++;
            }
        }
        if (e + 52 > 1023) return neg ? -INF : INF;
        r = (double) m;
        if (e > 0) r *= sp_p2(e);
        else if (e < 0) r *= sp_pow2(e);
    }
#undef SP_BIT
    return neg ? -r : r;
}

static int sum_precise(js_vm* vm, jsv items, jsv* out) {
    if (jsv_is_nullish(items)) return lib_type_error(vm, "Math.sumPrecise requires an iterable");
    jsv iter, next, v;
    if (js_get_iterator(vm, items, &iter, &next) < 0) return -1;
    int64_t acc[SP_LIMBS];
    __builtin_memset(acc, 0, sizeof acc);
    bool any = false, pinf = false, ninf = false, nan = false;  // any: a term that isn't -0
    uint32_t n = 0;
    for (;;) {
        bool done;
        if (js_iter_step(vm, iter, next, &v, &done) < 0) return -1;
        if (done) break;
        if (!jsv_is_num(v)) {
            lib_type_error(vm, "Math.sumPrecise: value is not a number");
            js_iter_close(vm, iter, true);
            return -1;
        }
        double d = jsv_num(v);
        if (d != d) nan = true;
        else if (d == INF) pinf = true;
        else if (d == -INF) ninf = true;
        else if (!(d == 0 && 1 / d < 0)) {
            any = true;
            if (d != 0) {
                sp_add(acc, d);
                if (++n == (1u << 28)) {
                    sp_carry(acc);
                    n = 0;
                }
            }
        }
    }
    double r;
    if (nan || (pinf && ninf)) r = 0.0 / 0.0;
    else if (pinf) r = INF;
    else if (ninf) r = -INF;
    else if (!any) r = -0.0;
    else r = sp_result(acc);
    *out = jsv_from_num(r);
    return 0;
}

static double math1(uint32_t id, double x) {
    switch (id) {
    case M_ABS: return x < 0 ? -x : x == 0 ? 0 : x;
    case M_ACOS: return js_acos(x);
    case M_ACOSH: return x < 1 ? 0.0 / 0.0 : x == INF ? x : js_log(x + js_sqrt(x * x - 1));
    case M_ASIN: return js_asin(x);
    case M_ASINH: {
        if (x == 0 || !is_fin(x)) return x;
        double a = x < 0 ? -x : x;
        double r = a < 1e-5 ? a : js_log(a + js_sqrt(a * a + 1));
        return x < 0 ? -r : r;
    }
    case M_ATAN: return js_atan(x);
    case M_ATANH: {
        if (x == 0 || x != x) return x;
        if (x > 1 || x < -1) return 0.0 / 0.0;
        if (x == 1) return INF;
        if (x == -1) return -INF;
        return 0.5 * log1p_(2 * x / (1 - x));
    }
    case M_CBRT: return cbrt_(x);
    case M_CEIL: return js_ceil(x);
    case M_COS: return js_cos(x);
    case M_COSH: {
        if (x != x) return x;
        double e = js_exp(x < 0 ? -x : x);
        return e == INF ? INF : (e + 1 / e) / 2;
    }
    case M_EXP: return js_exp(x);
    case M_EXPM1: return expm1_(x);
    case M_FLOOR: return js_floor(x);
    case M_FROUND: return (double) (float) x;
    case M_F16ROUND: return js_f16round(x);
    case M_LOG: return js_log(x);
    case M_LOG1P: return x < -1 ? 0.0 / 0.0 : x == -1 ? -INF : log1p_(x);
    case M_LOG10: {
        double r = js_log(x) / 2.302585092994045684;
        double p = js_trunc(r + (r < 0 ? -0.5 : 0.5));
        if (is_fin(r) && js_pow(10, p) == x) return p;  // exact powers of ten
        return r;
    }
    case M_LOG2: {
        double r = js_log(x) / 0.6931471805599453094;
        double p = js_trunc(r + (r < 0 ? -0.5 : 0.5));
        if (is_fin(r) && js_pow(2, p) == x) return p;
        return r;
    }
    case M_ROUND: return math_round(x);
    case M_SIGN: return x > 0 ? 1 : x < 0 ? -1 : x;
    case M_SIN: return js_sin(x);
    case M_SINH: {
        if (x == 0 || !is_fin(x)) return x;
        double a = x < 0 ? -x : x;
        double r = a < 1e-5 ? a : (js_exp(a) - js_exp(-a)) / 2;
        return x < 0 ? -r : r;
    }
    case M_SQRT: return js_sqrt(x);
    case M_TAN: return js_tan(x);
    case M_TANH: {
        if (x == 0 || x != x) return x;
        if (x > 20) return 1;
        if (x < -20) return -1;
        double a = x < 0 ? -x : x;
        double r = a < 1e-5 ? a : expm1_(2 * a) / (expm1_(2 * a) + 2);
        return x < 0 ? -r : r;
    }
    case M_TRUNC: return js_trunc(x);
    }
    return 0.0 / 0.0;
}

int js_lib_number_call(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv new_target, jsv* out) {
    jsv a0 = ARG(0);
    uint32_t id = f->id;
    char buf[256];
    switch (id) {
    case A_PAUSE:
        // N: undefined or an integral Number, a hint the spin-wait iteration count;
        // one PAUSE whatever it says (a huge N must not hold the thread)
        if (a0 != JSV_UNDEF) {
            double n = jsv_is_num(a0) ? jsv_num(a0) : 0.5;
            bool integral = n - n == 0 && (n >= 4503599627370496.0 || n <= -4503599627370496.0 || n == (double) (int64_t) n);
            if (!integral) return lib_type_error(vm, "Atomics.pause argument must be an integral Number");
        }
        __builtin_ia32_pause();
        *out = JSV_UNDEF;
        return 0;
    case N_NUMBER: {
        double d = 0;
        if (argc) {
            jsv nv;
            if (js_to_numeric(vm, a0, &nv) < 0) return -1;
            d = jsv_is_big(nv) ? js_big_to_double(nv) : jsv_num(nv);
        }
        if (new_target == JSV_UNDEF) {
            *out = jsv_from_num(d);
            return 0;
        }
        js_object* p;
        if (js_get_prototype_from_ctor(vm, new_target, JS_PROTO_NUMBER, &p) < 0) return -1;
        js_wrapper* w = (js_wrapper*) js_obj_new(vm, p, JS_CLASS_NUMBER, sizeof(js_wrapper));
        if (!w) return lib_oom(vm);
        w->value = jsv_from_num(d);
        *out = mk_obj(w);
        return 0;
    }
    case N_IS_FINITE: case N_IS_INTEGER: case N_IS_NAN: case N_IS_SAFE_INTEGER: {
        if (!jsv_is_num(a0)) {
            *out = JSV_FALSE;
            return 0;
        }
        double d = jsv_num(a0);
        bool r;
        if (id == N_IS_NAN) r = d != d;
        else if (id == N_IS_FINITE) r = is_fin(d);
        else {
            r = is_fin(d) && js_trunc(d) == d;
            if (id == N_IS_SAFE_INTEGER) r = r && (d < 0 ? -d : d) <= 9007199254740991.0;
        }
        *out = jsv_bool(r);
        return 0;
    }
    case N_PARSE_FLOAT: return parse_float(vm, a0, out);
    case B_BIGINT: {
        if (new_target != JSV_UNDEF) return lib_type_error(vm, "BigInt is not a constructor");
        jsv p;
        if (js_to_primitive(vm, a0, 1, &p) < 0) return -1;
        if (jsv_is_num(p)) {
            double d = jsv_num(p);
            if (!is_fin(d) || js_trunc(d) != d) return js_throw_error(vm, JS_ERR_RANGE, "The number cannot be converted to a BigInt because it is not an integer");
            *out = js_big_from_double(vm, d);
            return *out == JSV_UNDEF ? -1 : 0;
        }
        return js_to_bigint(vm, p, out);
    }
    case B_AS_INT_N: case B_AS_UINT_N: {
        double bits;
        jsv b;
        if (js_to_integer(vm, a0, &bits) < 0) return -1;
        if (bits < 0 || bits > 9007199254740991.0) return js_throw_error(vm, JS_ERR_RANGE, "Invalid bit count");
        if (js_to_bigint(vm, ARG(1), &b) < 0) return -1;
        return js_big_as_n(vm, (uint64_t) bits, b, id == B_AS_INT_N, out);
    }
    case B_TO_STRING: case B_TO_LOCALE_STRING: case B_VALUE_OF: {
        jsv x = JSV_UNDEF;
        if (this_bigint(vm, this_val, &x) < 0) return -1;
        if (id == B_VALUE_OF) {
            *out = x;
            return 0;
        }
        double r = 10;
        if (id == B_TO_STRING && a0 != JSV_UNDEF && js_to_integer(vm, a0, &r) < 0) return -1;
        if (r < 2 || r > 36) return js_throw_error(vm, JS_ERR_RANGE, "toString() radix must be between 2 and 36");
        *out = js_big_to_string(vm, x, (int) r);
        return *out == JSV_UNDEF ? -1 : 0;
    }
    case N_PARSE_INT: return parse_int(vm, a0, ARG(1), out);
    case N_VALUE_OF: {
        double d;
        if (lib_this_number(vm, this_val, &d) < 0) return -1;
        *out = jsv_from_num(d);
        return 0;
    }
    case N_TO_STRING: case N_TO_LOCALE_STRING: {
        double d, r = 10;
        if (lib_this_number(vm, this_val, &d) < 0) return -1;
        if (id == N_TO_STRING && a0 != JSV_UNDEF && js_to_integer(vm, a0, &r) < 0) return -1;
        if (r < 2 || r > 36) return js_throw_error(vm, JS_ERR_RANGE, "toString() radix must be between 2 and 36");
        jsv s = r == 10 ? js_num_to_str(vm, d) : js_num_to_str_radix(vm, d, (int) r);
        if (s == JSV_UNDEF) return lib_oom(vm);
        *out = s;
        return 0;
    }
    case N_TO_FIXED: {
        double d, fd;
        if (lib_this_number(vm, this_val, &d) < 0 || js_to_integer(vm, a0, &fd) < 0) return -1;
        if (!is_fin(fd) || fd < 0 || fd > 100) return js_throw_error(vm, JS_ERR_RANGE, "toFixed() digits argument must be between 0 and 100");
        if (!is_fin(d) || d >= 1e21 || d <= -1e21) {
            *out = js_num_to_str(vm, d);
            return *out == JSV_UNDEF ? lib_oom(vm) : 0;
        }
        return str_result(vm, buf, js_fmt_fixed(d, (int) fd, buf), out);
    }
    case N_TO_EXPONENTIAL: {
        double d, fd;
        if (lib_this_number(vm, this_val, &d) < 0 || js_to_integer(vm, a0, &fd) < 0) return -1;
        if (!is_fin(d)) {
            *out = js_num_to_str(vm, d);
            return *out == JSV_UNDEF ? lib_oom(vm) : 0;
        }
        if (fd < 0 || fd > 100) return js_throw_error(vm, JS_ERR_RANGE, "toExponential() argument must be between 0 and 100");
        return str_result(vm, buf, js_fmt_exp(d, a0 == JSV_UNDEF ? -1 : (int) fd, buf), out);
    }
    case N_TO_PRECISION: {
        double d, p;
        if (lib_this_number(vm, this_val, &d) < 0) return -1;
        if (a0 == JSV_UNDEF) {
            *out = js_num_to_str(vm, d);
            return *out == JSV_UNDEF ? lib_oom(vm) : 0;
        }
        if (js_to_integer(vm, a0, &p) < 0) return -1;
        if (!is_fin(d)) {
            *out = js_num_to_str(vm, d);
            return *out == JSV_UNDEF ? lib_oom(vm) : 0;
        }
        if (p < 1 || p > 100) return js_throw_error(vm, JS_ERR_RANGE, "toPrecision() argument must be between 1 and 100");
        return str_result(vm, buf, js_fmt_precision(d, (int) p, buf), out);
    }
    case M_ATAN2: case M_POW: case M_IMUL: {
        double x, y;
        if (id == M_IMUL) {
            uint32_t a, b;
            if (js_to_uint32(vm, a0, &a) < 0 || js_to_uint32(vm, ARG(1), &b) < 0) return -1;
            *out = jsv_from_num((int32_t) (a * b));
            return 0;
        }
        if (js_to_number(vm, a0, &x) < 0 || js_to_number(vm, ARG(1), &y) < 0) return -1;
        *out = jsv_from_num(id == M_POW ? js_pow(x, y) : js_atan2(x, y));
        return 0;
    }
    case M_CLZ32: {
        uint32_t u;
        if (js_to_uint32(vm, a0, &u) < 0) return -1;
        *out = jsv_from_num(u ? __builtin_clz(u) : 32);
        return 0;
    }
    case M_MAX: case M_MIN: {
        double r = id == M_MAX ? -INF : INF;
        bool nan = false;
        for (uint32_t i = 0; i < argc; i++) {
            double d;
            if (js_to_number(vm, argv[i], &d) < 0) return -1;
            if (d != d) nan = true;
            if (id == M_MAX ? (d > r || (d == 0 && r == 0 && !(1 / d < 0))) : (d < r || (d == 0 && r == 0 && 1 / d < 0)))
                r = d;
        }
        *out = nan ? JSV_NAN : jsv_from_num(r);
        return 0;
    }
    case M_HYPOT: {
        long double sum = 0;
        double mx = 0;
        bool inf = false, nan = false;
        jsv nums = js_array_new(vm, 0);
        if (nums == JSV_UNDEF) return lib_oom(vm);
        for (uint32_t i = 0; i < argc; i++) {
            double d;
            if (js_to_number(vm, argv[i], &d) < 0) return -1;
            if (!js_array_push(vm, OBJ(nums), jsv_from_num(d))) return lib_oom(vm);
        }
        for (uint32_t i = 0; i < argc; i++) {
            double d = jsv_num(OBJ(nums)->elems[i]);
            if (d == INF || d == -INF) inf = true;
            if (d != d) nan = true;
            double a = d < 0 ? -d : d;
            if (a > mx) mx = a;
        }
        if (inf) {
            *out = jsv_from_num(INF);
            return 0;
        }
        if (nan) {
            *out = JSV_NAN;
            return 0;
        }
        if (mx == 0) {
            *out = jsv_from_num(0);
            return 0;
        }
        for (uint32_t i = 0; i < argc; i++) {
            long double q = jsv_num(OBJ(nums)->elems[i]) / mx;
            sum += q * q;
        }
        long double s;
        __asm__("fsqrt" : "=t"(s) : "0"(sum));
        *out = jsv_from_num((double) (s * mx));
        return 0;
    }
    case M_RANDOM: *out = jsv_from_num(random01()); return 0;
    case M_SUM_PRECISE: return sum_precise(vm, a0, out);
    default: {
        double x;
        if (js_to_number(vm, a0, &x) < 0) return -1;
        *out = jsv_from_num(math1(id, x));
        return 0;
    }
    }
}

#define FN(target, name, id, len) \
    if (lib_fn(vm, target, name, id, len) == JSV_UNDEF) return false

bool js_lib_number_init(js_vm* vm) {
    js_wrapper* p = (js_wrapper*) js_obj_new(vm, vm->proto[JS_PROTO_OBJECT], JS_CLASS_NUMBER, sizeof(js_wrapper));
    if (!p) return false;
    p->value = jsv_from_num(0);
    vm->proto[JS_PROTO_NUMBER] = &p->o;
    js_object* c = lib_ctor(vm, "Number", N_NUMBER, 1, JS_PROTO_NUMBER);
    if (!c) return false;
    if (!lib_val(vm, c, "EPSILON", jsv_from_num(2.220446049250313e-16), 0) ||
        !lib_val(vm, c, "MAX_SAFE_INTEGER", jsv_from_num(9007199254740991.0), 0) ||
        !lib_val(vm, c, "MIN_SAFE_INTEGER", jsv_from_num(-9007199254740991.0), 0) ||
        !lib_val(vm, c, "MAX_VALUE", jsv_from_num(1.7976931348623157e308), 0) ||
        !lib_val(vm, c, "MIN_VALUE", jsv_from_num(5e-324), 0) ||
        !lib_val(vm, c, "NaN", JSV_NAN, 0) ||
        !lib_val(vm, c, "NEGATIVE_INFINITY", jsv_from_num(-INF), 0) ||
        !lib_val(vm, c, "POSITIVE_INFINITY", jsv_from_num(INF), 0))
        return false;
    FN(c, "isFinite", N_IS_FINITE, 1);
    FN(c, "isInteger", N_IS_INTEGER, 1);
    FN(c, "isNaN", N_IS_NAN, 1);
    FN(c, "isSafeInteger", N_IS_SAFE_INTEGER, 1);
    jsv pf = lib_fn(vm, vm->global, "parseFloat", N_PARSE_FLOAT, 1);
    jsv pi = lib_fn(vm, vm->global, "parseInt", N_PARSE_INT, 2);
    if (pf == JSV_UNDEF || pi == JSV_UNDEF || !lib_val(vm, c, "parseFloat", pf, JS_P_WRITABLE | JS_P_CONFIGURABLE) ||
        !lib_val(vm, c, "parseInt", pi, JS_P_WRITABLE | JS_P_CONFIGURABLE))
        return false;
    js_object* np = &p->o;
    FN(np, "toString", N_TO_STRING, 1);
    FN(np, "toLocaleString", N_TO_LOCALE_STRING, 0);
    FN(np, "valueOf", N_VALUE_OF, 0);
    FN(np, "toFixed", N_TO_FIXED, 1);
    FN(np, "toExponential", N_TO_EXPONENTIAL, 1);
    FN(np, "toPrecision", N_TO_PRECISION, 1);

    js_object* m = js_obj_new(vm, vm->proto[JS_PROTO_OBJECT], JS_CLASS_OBJECT, sizeof(js_object));
    if (!m || !lib_val(vm, vm->global, "Math", mk_obj(m), JS_P_WRITABLE | JS_P_CONFIGURABLE)) return false;
    if (!lib_val(vm, m, "E", jsv_from_num(2.718281828459045), 0) || !lib_val(vm, m, "LN10", jsv_from_num(2.302585092994046), 0) ||
        !lib_val(vm, m, "LN2", jsv_from_num(0.6931471805599453), 0) ||
        !lib_val(vm, m, "LOG10E", jsv_from_num(0.4342944819032518), 0) ||
        !lib_val(vm, m, "LOG2E", jsv_from_num(1.4426950408889634), 0) ||
        !lib_val(vm, m, "PI", jsv_from_num(3.141592653589793), 0) ||
        !lib_val(vm, m, "SQRT1_2", jsv_from_num(0.7071067811865476), 0) ||
        !lib_val(vm, m, "SQRT2", jsv_from_num(1.4142135623730951), 0))
        return false;
    jsv tag = lib_str(vm, "Math");
    if (tag == JSV_UNDEF || !js_define_value(vm, m, vm->sym[JS_SYM_TO_STRING_TAG], tag, JS_P_CONFIGURABLE)) return false;
    static const char names[] = "abs\0acos\0acosh\0asin\0asinh\0atan\0atanh\0atan2\0cbrt\0ceil\0clz32\0cos\0cosh\0exp\0"
                                "expm1\0floor\0fround\0hypot\0imul\0log\0log1p\0log10\0log2\0max\0min\0pow\0random\0"
                                "round\0sign\0sin\0sinh\0sqrt\0tan\0tanh\0trunc";
    const char* n = names;
    for (uint32_t id = M_ABS; id <= M_TRUNC; id++) {
        uint32_t len = 1;
        if (id == M_ATAN2 || id == M_IMUL || id == M_POW || id == M_HYPOT || id == M_MAX || id == M_MIN) len = 2;
        if (id == M_RANDOM) len = 0;
        FN(m, n, id, len);
        while (*n) n++;
        n++;
    }
    FN(m, "f16round", M_F16ROUND, 1);
    FN(m, "sumPrecise", M_SUM_PRECISE, 1);

    js_object* at = js_obj_new(vm, vm->proto[JS_PROTO_OBJECT], JS_CLASS_OBJECT, sizeof(js_object));
    if (!at || !lib_val(vm, vm->global, "Atomics", mk_obj(at), JS_P_WRITABLE | JS_P_CONFIGURABLE)) return false;
    jsv atag = lib_str(vm, "Atomics");
    if (atag == JSV_UNDEF || !js_define_value(vm, at, vm->sym[JS_SYM_TO_STRING_TAG], atag, JS_P_CONFIGURABLE)) return false;
    FN(at, "pause", A_PAUSE, 0);

    // BigInt
    js_object* bp = js_obj_new(vm, vm->proto[JS_PROTO_OBJECT], JS_CLASS_OBJECT, sizeof(js_object));
    if (!bp) return false;
    vm->proto[JS_PROTO_BIGINT] = bp;
    js_object* bc = lib_ctor(vm, "BigInt", B_BIGINT, 1, JS_PROTO_BIGINT);
    if (!bc) return false;
    FN(bc, "asIntN", B_AS_INT_N, 2);
    FN(bc, "asUintN", B_AS_UINT_N, 2);
    FN(bp, "toString", B_TO_STRING, 0);
    FN(bp, "toLocaleString", B_TO_LOCALE_STRING, 0);
    FN(bp, "valueOf", B_VALUE_OF, 0);
    return js_define_value(vm, bp, vm->sym[JS_SYM_TO_STRING_TAG], lib_str(vm, "BigInt"), JS_P_CONFIGURABLE);
}
