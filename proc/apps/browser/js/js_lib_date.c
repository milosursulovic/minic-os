// Date (ECMAScript 21.4). A time value is ms since the epoch in UTC, kept
// in the object's js_wrapper value. Local time is UTC (LocalTZA 0, no
// daylight saving): the OS clock is UTC, so every getX/setX is the same
// function as getUTCX/setUTCX and every offset prints as +0000.

#include "js_lib.h"

enum {
    D_DATE = NF_DATE, D_NOW, D_PARSE, D_UTC,
    D_TO_PRIM, D_TIME, D_TZ_OFFSET, D_GET_YEAR, D_SET_TIME, D_SET_YEAR,
    // field getters, in dfield order
    D_GET_FULL_YEAR, D_GET_MONTH, D_GET_DATE, D_GET_HOURS, D_GET_MINUTES, D_GET_SECONDS, D_GET_MS, D_GET_DAY,
    // setters: the first field they set, in dfield order
    D_SET_FULL_YEAR, D_SET_MONTH, D_SET_DATE, D_SET_HOURS, D_SET_MINUTES, D_SET_SECONDS, D_SET_MS,
    D_TO_STRING, D_TO_DATE_STRING, D_TO_TIME_STRING, D_TO_ISO, D_TO_UTC, D_TO_JSON,
    D_TO_LOCALE, D_TO_LOCALE_DATE, D_TO_LOCALE_TIME,
};

#define MS_DAY 86400000.0
#define MS_MAX 8.64e15

static bool fin(double d) {
    return d == d && d - d == 0;
}

// ---- time arithmetic (21.4.1) ----

static double day_floor_div(double a, double b) {  // floor(a / b) of integers, exact
    double r = js_fmod(a, b);
    if (r < 0) r += b;
    return (a - r) / b;
}

static double time_in_day(double t) {
    double r = js_fmod(t, MS_DAY);
    return r < 0 ? r + MS_DAY : r;
}

static double day_of(double t) {
    return (t - time_in_day(t)) / MS_DAY;
}

static double days_from_year(double y) {
    return 365 * (y - 1970) + day_floor_div(y - 1969, 4) - day_floor_div(y - 1901, 100) + day_floor_div(y - 1601, 400);
}

static bool leap(double y) {
    return js_fmod(y, 4) == 0 && (js_fmod(y, 100) != 0 || js_fmod(y, 400) == 0);
}

static double year_from_day(double d) {
    double y = js_floor(d / 365.2425) + 1970;
    while (days_from_year(y) > d) y--;
    while (days_from_year(y + 1) <= d) y++;
    return y;
}

static const uint16_t g_cum[13] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334, 365};

static int days_in_month(double y, int m) {
    return g_cum[m + 1] - g_cum[m] + (m == 1 && leap(y));
}

enum { F_YEAR, F_MONTH, F_DATE, F_HOURS, F_MINUTES, F_SECONDS, F_MS, F_DAY, F_COUNT };

// the fields of a finite time value
static void split(double t, double f[F_COUNT]) {
    double tid = time_in_day(t), d = day_of(t);
    double y = year_from_day(d);
    int doy = (int) (d - days_from_year(y)), lp = leap(y);
    int m = 0;
    while (m < 11 && doy >= g_cum[m + 1] + (m + 1 >= 2 ? lp : 0)) m++;
    f[F_YEAR] = y;
    f[F_MONTH] = m;
    f[F_DATE] = doy - g_cum[m] - (m >= 2 ? lp : 0) + 1;
    int64_t ms = (int64_t) tid;
    f[F_HOURS] = (double) (ms / 3600000);
    f[F_MINUTES] = (double) (ms / 60000 % 60);
    f[F_SECONDS] = (double) (ms / 1000 % 60);
    f[F_MS] = (double) (ms % 1000);
    double wd = js_fmod(d + 4, 7);
    f[F_DAY] = wd < 0 ? wd + 7 : wd;
}

static double make_time(double h, double m, double s, double ms) {
    if (!fin(h) || !fin(m) || !fin(s) || !fin(ms)) return 0.0 / 0.0;
    return ((js_trunc(h) * 3600000.0 + js_trunc(m) * 60000.0) + js_trunc(s) * 1000.0) + js_trunc(ms);
}

static double make_day(double y, double m, double dt) {
    if (!fin(y) || !fin(m) || !fin(dt)) return 0.0 / 0.0;
    y = js_trunc(y);
    m = js_trunc(m);
    dt = js_trunc(dt);
    double ym = y + js_floor(m / 12);
    if (!fin(ym) || ym > 1e9 || ym < -1e9) return 0.0 / 0.0;  // far past any time value
    double mn = js_fmod(m, 12);
    if (mn < 0) mn += 12;
    int mi = (int) mn;
    double day = days_from_year(ym) + g_cum[mi] + (mi >= 2 && leap(ym));
    return day + dt - 1;
}

static double make_date(double day, double time) {
    if (!fin(day) || !fin(time)) return 0.0 / 0.0;
    double tv = day * MS_DAY + time;
    return fin(tv) ? tv : 0.0 / 0.0;
}

static double time_clip(double t) {
    if (!fin(t) || t > MS_MAX || t < -MS_MAX) return 0.0 / 0.0;
    return js_trunc(t) + 0.0;  // -0 becomes +0
}

static double now(js_vm* vm) {
    return vm->now ? js_floor(vm->now(vm->now_ctx)) : 0;
}

// ---- formatting ----

static const char g_wd[] = "SunMonTueWedThuFriSat";
static const char g_mon[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
static const char g_mon_full[] = "january\0february\0march\0april\0may\0june\0july\0august\0september\0october\0november\0december";

static char* put_int(char* p, double v, int width) {  // v a non-negative integer
    char tmp[24];
    int n = 0;
    int64_t x = (int64_t) v;
    do {
        tmp[n++] = (char) ('0' + x % 10);
        x /= 10;
    } while (x);
    while (n < width) tmp[n++] = '0';
    while (n) *p++ = tmp[--n];
    return p;
}

static char* put_str(char* p, const char* s, uint32_t n) {
    while (n--) *p++ = *s++;
    return p;
}

static char* put_year(char* p, double y) {
    if (y < 0) {
        *p++ = '-';
        y = -y;
    }
    return put_int(p, y, 4);
}

static char* put_hms(char* p, const double* f) {
    p = put_int(p, f[F_HOURS], 2);
    *p++ = ':';
    p = put_int(p, f[F_MINUTES], 2);
    *p++ = ':';
    return put_int(p, f[F_SECONDS], 2);
}

enum { S_FULL, S_DATE, S_TIME, S_UTC, S_ISO };

static jsv format(js_vm* vm, double t, int kind) {
    char buf[96], *p = buf;
    double f[F_COUNT];
    split(t, f);
    if (kind == S_ISO) {
        double y = f[F_YEAR];
        if (y >= 0 && y <= 9999) {
            p = put_int(p, y, 4);
        } else {
            *p++ = y < 0 ? '-' : '+';
            p = put_int(p, y < 0 ? -y : y, 6);
        }
        *p++ = '-';
        p = put_int(p, f[F_MONTH] + 1, 2);
        *p++ = '-';
        p = put_int(p, f[F_DATE], 2);
        *p++ = 'T';
        p = put_hms(p, f);
        *p++ = '.';
        p = put_int(p, f[F_MS], 3);
        *p++ = 'Z';
    } else if (kind == S_UTC) {
        p = put_str(p, g_wd + 3 * (int) f[F_DAY], 3);
        p = put_str(p, ", ", 2);
        p = put_int(p, f[F_DATE], 2);
        *p++ = ' ';
        p = put_str(p, g_mon + 3 * (int) f[F_MONTH], 3);
        *p++ = ' ';
        p = put_year(p, f[F_YEAR]);
        *p++ = ' ';
        p = put_hms(p, f);
        p = put_str(p, " GMT", 4);
    } else {
        if (kind != S_TIME) {
            p = put_str(p, g_wd + 3 * (int) f[F_DAY], 3);
            *p++ = ' ';
            p = put_str(p, g_mon + 3 * (int) f[F_MONTH], 3);
            *p++ = ' ';
            p = put_int(p, f[F_DATE], 2);
            *p++ = ' ';
            p = put_year(p, f[F_YEAR]);
        }
        if (kind == S_FULL) *p++ = ' ';
        if (kind != S_DATE) {
            p = put_hms(p, f);
            static const char tz[] = " GMT+0000 (Coordinated Universal Time)";
            p = put_str(p, tz, sizeof(tz) - 1);
        }
    }
    *p = 0;
    return lib_str(vm, buf);
}

// ---- parsing (21.4.3.2) ----

typedef struct {
    const uint16_t* u;
    uint32_t n, i;
} scan;

static int peek(scan* s) {
    return s->i < s->n ? s->u[s->i] : -1;
}

static bool is_digit(int c) {
    return c >= '0' && c <= '9';
}

// exactly cnt digits
static bool fixed_digits(scan* s, int cnt, double* out) {
    double v = 0;
    for (int k = 0; k < cnt; k++) {
        int c = peek(s);
        if (!is_digit(c)) return false;
        v = v * 10 + (c - '0');
        s->i++;
    }
    *out = v;
    return true;
}

// The Date Time String Format: YYYY[-MM[-DD]][THH:mm[:ss[.sss]][Z|+HH:mm]],
// the year also +YYYYYY / -YYYYYY. Date-only forms are UTC, date-times
// without an offset local time - both UTC here.
static double parse_iso(const uint16_t* u, uint32_t n) {
    scan s = {u, n, 0};
    double nan = 0.0 / 0.0, y, mo = 1, d = 1, h = 0, mi = 0, sec = 0, ms = 0, off = 0;
    int c = peek(&s);
    if (c == '+' || c == '-') {
        s.i++;
        if (!fixed_digits(&s, 6, &y)) return nan;
        if (c == '-') {
            if (y == 0) return nan;  // -000000
            y = -y;
        }
    } else if (!fixed_digits(&s, 4, &y)) {
        return nan;
    }
    if (peek(&s) == '-') {
        s.i++;
        if (!fixed_digits(&s, 2, &mo)) return nan;
        if (peek(&s) == '-') {
            s.i++;
            if (!fixed_digits(&s, 2, &d)) return nan;
        }
    }
    if (peek(&s) == 'T') {
        s.i++;
        if (!fixed_digits(&s, 2, &h) || peek(&s) != ':') return nan;
        s.i++;
        if (!fixed_digits(&s, 2, &mi)) return nan;
        if (peek(&s) == ':') {
            s.i++;
            if (!fixed_digits(&s, 2, &sec)) return nan;
            if (peek(&s) == '.') {
                s.i++;
                if (!is_digit(peek(&s))) return nan;
                double scale = 100;
                while (is_digit(peek(&s))) {
                    ms += (peek(&s) - '0') * scale;
                    scale /= 10;
                    s.i++;
                }
                ms = js_floor(ms);
            }
        }
        c = peek(&s);
        if (c == 'Z') {
            s.i++;
        } else if (c == '+' || c == '-') {
            double oh, om;
            s.i++;
            if (!fixed_digits(&s, 2, &oh) || peek(&s) != ':') return nan;
            s.i++;
            if (!fixed_digits(&s, 2, &om) || oh > 23 || om > 59) return nan;
            off = (oh * 60 + om) * (c == '-' ? -1 : 1);
        }
    }
    if (s.i != n) return nan;
    if (mo < 1 || mo > 12 || d < 1 || d > days_in_month(y, (int) mo - 1) || h > 24 || mi > 59 || sec > 59) return nan;
    if (h == 24 && (mi || sec || ms)) return nan;
    return time_clip(make_date(make_day(y, mo - 1, d), make_time(h, mi, sec, ms)) - off * 60000);
}

static bool word_is(const char* w, uint32_t len, const char* s) {
    uint32_t k = 0;
    for (; k < len && s[k]; k++)
        if (w[k] != s[k]) return false;
    return k == len && !s[k];
}

// Anything else: the formats toString, toUTCString and the usual
// "Month D, YYYY HH:mm:ss" / "M/D/YYYY" forms, leniently - words
// (months, weekdays, AM/PM, GMT/UTC/Z), numbers, h:m[:s[.ms]], a +hhmm /
// +hh:mm offset after GMT or a time, and parenthesized comments.
static double parse_legacy(const uint16_t* u, uint32_t n) {
    scan s = {u, n, 0};
    double nan = 0.0 / 0.0;
    double nums[3];
    int nnum = 0, numlen[3];
    int month = -1, ampm = 0;
    double h = -1, mi = 0, sec = 0, ms = 0, off = 0, slash_y = -1, slash_d = -1;
    bool have_tz = false;
    while (s.i < n) {
        int c = peek(&s);
        if (c == '(') {
            int depth = 0;
            while (s.i < n) {
                c = peek(&s);
                s.i++;
                if (c == '(') depth++;
                else if (c == ')' && --depth == 0) break;
            }
            continue;
        }
        if (c == ' ' || c == ',' || c == '\t' || c == '\n' || c == '\r') {
            s.i++;
            continue;
        }
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
            char w[16];
            uint32_t len = 0;
            while (s.i < n) {
                c = peek(&s);
                if (c >= 'A' && c <= 'Z') c += 32;
                if (c < 'a' || c > 'z') break;
                if (len < sizeof(w)) w[len] = (char) c;
                len++;
                s.i++;
            }
            if (len > sizeof(w)) return nan;
            if (peek(&s) == '.') s.i++;  // "Feb." etc.
            if (word_is(w, len, "am") || word_is(w, len, "pm")) {
                ampm = w[0] == 'a' ? 1 : 2;
                continue;
            }
            if (word_is(w, len, "gmt") || word_is(w, len, "utc") || word_is(w, len, "ut") || word_is(w, len, "z")) {
                have_tz = true;
                continue;
            }
            if (len == 1 && w[0] == 't') continue;
            bool known = false;
            if (len >= 3) {
                const char* m = g_mon_full;
                for (int k = 0; k < 12 && !known; k++) {
                    uint32_t ml = 0;
                    while (m[ml]) ml++;
                    if (len <= ml) {
                        uint32_t j = 0;
                        while (j < len && w[j] == m[j]) j++;
                        if (j == len) {
                            month = k;
                            known = true;
                        }
                    }
                    m += ml + 1;
                }
                static const char days[] = "sunday\0monday\0tuesday\0wednesday\0thursday\0friday\0saturday";
                const char* d = days;
                for (int k = 0; k < 7 && !known; k++) {
                    uint32_t dl = 0;
                    while (d[dl]) dl++;
                    uint32_t j = 0;
                    while (j < len && j < dl && w[j] == d[j]) j++;
                    if (j == len && len <= dl) known = true;
                    d += dl + 1;
                }
            }
            if (!known) return nan;
            continue;
        }
        if ((c == '+' || c == '-') && s.i + 1 < n && is_digit(s.u[s.i + 1]) && (have_tz || h >= 0)) {
            s.i++;
            uint32_t start = s.i;
            double v = 0;
            while (is_digit(peek(&s)) && s.i - start < 4) v = v * 10 + (s.u[s.i++] - '0');
            uint32_t dl = s.i - start;
            double oh, om = 0;
            if (dl == 4) {
                oh = js_floor(v / 100);
                om = v - oh * 100;
            } else if (dl <= 2) {
                oh = v;
                if (peek(&s) == ':') {
                    s.i++;
                    if (!fixed_digits(&s, 2, &om)) return nan;
                }
            } else {
                return nan;
            }
            off = (oh * 60 + om) * (c == '-' ? -1 : 1);
            have_tz = true;
            continue;
        }
        if (c == '-' || c == '/' || c == '.') {
            s.i++;
            continue;
        }
        if (!is_digit(c)) return nan;
        uint32_t start = s.i;
        double v = 0;
        while (is_digit(peek(&s))) {
            v = v * 10 + (s.u[s.i] - '0');
            s.i++;
            if (s.i - start > 9) return nan;
        }
        int vlen = (int) (s.i - start);
        if (peek(&s) == ':') {
            if (h >= 0) return nan;
            h = v;
            s.i++;
            if (!is_digit(peek(&s))) return nan;
            mi = 0;
            for (int k = 0; k < 2 && is_digit(peek(&s)); k++) mi = mi * 10 + (s.u[s.i++] - '0');
            if (peek(&s) == ':') {
                s.i++;
                if (!fixed_digits(&s, 2, &sec)) return nan;
                if (peek(&s) == '.') {
                    s.i++;
                    double scale = 100;
                    while (is_digit(peek(&s))) {
                        ms += (peek(&s) - '0') * scale;
                        scale /= 10;
                        s.i++;
                    }
                    ms = js_floor(ms);
                }
            }
            continue;
        }
        if (peek(&s) == '/' && month < 0 && slash_d < 0) {  // M/D/Y
            month = (int) v - 1;
            s.i++;
            if (!is_digit(peek(&s))) return nan;
            slash_d = 0;
            while (is_digit(peek(&s))) slash_d = slash_d * 10 + (s.u[s.i++] - '0');
            if (peek(&s) != '/') return nan;
            s.i++;
            if (!is_digit(peek(&s))) return nan;
            slash_y = 0;
            while (is_digit(peek(&s))) slash_y = slash_y * 10 + (s.u[s.i++] - '0');
            if (month < 0 || month > 11) return nan;
            continue;
        }
        if (nnum == 3) return nan;
        numlen[nnum] = vlen;
        nums[nnum++] = v;
    }
    double y = slash_y, d = slash_d;
    for (int k = 0; k < nnum; k++) {
        if (d < 0 && numlen[k] <= 2 && nums[k] >= 1 && nums[k] <= 31 && month >= 0) {
            d = nums[k];
        } else if (y < 0) {
            y = nums[k];
            if (numlen[k] <= 2) y += y < 50 ? 2000 : 1900;
        } else {
            return nan;
        }
    }
    if (month < 0 || y < 0) return nan;
    if (d < 0) d = 1;
    if (d < 1 || d > days_in_month(y, month)) return nan;
    if (h < 0) h = 0;
    if (ampm) {
        if (h > 12) return nan;
        if (h == 12) h = 0;
        if (ampm == 2) h += 12;
    }
    if (h > 24 || mi > 59 || sec > 59) return nan;
    return time_clip(make_date(make_day(y, month, d), make_time(h, mi, sec, ms)) - off * 60000);
}

static double parse_date(jsv str) {
    js_string* s = (js_string*) jsv_ptr(str);
    uint32_t a = 0, b = s->len;
    while (a < b && (s->u[a] == ' ' || s->u[a] == '\t' || s->u[a] == '\n' || s->u[a] == '\r')) a++;
    while (b > a && (s->u[b - 1] == ' ' || s->u[b - 1] == '\t' || s->u[b - 1] == '\n' || s->u[b - 1] == '\r')) b--;
    double t = parse_iso(s->u + a, b - a);
    if (t == t) return t;
    return parse_legacy(s->u + a, b - a);
}

// ---- natives ----

static int this_time(js_vm* vm, jsv t, double* out) {
    if (!jsv_is_obj(t) || OBJ(t)->h.cls != JS_CLASS_DATE) return lib_type_error(vm, "this is not a Date object.");
    *out = jsv_num(((js_wrapper*) OBJ(t))->value);
    return 0;
}

static void set_time(jsv t, double v) {
    ((js_wrapper*) OBJ(t))->value = jsv_from_num(v);
}

// year, month[, date[, hours[, minutes[, seconds[, ms]]]]] as the Date
// constructor and Date.UTC take them
static int time_from_args(js_vm* vm, uint32_t argc, const jsv* argv, double* out) {
    double f[7] = {0, 0, 1, 0, 0, 0, 0};
    for (uint32_t k = 0; k < 7; k++) {
        if (k < argc) {
            if (js_to_number(vm, argv[k], &f[k]) < 0) return -1;
        } else if (k == 0) {
            f[0] = 0.0 / 0.0;
        }
    }
    double y = f[0];
    if (y == y) {
        double yi = js_trunc(y);
        if (yi >= 0 && yi <= 99) y = 1900 + yi;
    }
    *out = time_clip(make_date(make_day(y, f[1], f[2]), make_time(f[3], f[4], f[5], f[6])));
    return 0;
}

static int date_ctor(js_vm* vm, uint32_t argc, const jsv* argv, jsv new_target, jsv* out) {
    if (new_target == JSV_UNDEF) {
        *out = format(vm, now(vm), S_FULL);
        return *out == JSV_UNDEF ? lib_oom(vm) : 0;
    }
    double tv;
    if (argc == 0) {
        tv = now(vm);
    } else if (argc == 1) {
        jsv v = argv[0];
        if (jsv_is_obj(v) && OBJ(v)->h.cls == JS_CLASS_DATE) {
            tv = jsv_num(((js_wrapper*) OBJ(v))->value);
        } else {
            if (js_to_primitive(vm, v, 0, &v) < 0) return -1;
            if (jsv_is_str(v)) tv = parse_date(v);
            else if (js_to_number(vm, v, &tv) < 0) return -1;
        }
        tv = time_clip(tv);
    } else if (time_from_args(vm, argc, argv, &tv) < 0) {
        return -1;
    }
    js_object* p;
    if (js_get_prototype_from_ctor(vm, new_target, JS_PROTO_DATE, &p) < 0) return -1;
    js_wrapper* w = (js_wrapper*) js_obj_new(vm, p, JS_CLASS_DATE, sizeof(js_wrapper));
    if (!w) return lib_oom(vm);
    w->value = jsv_from_num(tv);
    *out = mk_obj(w);
    return 0;
}

// setMilliseconds .. setFullYear: arguments set fields from `first` on
static int setter(js_vm* vm, uint32_t id, jsv this_val, uint32_t argc, const jsv* argv, jsv* out) {
    static const uint8_t maxargs[] = {3, 2, 1, 4, 3, 2, 1};  // by first field
    double t = 0;
    if (this_time(vm, this_val, &t) < 0) return -1;
    int first = (int) (id - D_SET_FULL_YEAR);
    double v[4];
    uint32_t cnt = 1;
    if (js_to_number(vm, ARG(0), &v[0]) < 0) return -1;
    for (uint32_t k = 1; k < maxargs[first] && k < argc; k++, cnt++)
        if (js_to_number(vm, argv[k], &v[k]) < 0) return -1;
    if (t != t) {
        if (id != D_SET_FULL_YEAR) {
            *out = JSV_NAN;
            return 0;
        }
        t = 0;
    }
    double f[F_COUNT];
    split(t, f);
    for (uint32_t k = 0; k < cnt; k++) f[first + (int) k] = v[k];
    t = time_clip(make_date(make_day(f[F_YEAR], f[F_MONTH], f[F_DATE]), make_time(f[F_HOURS], f[F_MINUTES], f[F_SECONDS], f[F_MS])));
    set_time(this_val, t);
    *out = jsv_from_num(t);
    return 0;
}

int js_lib_date_call(js_vm* vm, js_native* f, jsv this_val, uint32_t argc, const jsv* argv, jsv new_target, jsv* out) {
    uint32_t id = f->id;
    double t;
    switch (id) {
    case D_DATE: return date_ctor(vm, argc, argv, new_target, out);
    case D_NOW: *out = jsv_from_num(now(vm)); return 0;
    case D_PARSE: {
        jsv s;
        if (js_to_string(vm, ARG(0), &s) < 0) return -1;
        *out = jsv_from_num(parse_date(s));
        return 0;
    }
    case D_UTC:
        if (time_from_args(vm, argc, argv, &t) < 0) return -1;
        *out = jsv_from_num(t);
        return 0;
    case D_TO_PRIM: {
        if (!jsv_is_obj(this_val)) return lib_type_error(vm, "Date.prototype[Symbol.toPrimitive] called on a non-object");
        jsv h = ARG(0);
        bool str;
        if (jsv_is_str(h) && (js_str_eq(h, JS_A(vm, JS_ATOM_STRING)) || js_str_eq(h, lib_atom(vm, "default")))) str = true;
        else if (jsv_is_str(h) && js_str_eq(h, JS_A(vm, JS_ATOM_NUMBER))) str = false;
        else return lib_type_error(vm, "Invalid hint");
        return js_ordinary_to_primitive(vm, this_val, str, out);
    }
    case D_TO_JSON: {
        jsv o, tv, fn;
        if (js_to_object(vm, this_val, &o) < 0 || js_to_primitive(vm, o, 1, &tv) < 0) return -1;
        if (jsv_is_num(tv) && !fin(jsv_num(tv))) {
            *out = JSV_NULL;
            return 0;
        }
        if (js_get(vm, o, lib_atom(vm, "toISOString"), o, &fn) < 0) return -1;
        if (!js_is_callable(fn)) return lib_type_error(vm, "toISOString is not a function");
        return js_call(vm, fn, o, 0, 0, out);
    }
    }
    if (this_time(vm, this_val, &t) < 0) return -1;
    switch (id) {
    case D_TIME: *out = jsv_from_num(t); return 0;
    case D_TZ_OFFSET: *out = t == t ? jsv_from_num(0) : JSV_NAN; return 0;
    case D_SET_TIME: {
        double v;
        if (js_to_number(vm, ARG(0), &v) < 0) return -1;
        v = time_clip(v);
        set_time(this_val, v);
        *out = jsv_from_num(v);
        return 0;
    }
    case D_SET_YEAR: {  // Annex B
        double y;
        if (js_to_number(vm, ARG(0), &y) < 0) return -1;
        if (y != y) {
            set_time(this_val, y);
            *out = JSV_NAN;
            return 0;
        }
        y = js_trunc(y);
        if (y >= 0 && y <= 99) y += 1900;
        if (t != t) t = 0;
        double fl[F_COUNT];
        split(t, fl);
        t = time_clip(make_date(make_day(y, fl[F_MONTH], fl[F_DATE]), time_in_day(t)));
        set_time(this_val, t);
        *out = jsv_from_num(t);
        return 0;
    }
    }
    if (id >= D_SET_FULL_YEAR && id <= D_SET_MS) return setter(vm, id, this_val, argc, argv, out);
    if ((id >= D_GET_FULL_YEAR && id <= D_GET_DAY) || id == D_GET_YEAR) {
        if (t != t) {
            *out = JSV_NAN;
            return 0;
        }
        double fl[F_COUNT];
        split(t, fl);
        *out = jsv_from_num(id == D_GET_YEAR ? fl[F_YEAR] - 1900 : fl[id - D_GET_FULL_YEAR]);
        return 0;
    }
    if (t != t) {
        if (id == D_TO_ISO) return js_throw_error(vm, JS_ERR_RANGE, "Invalid time value");
        *out = lib_str(vm, "Invalid Date");
        return *out == JSV_UNDEF ? lib_oom(vm) : 0;
    }
    int kind;
    switch (id) {
    case D_TO_DATE_STRING: case D_TO_LOCALE_DATE: kind = S_DATE; break;
    case D_TO_TIME_STRING: case D_TO_LOCALE_TIME: kind = S_TIME; break;
    case D_TO_ISO: kind = S_ISO; break;
    case D_TO_UTC: kind = S_UTC; break;
    default: kind = S_FULL; break;
    }
    *out = format(vm, t, kind);
    return *out == JSV_UNDEF ? lib_oom(vm) : 0;
}

#define FN(target, name, id, len) \
    if (lib_fn(vm, target, name, id, len) == JSV_UNDEF) return false

bool js_lib_date_init(js_vm* vm) {
    js_object* p = js_obj_new(vm, vm->proto[JS_PROTO_OBJECT], JS_CLASS_OBJECT, sizeof(js_object));
    if (!p) return false;
    vm->proto[JS_PROTO_DATE] = p;
    js_object* c = lib_ctor(vm, "Date", D_DATE, 7, JS_PROTO_DATE);
    if (!c) return false;
    FN(c, "now", D_NOW, 0);
    FN(c, "parse", D_PARSE, 1);
    FN(c, "UTC", D_UTC, 7);

    // local time is UTC: getX and getUTCX share an id
    static const char getters[] = "FullYear\0Month\0Date\0Hours\0Minutes\0Seconds\0Milliseconds\0Day";
    static const uint8_t setlen[] = {3, 2, 1, 4, 3, 2, 1};
    const char* n = getters;
    for (uint32_t k = 0; k < 8; k++) {
        char name[32] = "get", uname[32] = "getUTC";
        uint32_t l = 0;
        while (n[l]) {
            name[3 + l] = n[l];
            uname[6 + l] = n[l];
            l++;
        }
        FN(p, name, D_GET_FULL_YEAR + k, 0);
        FN(p, uname, D_GET_FULL_YEAR + k, 0);
        if (k < 7) {
            name[0] = uname[0] = 's';
            FN(p, name, D_SET_FULL_YEAR + k, setlen[k]);
            FN(p, uname, D_SET_FULL_YEAR + k, setlen[k]);
        }
        n += l + 1;
    }
    FN(p, "getTime", D_TIME, 0);
    FN(p, "valueOf", D_TIME, 0);
    FN(p, "getTimezoneOffset", D_TZ_OFFSET, 0);
    FN(p, "getYear", D_GET_YEAR, 0);
    FN(p, "setTime", D_SET_TIME, 1);
    FN(p, "setYear", D_SET_YEAR, 1);
    FN(p, "toString", D_TO_STRING, 0);
    FN(p, "toDateString", D_TO_DATE_STRING, 0);
    FN(p, "toTimeString", D_TO_TIME_STRING, 0);
    FN(p, "toISOString", D_TO_ISO, 0);
    FN(p, "toJSON", D_TO_JSON, 1);
    FN(p, "toLocaleString", D_TO_LOCALE, 0);
    FN(p, "toLocaleDateString", D_TO_LOCALE_DATE, 0);
    FN(p, "toLocaleTimeString", D_TO_LOCALE_TIME, 0);
    jsv utc = lib_fn(vm, p, "toUTCString", D_TO_UTC, 0);
    if (utc == JSV_UNDEF || !lib_val(vm, p, "toGMTString", utc, JS_P_WRITABLE | JS_P_CONFIGURABLE)) return false;
    return lib_fn_key(vm, p, vm->sym[JS_SYM_TO_PRIMITIVE], "[Symbol.toPrimitive]", D_TO_PRIM, 1, JS_P_CONFIGURABLE) != JSV_UNDEF;
}
