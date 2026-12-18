// Regular expression compiler and matcher (ECMA-262 22.2.2, Annex B.1.2).
//
// A pattern js_regexp_check() accepted is compiled to a program of 32-bit
// words (every jump relative, so a piece of code can be moved: quantifiers
// insert their header before the atom, a lookbehind's terms are reversed)
// and run by a backtracking matcher whose choice points live on an explicit
// stack - no C recursion on input, a step budget and a stack limit instead
// of a hang or an overflow on hostile patterns.
//
// Classes are sorted code point ranges built at compile time: \d \s \w, \p{}
// (js_unicode.c), v-mode set operations, and under the i flag the closure
// over case equivalence (simple case folding with u / v, the uppercase
// Canonicalize without), so matching a class is one binary search. Strings
// in v-mode classes (\q{...}) become an alternation, longest first.

#include "js_rt.h"

// ---- program ----
enum {
    R_CHAR,      // c
    R_ANY,
    R_CLASS,     // n, n ranges (lo, hi)
    R_BOL,
    R_EOL,
    R_WORDB,     // F_NEG: \B
    R_BACKREF,   // k, k groups (the first that matched is used)
    R_SPLIT_ST,  // off: try the next instruction, then pc + off
    R_SPLIT_GO,  // off: try pc + off, then the next instruction
    R_JMP,       // off
    R_SAVE,      // capture slot
    R_RESET,     // lo, hi: capture slots set to -1
    R_LOOK,      // off to after its R_LOOK_END; F_NEG
    R_LOOK_END,
    R_CNT0,      // r: reg[r] = 0
    R_LOOP,      // r, min, max, off_exit; F_LAZY
    R_POSSET,    // r: reg[r] = pos
    R_EMPTY,     // p, r, min: fail when pos == reg[p] and reg[r] >= min
    R_INC,       // r
    R_STAR,      // min, max; F_LAZY; a single-character instruction follows
    R_FAIL,
    R_MATCH,
    R_SWITCH,    // n, n pairs (c, off) sorted by c: reads a character (canonicalized
                 // with F_ICASE) and goes on at pc + off of its pair, else fails
};

#define F_BACK (1u << 8)
#define F_ICASE (1u << 9)
#define F_NEG (1u << 10)
#define F_MULTI (1u << 11)
#define F_DOTALL (1u << 12)
#define F_LAZY (1u << 13)
#define F_UNI (1u << 14)
#define OPC(w) ((w) & 0xFF)
#define INF 0xFFFFFFFFu

// header words
enum { H_FLAGS, H_NCAPS, H_NREGS, H_NAMES, H_CODE, H_SIZE };

#define RE_STEP_LIMIT 200000000ull
#define RE_STACK_LIMIT (1u << 24)  // backtrack words (64MB)
// Words of v-mode class strings a pattern may make while compiling (16MB;
// each \p{RGI_Emoji} is ~16.5k): past it "regular expression too large".
#define RE_STR_WORK (1u << 22)

// ---- growable word buffers (JS heap) ----
typedef struct {
    uint32_t* p;
    uint32_t n, cap;
} rbuf;

typedef struct {
    js_vm* vm;
    const uint16_t* s;
    uint32_t len, i;
    bool u, v, named;
    bool icase, multi, dotall;
    uint32_t ngroups;  // capture groups in the pattern
    uint32_t group;    // the next group's number
    uint32_t nregs;
    bool oom;
    const char* err;
    rbuf code;
    rbuf names;      // per group from 1: offset + 1 into nm, or 0
    rbuf nm;         // name records: length, code points
    rbuf tmp;
    uint32_t depth;
    uint64_t strwork;  // words of class strings made (RE_STR_WORK)
} rc;

static bool rb_grow(rc* c, rbuf* b, uint32_t extra) {
    if (b->n + extra <= b->cap) return true;
    uint64_t cap = b->cap ? b->cap : 64;
    while (cap < (uint64_t) b->n + extra) cap *= 2;
    if (cap > (1u << 28)) {
        c->oom = true;
        return false;
    }
    uint32_t* p = (uint32_t*) js_buf_realloc(c->vm, b->p, cap * 4);
    if (!p) {
        c->oom = true;
        return false;
    }
    b->p = p;
    b->cap = (uint32_t) cap;
    return true;
}

static void rb_put(rc* c, rbuf* b, uint32_t w) {
    if (rb_grow(c, b, 1)) b->p[b->n++] = w;
}

static void rb_free(rc* c, rbuf* b) {
    js_buf_free(c->vm, b->p);
    b->p = 0;
    b->n = b->cap = 0;
}

static void emit(rc* c, uint32_t w) {
    rb_put(c, &c->code, w);
}

// Inserts k words at code offset at (the code after it moves up).
static bool insert(rc* c, uint32_t at, const uint32_t* w, uint32_t k) {
    if (!rb_grow(c, &c->code, k)) return false;
    uint32_t* p = c->code.p;
    for (uint32_t j = c->code.n; j > at; j--) p[j - 1 + k] = p[j - 1];
    for (uint32_t j = 0; j < k; j++) p[at + j] = w[j];
    c->code.n += k;
    return true;
}

// ---- pattern reading ----
static uint32_t at(rc* c, uint32_t k) {
    return c->i + k < c->len ? c->s[c->i + k] : 0xFFFFFFFF;
}

static uint32_t peek_cp(rc* c, uint32_t* n) {
    uint32_t x = at(c, 0);
    *n = 1;
    if (c->u && x >= 0xD800 && x <= 0xDBFF) {
        uint32_t d = at(c, 1);
        if (d >= 0xDC00 && d <= 0xDFFF) {
            *n = 2;
            return 0x10000 + ((x - 0xD800) << 10) + (d - 0xDC00);
        }
    }
    return x;
}

static int hexv(uint32_t x) {
    if (x >= '0' && x <= '9') return (int) (x - '0');
    if (x >= 'a' && x <= 'f') return (int) (x - 'a' + 10);
    if (x >= 'A' && x <= 'F') return (int) (x - 'A' + 10);
    return -1;
}

static bool is_digit(uint32_t x) {
    return x >= '0' && x <= '9';
}

static int32_t unicode_escape(rc* c, bool umode) {
    uint32_t save = c->i;
    c->i++;
    if (umode && at(c, 0) == '{') {
        c->i++;
        int32_t v = 0;
        while (hexv(at(c, 0)) >= 0) {
            v = v * 16 + hexv(at(c, 0));
            c->i++;
        }
        c->i++;  // }
        return v;
    }
    int32_t v = 0;
    for (int k = 0; k < 4; k++) {
        int h = hexv(at(c, 0));
        if (h < 0) {
            c->i = save;
            return -1;
        }
        v = v * 16 + h;
        c->i++;
    }
    if (umode && v >= 0xD800 && v <= 0xDBFF && at(c, 0) == '\\' && at(c, 1) == 'u') {
        uint32_t s2 = c->i;
        int32_t lo = 0;
        bool ok = true;
        c->i += 2;
        for (int k = 0; k < 4; k++) {
            int h = hexv(at(c, 0));
            if (h < 0) {
                ok = false;
                break;
            }
            lo = lo * 16 + h;
            c->i++;
        }
        if (ok && lo >= 0xDC00 && lo <= 0xDFFF) return 0x10000 + ((v - 0xD800) << 10) + (lo - 0xDC00);
        c->i = s2;
    }
    return v;
}

// A group name after `<`, through `>`: appended to tmp as code points.
static void read_name(rc* c) {
    c->tmp.n = 0;
    while (c->i < c->len && at(c, 0) != '>') {
        uint32_t x = at(c, 0);
        if (x == '\\') {
            c->i++;
            int32_t v = unicode_escape(c, true);
            rb_put(c, &c->tmp, (uint32_t) (v < 0 ? 0 : v));
            continue;
        }
        c->i++;
        if (x >= 0xD800 && x <= 0xDBFF && at(c, 0) >= 0xDC00 && at(c, 0) <= 0xDFFF) {
            x = 0x10000 + ((x - 0xD800) << 10) + (at(c, 0) - 0xDC00);
            c->i++;
        }
        rb_put(c, &c->tmp, x);
    }
    c->i++;
}

// The first pass: every capture group's name, by group number.
static void collect_names(rc* c) {
    uint32_t class_depth = 0, g = 0;
    for (uint32_t k = 0; k <= c->ngroups; k++) rb_put(c, &c->names, 0);
    for (c->i = 0; c->i < c->len;) {
        uint32_t x = c->s[c->i];
        if (x == '\\') {
            c->i += 2;
            continue;
        }
        if (x == '[') {
            if (c->v || class_depth == 0) class_depth++;
        } else if (x == ']') {
            if (class_depth) class_depth--;
        } else if (x == '(' && !class_depth) {
            if (at(c, 1) == '?') {
                if (at(c, 2) == '<' && at(c, 3) != '=' && at(c, 3) != '!') {
                    g++;
                    c->i += 3;
                    read_name(c);
                    if (c->oom) return;
                    c->names.p[g] = c->nm.n + 1;
                    rb_put(c, &c->nm, c->tmp.n);
                    for (uint32_t k = 0; k < c->tmp.n; k++) rb_put(c, &c->nm, c->tmp.p[k]);
                    continue;
                }
            } else {
                g++;
            }
        }
        c->i++;
    }
    c->i = 0;
}

static bool name_is(rc* c, uint32_t group) {
    uint32_t o = c->names.p[group];
    if (!o) return false;
    const uint32_t* r = c->nm.p + o - 1;
    if (r[0] != c->tmp.n) return false;
    for (uint32_t k = 0; k < r[0]; k++)
        if (r[1 + k] != c->tmp.p[k]) return false;
    return true;
}

// ---- case ----
static uint32_t canon(uint32_t x, bool uni) {
    if (x < 128) {
        if (uni) return x >= 'A' && x <= 'Z' ? x + 32 : x;
        return x >= 'a' && x <= 'z' ? x - 32 : x;
    }
    return js_uc_map(uni ? JS_UC_FOLD : JS_UC_RE_CANON, x);
}

// ---- code point sets: sorted, merged inclusive ranges in an rbuf ----
typedef struct {
    rbuf r;        // pairs
    rbuf strs;     // v mode: strings as length, code points (never one code point:
                   // those are in r)
    bool sorted;
    bool strs_unsorted;  // strs may be out of order or hold duplicates
} cset;

static void cs_free(rc* c, cset* s) {
    rb_free(c, &s->r);
    rb_free(c, &s->strs);
}

static void cs_add(rc* c, cset* s, uint32_t lo, uint32_t hi) {
    if (!rb_grow(c, &s->r, 2)) return;
    s->r.p[s->r.n++] = lo;
    s->r.p[s->r.n++] = hi;
    s->sorted = false;
}

static void sift(uint64_t* a, uint32_t i, uint32_t n) {
    for (;;) {
        uint32_t l = 2 * i + 1, m = i;
        if (l < n && a[l] > a[m]) m = l;
        if (l + 1 < n && a[l + 1] > a[m]) m = l + 1;
        if (m == i) return;
        uint64_t t = a[i];
        a[i] = a[m];
        a[m] = t;
        i = m;
    }
}

static void cs_norm(rc* c, cset* s) {
    if (s->sorted) return;
    uint32_t n = s->r.n / 2;
    if (n > 1) {
        uint64_t* a = (uint64_t*) js_buf_alloc(c->vm, (uint64_t) n * 8);
        if (!a) {
            c->oom = true;
            return;
        }
        for (uint32_t k = 0; k < n; k++) a[k] = ((uint64_t) s->r.p[2 * k] << 32) | s->r.p[2 * k + 1];
        for (uint32_t k = n / 2; k-- > 0;) sift(a, k, n);
        for (uint32_t k = n; k-- > 1;) {
            uint64_t t = a[0];
            a[0] = a[k];
            a[k] = t;
            sift(a, 0, k);
        }
        uint32_t m = 0;
        for (uint32_t k = 0; k < n; k++) {
            uint32_t lo = (uint32_t) (a[k] >> 32), hi = (uint32_t) a[k];
            if (m && lo <= s->r.p[2 * m - 1] + 1) {
                if (hi > s->r.p[2 * m - 1]) s->r.p[2 * m - 1] = hi;
            } else {
                s->r.p[2 * m] = lo;
                s->r.p[2 * m + 1] = hi;
                m++;
            }
        }
        s->r.n = 2 * m;
        js_buf_free(c->vm, a);
    }
    s->sorted = true;
}

static bool cs_has(const uint32_t* r, uint32_t n, uint32_t x) {
    uint32_t lo = 0, hi = n;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (x < r[2 * mid]) hi = mid;
        else if (x > r[2 * mid + 1]) lo = mid + 1;
        else return true;
    }
    return false;
}

static void cs_complement(rc* c, cset* s, uint32_t maxcp) {
    cs_norm(c, s);
    rbuf o = {0};
    uint32_t next = 0;
    for (uint32_t k = 0; k < s->r.n; k += 2) {
        if (s->r.p[k] > maxcp) break;
        if (s->r.p[k] > next) {
            rb_put(c, &o, next);
            rb_put(c, &o, s->r.p[k] - 1);
        }
        next = s->r.p[k + 1] + 1;
    }
    if (next <= maxcp) {
        rb_put(c, &o, next);
        rb_put(c, &o, maxcp);
    }
    rb_free(c, &s->r);
    s->r = o;
    s->sorted = true;
}

// ---- class strings ----
// Accounts for n words of strings made; false (and the error) past RE_STR_WORK.
static bool str_work(rc* c, uint64_t n) {
    c->strwork += n;
    if (c->strwork <= RE_STR_WORK) return true;
    if (!c->err) c->err = "regular expression too large";
    return false;
}

// The k-th code point of the string at offset o, from its end when rev.
static uint32_t str_at(const uint32_t* p, uint32_t o, uint32_t k, bool rev) {
    return p[o + 1 + (rev ? p[o] - 1 - k : k)];
}

static int str_cmp(const uint32_t* p, uint32_t a, uint32_t b, bool rev) {
    uint32_t la = p[a], lb = p[b], n = la < lb ? la : lb;
    for (uint32_t k = 0; k < n; k++) {
        uint32_t x = str_at(p, a, k, rev), y = str_at(p, b, k, rev);
        if (x != y) return x < y ? -1 : 1;
    }
    return la < lb ? -1 : la > lb;
}

// Two strings (length, code points) in the forward order.
static int str_cmp2(const uint32_t* a, const uint32_t* b) {
    uint32_t n = a[0] < b[0] ? a[0] : b[0];
    for (uint32_t k = 1; k <= n; k++)
        if (a[k] != b[k]) return a[k] < b[k] ? -1 : 1;
    return a[0] < b[0] ? -1 : a[0] > b[0];
}

static void str_sift(const uint32_t* p, uint32_t* a, uint32_t i, uint32_t n, bool rev) {
    for (;;) {
        uint32_t l = 2 * i + 1, m = i;
        if (l < n && str_cmp(p, a[l], a[m], rev) > 0) m = l;
        if (l + 1 < n && str_cmp(p, a[l + 1], a[m], rev) > 0) m = l + 1;
        if (m == i) return;
        uint32_t t = a[i];
        a[i] = a[m];
        a[m] = t;
        i = m;
    }
}

// The offsets of s's strings into idx, in order (compared from their ends
// when rev), without duplicates.
static void strs_index(rc* c, const cset* s, bool rev, rbuf* idx) {
    idx->n = 0;
    for (uint32_t k = 0; k < s->strs.n; k += 1 + s->strs.p[k]) rb_put(c, idx, k);
    if (c->oom) return;
    const uint32_t* p = s->strs.p;
    uint32_t* a = idx->p;
    uint32_t n = idx->n;
    for (uint32_t k = n / 2; k-- > 0;) str_sift(p, a, k, n, rev);
    for (uint32_t k = n; k-- > 1;) {
        uint32_t t = a[0];
        a[0] = a[k];
        a[k] = t;
        str_sift(p, a, 0, k, rev);
    }
    uint32_t m = 0;
    for (uint32_t k = 0; k < n; k++)
        if (!m || str_cmp(p, a[m - 1], a[k], rev) != 0) a[m++] = a[k];
    idx->n = m;
}

// Sorts s's strings and drops duplicates.
static void strs_norm(rc* c, cset* s) {
    if (!s->strs_unsorted) return;
    rbuf idx = {0}, o = {0};
    strs_index(c, s, false, &idx);
    for (uint32_t k = 0; k < idx.n && !c->oom; k++) {
        uint32_t off = idx.p[k];
        for (uint32_t e = 0; e <= s->strs.p[off]; e++) rb_put(c, &o, s->strs.p[off + e]);
    }
    rb_free(c, &idx);
    rb_free(c, &s->strs);
    s->strs = o;
    s->strs_unsorted = false;
}

// Appends a string of len code points to s.
static void strs_add(rc* c, cset* s, const uint32_t* cps, uint32_t len) {
    if (!str_work(c, 1 + len) || !rb_grow(c, &s->strs, 1 + len)) return;
    s->strs.p[s->strs.n++] = len;
    for (uint32_t k = 0; k < len; k++) s->strs.p[s->strs.n++] = cps[k];
    s->strs_unsorted = true;
}

// The ranges of a = a & b
static void cs_intersect_ranges(rc* c, cset* a, const cset* b) {
    rbuf o = {0};
    uint32_t i = 0, j = 0;
    while (i < a->r.n && j < b->r.n) {
        uint32_t lo = a->r.p[i] > b->r.p[j] ? a->r.p[i] : b->r.p[j];
        uint32_t hi = a->r.p[i + 1] < b->r.p[j + 1] ? a->r.p[i + 1] : b->r.p[j + 1];
        if (lo <= hi) {
            rb_put(c, &o, lo);
            rb_put(c, &o, hi);
        }
        if (a->r.p[i + 1] < b->r.p[j + 1]) i += 2;
        else j += 2;
    }
    rb_free(c, &a->r);
    a->r = o;
    a->sorted = true;
}

// a = a & b (sets), or a - b
static void cs_combine(rc* c, cset* a, cset* b, bool subtract) {
    cs_norm(c, a);
    cs_norm(c, b);
    if (subtract) {
        cset nb = {0};
        for (uint32_t k = 0; k < b->r.n; k++) rb_put(c, &nb.r, b->r.p[k]);
        nb.sorted = true;
        cs_complement(c, &nb, 0x10FFFF);
        cs_intersect_ranges(c, a, &nb);
        cs_free(c, &nb);
    } else {
        cs_intersect_ranges(c, a, b);
    }
    // strings (sorted): keep those of a that are (not) in b
    if (!a->strs.n) return;
    strs_norm(c, a);
    strs_norm(c, b);
    if (c->oom) return;
    rbuf o = {0};
    const uint32_t *ap = a->strs.p, *bp = b->strs.p;
    uint32_t q = 0;
    for (uint32_t k = 0; k < a->strs.n; k += 1 + ap[k]) {
        // advance q past b's strings below a's string k
        int d = -1;
        while (q < b->strs.n) {
            d = str_cmp2(ap + k, bp + q);
            if (d <= 0) break;
            q += 1 + bp[q];
        }
        bool in_b = q < b->strs.n && d == 0;
        if (in_b != subtract)
            for (uint32_t e = 0; e <= ap[k]; e++) rb_put(c, &o, ap[k + e]);
    }
    rb_free(c, &a->strs);
    a->strs = o;
}

static void cs_union(rc* c, cset* a, cset* b) {
    for (uint32_t k = 0; k < b->r.n; k++) rb_put(c, &a->r, b->r.p[k]);
    if (b->strs.n) {
        if (!str_work(c, b->strs.n)) return;
        for (uint32_t k = 0; k < b->strs.n; k++) rb_put(c, &a->strs, b->strs.p[k]);
        a->strs_unsorted = true;
    }
    a->sorted = false;
}

// Adds every code point case-equivalent to a member (i flag).
static void cs_close(rc* c, cset* s) {
    int table = c->u ? JS_UC_FOLD : JS_UC_RE_CANON;
    cs_norm(c, s);
    if (c->oom) return;
    uint32_t n = s->r.n / 2;
    rbuf keys = {0};
    uint32_t start, count, stride;
    int32_t delta;
    // ASCII letters are not in the run tables' fast path: treat them as pairs too
    for (uint32_t x = 'A'; x <= 'Z'; x++) {
        if (cs_has(s->r.p, n, x) || cs_has(s->r.p, n, x + 32)) rb_put(c, &keys, x);
    }
    for (uint32_t i = 0; js_uc_run(table, i, &start, &count, &stride, &delta); i++) {
        for (uint32_t k = 0; k < count; k++) {
            uint32_t x = start + k * stride, m = (uint32_t) ((int32_t) x + delta);
            if (x < 128) continue;
            if (cs_has(s->r.p, n, x) || cs_has(s->r.p, n, m)) rb_put(c, &keys, m);
        }
    }
    if (!keys.n) {
        rb_free(c, &keys);
        return;
    }
    cset ks = {0};
    for (uint32_t k = 0; k < keys.n; k++) cs_add(c, &ks, keys.p[k], keys.p[k]);
    rb_free(c, &keys);
    cs_norm(c, &ks);
    uint32_t kn = ks.r.n / 2;
    for (uint32_t x = 'A'; x <= 'Z'; x++) {
        if (cs_has(ks.r.p, kn, x)) {
            cs_add(c, s, x, x);
            cs_add(c, s, x + 32, x + 32);
        }
    }
    for (uint32_t i = 0; js_uc_run(table, i, &start, &count, &stride, &delta); i++) {
        for (uint32_t k = 0; k < count; k++) {
            uint32_t x = start + k * stride, m = (uint32_t) ((int32_t) x + delta);
            if (x < 128) continue;
            if (cs_has(ks.r.p, kn, m)) {
                cs_add(c, s, x, x);
                cs_add(c, s, m, m);
            }
        }
    }
    cs_free(c, &ks);
    cs_norm(c, s);
}

static void add_escape_class(rc* c, cset* s, uint32_t letter) {
    cset t = {0};
    switch (letter | 32) {
    case 'd': cs_add(c, &t, '0', '9'); break;
    case 'w':
        cs_add(c, &t, '0', '9');
        cs_add(c, &t, 'A', 'Z');
        cs_add(c, &t, 'a', 'z');
        cs_add(c, &t, '_', '_');
        if (c->u && c->icase) {
            cs_add(c, &t, 0x17F, 0x17F);
            cs_add(c, &t, 0x212A, 0x212A);
        }
        break;
    default:  // s: WhiteSpace and LineTerminator
        cs_add(c, &t, 9, 13);
        cs_add(c, &t, 32, 32);
        cs_add(c, &t, 0xA0, 0xA0);
        cs_add(c, &t, 0x1680, 0x1680);
        cs_add(c, &t, 0x2000, 0x200A);
        cs_add(c, &t, 0x2028, 0x2029);
        cs_add(c, &t, 0x202F, 0x202F);
        cs_add(c, &t, 0x205F, 0x205F);
        cs_add(c, &t, 0x3000, 0x3000);
        cs_add(c, &t, 0xFEFF, 0xFEFF);
    }
    if (letter >= 'A' && letter <= 'Z') cs_complement(c, &t, c->u ? 0x10FFFF : 0xFFFF);
    cs_union(c, s, &t);
    cs_free(c, &t);
}

// \p{...} / \P{...} after the letter (c->i at '{'): its set into s.
static bool add_property(rc* c, cset* s, bool negated) {
    c->i++;
    char buf[100] = {0};
    uint32_t n = 0, eq = 0;
    while (c->i < c->len && at(c, 0) != '}') {
        uint32_t x = at(c, 0);
        if (x == '=' && !eq) eq = n + 1;
        if (n < sizeof buf - 4) buf[n++] = (char) x;
        c->i++;
    }
    c->i++;
    char key[104];
    uint32_t k = 0;
    bool scx = false;
    if (eq) {
        uint32_t nl = eq - 1;
        bool gc = (nl == 16 && __builtin_memcmp(buf, "General_Category", 16) == 0) || (nl == 2 && buf[0] == 'g' && buf[1] == 'c');
        scx = (nl == 17 && __builtin_memcmp(buf, "Script_Extensions", 17) == 0) || (nl == 3 && __builtin_memcmp(buf, "scx", 3) == 0);
        key[k++] = gc ? 'g' : 's';
        key[k++] = 'c';
        key[k++] = '=';
        for (uint32_t j = eq; j < n; j++) key[k++] = buf[j];
    } else if (js_uprop_kind(buf, n) == 1 || js_uprop_kind(buf, n) == 4) {
        for (uint32_t j = 0; j < n; j++) key[k++] = buf[j];
    } else {
        key[k++] = 'g', key[k++] = 'c', key[k++] = '=';
        for (uint32_t j = 0; j < n; j++) key[k++] = buf[j];
    }
    int idx = js_uprop_index(key, k);
    bool strings = idx >= 0 && js_uprop_kind(key, k) == 4;
    if (strings && (negated || !c->v)) {
        c->err = "invalid property name";  // js_regexp_check() refuses these
        return false;
    }
    cset t = {0};
    js_uset_iter it;
    js_uprop_open(idx, scx, &it);
    uint32_t lo, hi;
    while (js_uset_next(&it, &lo, &hi)) cs_add(c, &t, lo, hi);
    t.sorted = true;
    if (strings) {
        js_ustr_iter si;
        js_ustr_open(idx, &si);
        while (js_ustr_next(&si) && !c->err && !c->oom) {
            if (c->icase)
                for (uint32_t e = 0; e < si.len; e++) si.s[e] = canon(si.s[e], true);
            strs_add(c, &t, si.s, si.len);
        }
    }
    // v: MaybeSimpleCaseFolding, then the complement (22.2.2.9). Without v the
    // set stays as it is: emit_set() closes the whole class.
    if (c->icase && c->v) cs_close(c, &t);
    if (negated) cs_complement(c, &t, 0x10FFFF);
    cs_union(c, s, &t);
    cs_free(c, &t);
    return !c->err;
}

// A CharacterEscape (and the class-only ones), c->i after the backslash.
// Returns a character, or -2 when a class escape was added to s.
static int32_t char_escape(rc* c, bool in_class, cset* s) {
    uint32_t n;
    uint32_t x = peek_cp(c, &n);
    switch (x) {
    case 'd': case 'D': case 's': case 'S': case 'w': case 'W':
        c->i++;
        add_escape_class(c, s, x);
        return -2;
    case 'p': case 'P':
        c->i++;
        if (c->u) {
            if (!add_property(c, s, x == 'P')) return -3;
            return -2;
        }
        return (int32_t) x;
    case 'f': c->i++; return 12;
    case 'n': c->i++; return 10;
    case 'r': c->i++; return 13;
    case 't': c->i++; return 9;
    case 'v': c->i++; return 11;
    case 'b':
        if (in_class) {
            c->i++;
            return 8;
        }
        break;
    case 'c': {
        uint32_t d = at(c, 1);
        if ((d >= 'a' && d <= 'z') || (d >= 'A' && d <= 'Z') || (!c->u && in_class && (is_digit(d) || d == '_'))) {
            c->i += 2;
            return (int32_t) (d % 32);
        }
        return '\\';  // the backslash alone; `c` is read next
    }
    case 'x': {
        int h1 = hexv(at(c, 1)), h2 = hexv(at(c, 2));
        if (h1 >= 0 && h2 >= 0) {
            c->i += 3;
            return h1 * 16 + h2;
        }
        c->i++;
        return 'x';
    }
    case 'u': {
        int32_t v = unicode_escape(c, c->u);
        if (v >= 0) return v;
        c->i++;
        return 'u';
    }
    case '0':
        if (!is_digit(at(c, 1)) || c->u) {
            c->i++;
            return 0;
        }
        break;
    case '-':
        if (in_class && c->u) {
            c->i++;
            return '-';
        }
        break;
    }
    if (c->u) {
        c->i += n;
        return (int32_t) x;
    }
    if (x >= '0' && x <= '7') {
        uint32_t v = x - '0';
        c->i++;
        int max = x <= '3' ? 2 : 1;
        for (int k = 0; k < max && at(c, 0) >= '0' && at(c, 0) <= '7'; k++) {
            v = v * 8 + at(c, 0) - '0';
            c->i++;
        }
        return (int32_t) v;
    }
    c->i += n;
    return (int32_t) x;
}

// ---- classes ----
static int32_t class_atom(rc* c, cset* s) {
    uint32_t n;
    uint32_t x = peek_cp(c, &n);
    if (x == '\\') {
        c->i++;
        uint32_t d = at(c, 0);
        if (is_digit(d) && d >= '8' && !c->u) {
            c->i++;
            return (int32_t) d;
        }
        return char_escape(c, true, s);
    }
    c->i += n;
    return (int32_t) x;
}

static void class_ranges(rc* c, cset* s) {
    while (c->i < c->len && at(c, 0) != ']' && !c->err) {
        int32_t a = class_atom(c, s);
        if (a == -3) return;
        if (at(c, 0) == '-' && at(c, 1) != ']' && c->i + 1 < c->len) {
            c->i++;
            int32_t b = class_atom(c, s);
            if (b == -3) return;
            if (a == -2 || b == -2) {
                // Annex B: [\d-a] is \d, -, a
                if (a >= 0) cs_add(c, s, (uint32_t) a, (uint32_t) a);
                if (b >= 0) cs_add(c, s, (uint32_t) b, (uint32_t) b);
                cs_add(c, s, '-', '-');
            } else {
                cs_add(c, s, (uint32_t) a, (uint32_t) b);
            }
        } else if (a >= 0) {
            cs_add(c, s, (uint32_t) a, (uint32_t) a);
        }
    }
    c->i++;  // ]
}

static bool is_set_reserved_punct(uint32_t x) {
    switch (x) {
    case '&': case '-': case '!': case '#': case '%': case ',': case ':': case ';':
    case '<': case '=': case '>': case '@': case '`': case '~':
        return true;
    }
    return false;
}

static int32_t set_char(rc* c) {
    uint32_t n;
    uint32_t x = peek_cp(c, &n);
    if (x == '\\') {
        c->i++;
        uint32_t d = at(c, 0);
        if (is_set_reserved_punct(d)) {
            c->i++;
            return (int32_t) d;
        }
        if (d == 'b') {
            c->i++;
            return 8;
        }
        return char_escape(c, false, 0);
    }
    c->i += n;
    return (int32_t) x;
}

static void class_set(rc* c, cset* out);

// One ClassSetOperand into s; *single = its character when it is one.
static void set_operand(rc* c, cset* s, int32_t* single) {
    *single = -1;
    uint32_t x = at(c, 0);
    if (x == '[') {
        c->i++;
        class_set(c, s);
        return;
    }
    if (x == '\\') {
        uint32_t d = at(c, 1);
        if (d == 'q') {
            c->i += 3;  // \q{
            rbuf one = {0};
            for (;;) {
                uint32_t e = at(c, 0);
                if (e == '}' || e == '|' || c->i >= c->len) {
                    if (one.n == 1) {
                        // a single character is a character
                        cs_add(c, s, one.p[0], one.p[0]);
                    } else {
                        // strings compare canonicalized under i
                        if (c->icase)
                            for (uint32_t k = 0; k < one.n; k++) one.p[k] = canon(one.p[k], true);
                        strs_add(c, s, one.p, one.n);
                    }
                    one.n = 0;
                    c->i++;
                    if (e != '|' || c->err || c->oom) break;
                    continue;
                }
                rb_put(c, &one, (uint32_t) set_char(c));
            }
            rb_free(c, &one);
            return;
        }
        if (d == 'd' || d == 'D' || d == 's' || d == 'S' || d == 'w' || d == 'W' || d == 'p' || d == 'P') {
            c->i++;
            cset t = {0};
            char_escape(c, true, &t);
            if (c->icase) cs_close(c, &t);
            cs_union(c, s, &t);
            cs_free(c, &t);
            return;
        }
    }
    int32_t v = set_char(c);
    *single = v;
}

static void close_into(rc* c, cset* dst, cset* t) {
    if (c->icase) cs_close(c, t);
    cs_union(c, dst, t);
}

// The contents of a v-mode class after `[`, through its `]`.
static void class_set(rc* c, cset* out) {
    bool neg = at(c, 0) == '^';
    if (neg) c->i++;
    cset acc = {0};
    if (at(c, 0) == ']') {
        c->i++;
        if (neg) cs_complement(c, &acc, 0x10FFFF);
        cs_union(c, out, &acc);
        cs_free(c, &acc);
        return;
    }
    int32_t single;
    cset first = {0};
    set_operand(c, &first, &single);
    if (single >= 0) cs_add(c, &first, (uint32_t) single, (uint32_t) single);
    uint32_t c0 = at(c, 0), c1 = at(c, 1);
    if ((c0 == '&' && c1 == '&') || (c0 == '-' && c1 == '-')) {
        if (c->icase) cs_close(c, &first);
        acc = first;
        while (at(c, 0) == c0 && at(c, 1) == c0) {
            c->i += 2;
            cset t = {0};
            set_operand(c, &t, &single);
            if (single >= 0) cs_add(c, &t, (uint32_t) single, (uint32_t) single);
            if (c->icase) cs_close(c, &t);
            cs_combine(c, &acc, &t, c0 == '-');
            cs_free(c, &t);
        }
    } else {
        int32_t prev = single;
        cset cur = {0};
        close_into(c, &acc, &first);
        cs_free(c, &first);
        while (c->i < c->len && at(c, 0) != ']' && !c->err && !c->oom) {
            if (at(c, 0) == '-' && prev >= 0) {
                c->i++;
                int32_t b = set_char(c);
                cset t = {0};
                cs_add(c, &t, (uint32_t) prev, (uint32_t) b);
                close_into(c, &acc, &t);
                cs_free(c, &t);
                prev = -1;
                continue;
            }
            cur.r.n = cur.strs.n = 0;
            set_operand(c, &cur, &prev);
            if (prev >= 0) cs_add(c, &cur, (uint32_t) prev, (uint32_t) prev);
            close_into(c, &acc, &cur);
        }
        cs_free(c, &cur);
    }
    c->i++;  // ]
    if (neg) cs_complement(c, &acc, 0x10FFFF);
    cs_union(c, out, &acc);
    cs_free(c, &acc);
}

// ---- emitting ----
typedef struct {
    bool nullable;
    bool single;       // one character exactly, no captures
    uint32_t cap_lo, cap_hi;  // groups inside: [lo, hi)
} tinfo;

static uint32_t rflags(rc* c, bool back) {
    return (back ? F_BACK : 0) | (c->u ? F_UNI : 0);
}

static void emit_char(rc* c, uint32_t x, bool back) {
    if (c->icase) {
        emit(c, R_CHAR | rflags(c, back) | F_ICASE);
        emit(c, canon(x, c->u));
    } else {
        emit(c, R_CHAR | rflags(c, back));
        emit(c, x);
    }
}

static void emit_jmp_done(rc* c, rbuf* jumps) {
    rb_put(c, jumps, c->code.n);
    emit(c, R_JMP);
    emit(c, 0);
}

// A class. Its strings (2+ code points, or empty) go first, longest first
// (22.2.2.9 CompileAtom), as a trie of their code points in matching order.
// A node is `[split rest]; switch (or char); subtrees; rest:`, rest being
// the end of a string there (at the root: the single code points, then the
// empty string). That is longest first: the branches of a node start with
// different code points, so only a string and its own extensions can both
// match, and the extensions go first. R_SWITCH finds the branch by binary
// search - \p{RGI_Emoji} has ~1000 at its root. The trie is walked with an
// explicit stack: a \q{} string is as long as the pattern.
static void emit_set(rc* c, cset* s, bool neg, bool back, tinfo* ti) {
    cs_norm(c, s);
    if (c->icase && !c->v) cs_close(c, s);
    if (c->oom) return;
    ti->single = s->strs.n == 0;
    ti->nullable = false;
    if (!s->strs.n) {
        emit(c, R_CLASS | rflags(c, back) | (neg ? F_NEG : 0));
        emit(c, s->r.n / 2);
        for (uint32_t k = 0; k < s->r.n; k++) emit(c, s->r.p[k]);
        return;
    }
    rbuf idx = {0}, stack = {0}, jumps = {0};
    strs_index(c, s, back, &idx);
    const uint32_t* p = s->strs.p;
    uint32_t chf = R_CHAR | rflags(c, back) | (c->icase ? F_ICASE : 0);
    // the empty string sorts first
    bool empty = idx.n && p[idx.p[0]] == 0;
    ti->nullable = empty;
    // frames: lo (next string), hi, depth, accepts here, root, started,
    // split + 1, switch + 1, its next pair
    enum { FL, FH, FD, FA, FR, FST, FS, FW, FI, FN };
    uint32_t root[FN] = {empty ? 1u : 0u, idx.n, 0, 0, 1, 0, 0, 0, 0};
    for (uint32_t k = 0; k < FN; k++) rb_put(c, &stack, root[k]);
    while (stack.n && !c->oom) {
        uint32_t* f = stack.p + stack.n - FN;
        uint32_t d = f[FD];
        if (!f[FST]) {
            f[FST] = 1;
            uint32_t k = 0;
            for (uint32_t j = f[FL]; j < f[FH]; j++)
                if (j == f[FL] || str_at(p, idx.p[j], d, back) != str_at(p, idx.p[j - 1], d, back)) k++;
            // what follows the branches: a string ending here, the root's rest
            // (without branches it just runs: a second path to the same
            // place would double the backtracking at every repetition)
            if (k && (f[FA] || (f[FR] && (s->r.n || empty)))) {
                f[FS] = c->code.n + 1;
                emit(c, R_SPLIT_ST);
                emit(c, 0);
            }
            if (k >= 2) {
                f[FW] = c->code.n + 1;
                emit(c, R_SWITCH | rflags(c, back) | (c->icase ? F_ICASE : 0));
                emit(c, k);
                for (uint32_t j = 0; j < 2 * k; j++) emit(c, 0);
            }
            if (c->oom) break;
        }
        if (f[FL] < f[FH]) {
            uint32_t lo = f[FL], hi = f[FL];
            uint32_t ch = str_at(p, idx.p[lo], d, back);
            while (hi < f[FH] && str_at(p, idx.p[hi], d, back) == ch) hi++;
            f[FL] = hi;
            if (f[FW]) {
                uint32_t sw = f[FW] - 1, j = f[FI]++;
                c->code.p[sw + 2 + 2 * j] = ch;
                c->code.p[sw + 3 + 2 * j] = c->code.n - sw;
            } else {
                emit(c, chf);
                emit(c, ch);
            }
            // the child: strings lo..hi share d + 1 code points; one may end there.
            // Its code never falls through, so the next branch can follow it.
            bool ends = p[idx.p[lo]] == d + 1;
            uint32_t child[FN] = {ends ? lo + 1 : lo, hi, d + 1, ends ? 1u : 0u, 0, 0, 0, 0, 0};
            for (uint32_t k = 0; k < FN; k++) rb_put(c, &stack, child[k]);
            continue;
        }
        if (f[FS]) c->code.p[f[FS] - 1 + 1] = c->code.n - (f[FS] - 1);
        if (f[FR]) {
            if (s->r.n) {
                uint32_t split = c->code.n;
                if (empty) {
                    emit(c, R_SPLIT_ST);
                    emit(c, 0);
                }
                emit(c, R_CLASS | rflags(c, back) | (neg ? F_NEG : 0));
                emit(c, s->r.n / 2);
                for (uint32_t k = 0; k < s->r.n; k++) emit(c, s->r.p[k]);
                if (empty) {
                    emit_jmp_done(c, &jumps);
                    if (!c->oom) c->code.p[split + 1] = c->code.n - split;
                }
            } else if (!empty) {
                emit(c, R_FAIL);
            }
            // the empty string falls through to the end
        } else if (f[FA]) {
            emit_jmp_done(c, &jumps);
        }
        stack.n -= FN;
    }
    for (uint32_t k = 0; k < jumps.n && !c->oom; k++) c->code.p[jumps.p[k] + 1] = c->code.n - jumps.p[k];
    rb_free(c, &jumps);
    rb_free(c, &stack);
    rb_free(c, &idx);
}

static void disjunction(rc* c, bool back, tinfo* ti);

// Quantifier after the atom at code[a..]: wraps it.
static void quantify(rc* c, uint32_t a, tinfo* ti, uint32_t min, uint32_t max, bool lazy) {
    if (max == 0) {
        c->code.n = a;
        ti->nullable = true;
        ti->single = false;
        return;
    }
    if (min == 1 && max == 1) return;
    bool caps = ti->cap_lo < ti->cap_hi;
    uint32_t reset[3] = {R_RESET, 2 * ti->cap_lo, 2 * ti->cap_hi};
    uint32_t lz = lazy ? F_LAZY : 0;
    if (ti->single) {
        uint32_t h[3] = {R_STAR | lz, min, max};
        insert(c, a, h, 3);
    } else if (!ti->nullable && min == 0 && max == INF) {
        // L: split exit; [reset]; A; jmp L; exit:
        uint32_t hn = caps ? 5 : 2;
        uint32_t h[5] = {lazy ? R_SPLIT_GO : R_SPLIT_ST, 0, reset[0], reset[1], reset[2]};
        if (!insert(c, a, h, hn)) return;
        emit(c, R_JMP);
        emit(c, (uint32_t) -(int32_t) (c->code.n - 1 - a));
        if (!c->oom) c->code.p[a + 1] = c->code.n - a;
    } else if (!ti->nullable && min == 1 && max == INF) {
        // L: [reset]; A; split L
        if (caps && !insert(c, a, reset, 3)) return;
        emit(c, lazy ? R_SPLIT_ST : R_SPLIT_GO);
        emit(c, (uint32_t) -(int32_t) (c->code.n - 1 - a));
    } else if (!ti->nullable && min == 0 && max == 1) {
        uint32_t hn = caps ? 5 : 2;
        uint32_t h[5] = {lazy ? R_SPLIT_GO : R_SPLIT_ST, 0, reset[0], reset[1], reset[2]};
        if (!insert(c, a, h, hn)) return;
        if (!c->oom) c->code.p[a + 1] = c->code.n - a;
    } else {
        uint32_t r = c->nregs++, p = 0;
        if (ti->nullable) p = c->nregs++;
        // cnt0 r; L: loop r min max exit; [posset p]; [reset]; A; [empty p r min]; inc r; jmp L; exit:
        uint32_t h[12];
        uint32_t hn = 0;
        h[hn++] = R_CNT0;
        h[hn++] = r;
        h[hn++] = R_LOOP | lz;
        h[hn++] = r;
        h[hn++] = min;
        h[hn++] = max;
        h[hn++] = 0;
        if (ti->nullable) {
            h[hn++] = R_POSSET;
            h[hn++] = p;
        }
        if (caps) {
            h[hn++] = reset[0];
            h[hn++] = reset[1];
            h[hn++] = reset[2];
        }
        if (!insert(c, a, h, hn)) return;
        if (ti->nullable) {
            emit(c, R_EMPTY);
            emit(c, p);
            emit(c, r);
            emit(c, min);
        }
        emit(c, R_INC);
        emit(c, r);
        uint32_t loop = a + 2;
        emit(c, R_JMP);
        emit(c, (uint32_t) -(int32_t) (c->code.n - 1 - loop));
        if (!c->oom) c->code.p[loop + 4] = c->code.n - loop;
    }
    ti->single = false;
    if (min == 0) ti->nullable = true;
}

static bool parse_quantifier(rc* c, uint32_t* min, uint32_t* max, bool* lazy) {
    uint32_t x = at(c, 0);
    if (x == '*') *min = 0, *max = INF, c->i++;
    else if (x == '+') *min = 1, *max = INF, c->i++;
    else if (x == '?') *min = 0, *max = 1, c->i++;
    else if (x == '{') {
        uint32_t j = c->i + 1;
        uint64_t a = 0, b = 0;
        uint32_t a0 = j;
        while (j < c->len && is_digit(c->s[j])) {
            a = a * 10 + (c->s[j] - '0');
            if (a > INF) a = INF;
            j++;
        }
        if (j == a0) return false;
        b = a;
        if (j < c->len && c->s[j] == ',') {
            j++;
            uint32_t b0 = j;
            b = 0;
            while (j < c->len && is_digit(c->s[j])) {
                b = b * 10 + (c->s[j] - '0');
                if (b > INF) b = INF;
                j++;
            }
            if (j == b0) b = INF;
        }
        if (j >= c->len || c->s[j] != '}') return false;
        c->i = j + 1;
        *min = (uint32_t) a;
        *max = (uint32_t) b;
    } else {
        return false;
    }
    *lazy = at(c, 0) == '?';
    if (*lazy) c->i++;
    return true;
}

// One term at the end of the code; returns false at the end of an alternative.
static bool term(rc* c, bool back, tinfo* ti) {
    uint32_t a = c->code.n;
    ti->nullable = false;
    ti->single = false;
    ti->cap_lo = ti->cap_hi = c->group;
    uint32_t x = at(c, 0);
    bool quantifiable = true;
    switch (x) {
    case '^': case '$':
        c->i++;
        emit(c, (x == '^' ? R_BOL : R_EOL) | (c->multi ? F_MULTI : 0));
        ti->nullable = true;
        return true;
    case '\\': {
        uint32_t d = at(c, 1);
        if (d == 'b' || d == 'B') {
            c->i += 2;
            emit(c, R_WORDB | (d == 'B' ? F_NEG : 0) | (c->u && c->icase ? F_ICASE : 0));
            ti->nullable = true;
            return true;
        }
        c->i++;
        if (d >= '1' && d <= '9') {
            uint32_t j = c->i;
            uint64_t v = 0;
            while (j < c->len && is_digit(c->s[j])) {
                if (v < 1000000) v = v * 10 + (c->s[j] - '0');
                j++;
            }
            if (v <= c->ngroups) {
                c->i = j;
                emit(c, R_BACKREF | rflags(c, back) | (c->icase ? F_ICASE : 0));
                emit(c, 1);
                emit(c, (uint32_t) v);
                ti->nullable = true;
                break;
            }
        } else if (d == 'k' && c->named) {
            c->i += 2;
            read_name(c);
            uint32_t at0 = c->code.n;
            emit(c, R_BACKREF | rflags(c, back) | (c->icase ? F_ICASE : 0));
            emit(c, 0);
            for (uint32_t g = 1; g <= c->ngroups && !c->oom; g++) {
                if (name_is(c, g)) {
                    emit(c, g);
                    if (!c->oom) c->code.p[at0 + 1]++;
                }
            }
            ti->nullable = true;
            break;
        }
        cset s = {0};
        int32_t v = char_escape(c, false, &s);
        if (v == -3) {
            cs_free(c, &s);
            return false;
        }
        if (v == -2) {
            emit_set(c, &s, false, back, ti);
        } else {
            emit_char(c, (uint32_t) v, back);
            ti->single = true;
        }
        cs_free(c, &s);
        break;
    }
    case '(': {
        bool saved_i = c->icase, saved_m = c->multi, saved_s = c->dotall;
        if (++c->depth > 600) {
            c->err = "regular expression too deeply nested";
            return false;
        }
        if (at(c, 1) == '?') {
            uint32_t d = at(c, 2);
            if (d == '=' || d == '!' || (d == '<' && (at(c, 3) == '=' || at(c, 3) == '!'))) {
                bool behind = d == '<';
                bool neg = (behind ? at(c, 3) : d) == '!';
                c->i += behind ? 4 : 3;
                uint32_t look = c->code.n;
                emit(c, R_LOOK | (neg ? F_NEG : 0));
                emit(c, 0);
                tinfo inner;
                uint32_t g0 = c->group;
                disjunction(c, behind, &inner);
                emit(c, R_LOOK_END);
                if (!c->oom) c->code.p[look + 1] = c->code.n - look;
                c->i++;  // )
                ti->cap_lo = g0;
                ti->cap_hi = c->group;
                ti->nullable = true;
                quantifiable = !behind && !c->u;
                c->depth--;
                break;
            }
            if (d == '<') {
                // named group
                c->i += 3;
                while (c->i < c->len && at(c, 0) != '>') c->i++;
                c->i++;
                goto capture;
            }
            if (d == ':') {
                c->i += 3;
            } else {
                // modifiers
                c->i += 2;
                bool dash = false;
                for (;;) {
                    uint32_t f = at(c, 0);
                    if (f == '-') dash = true;
                    else if (f == 'i') c->icase = !dash;
                    else if (f == 'm') c->multi = !dash;
                    else if (f == 's') c->dotall = !dash;
                    else break;
                    c->i++;
                }
                c->i++;  // :
            }
            tinfo inner;
            uint32_t g0 = c->group;
            disjunction(c, back, &inner);
            c->i++;
            *ti = inner;
            ti->single = false;
            ti->cap_lo = g0;
            ti->cap_hi = c->group;
        } else {
            c->i++;
        capture:;
            uint32_t g = c->group++;
            emit(c, R_SAVE);
            emit(c, 2 * g + (back ? 1 : 0));
            tinfo inner;
            disjunction(c, back, &inner);
            emit(c, R_SAVE);
            emit(c, 2 * g + (back ? 0 : 1));
            c->i++;
            ti->nullable = inner.nullable;
            ti->cap_lo = g;
            ti->cap_hi = c->group;
        }
        c->icase = saved_i, c->multi = saved_m, c->dotall = saved_s;
        c->depth--;
        break;
    }
    case '.':
        c->i++;
        emit(c, R_ANY | rflags(c, back) | (c->dotall ? F_DOTALL : 0));
        ti->single = true;
        break;
    case '[': {
        c->i++;
        cset s = {0};
        bool neg = false;
        if (c->v) {
            class_set(c, &s);
            // class_set handled a leading ^ by complement
        } else {
            neg = at(c, 0) == '^';
            if (neg) c->i++;
            class_ranges(c, &s);
        }
        if (c->err) {
            cs_free(c, &s);
            return false;
        }
        emit_set(c, &s, neg, back, ti);
        cs_free(c, &s);
        break;
    }
    default: {
        uint32_t n;
        uint32_t cp = peek_cp(c, &n);
        c->i += n;
        emit_char(c, cp, back);
        ti->single = true;
    }
    }
    uint32_t min, max;
    bool lazy;
    if (quantifiable && parse_quantifier(c, &min, &max, &lazy)) quantify(c, a, ti, min, max, lazy);
    return true;
}

// Reverses the order of the code pieces starting at offs[0..n) (ending at code.n).
static void reverse_pieces(rc* c, const uint32_t* offs, uint32_t n) {
    if (n < 2 || c->oom) return;
    uint32_t start = offs[0], end = c->code.n;
    c->tmp.n = 0;
    if (!rb_grow(c, &c->tmp, end - start)) return;
    for (uint32_t k = start; k < end; k++) c->tmp.p[c->tmp.n++] = c->code.p[k];
    uint32_t w = start;
    for (uint32_t k = n; k-- > 0;) {
        uint32_t s = offs[k] - start, e = (k + 1 < n ? offs[k + 1] : end) - start;
        for (uint32_t q = s; q < e; q++) c->code.p[w++] = c->tmp.p[q];
    }
}

static void alternative(rc* c, bool back, tinfo* ti) {
    ti->nullable = true;
    ti->single = false;
    rbuf offs = {0};
    uint32_t count = 0;
    while (c->i < c->len && at(c, 0) != '|' && at(c, 0) != ')' && !c->err && !c->oom) {
        tinfo t;
        uint32_t start = c->code.n;
        if (!term(c, back, &t)) break;
        if (c->code.n == start) continue;
        if (back) rb_put(c, &offs, start);
        if (!t.nullable) ti->nullable = false;
        count++;
        ti->single = count == 1 && t.single;
    }
    if (back) reverse_pieces(c, offs.p, offs.n);
    rb_free(c, &offs);
}

static void disjunction(rc* c, bool back, tinfo* ti) {
    uint32_t g0 = c->group;
    uint32_t start = c->code.n;
    rbuf jumps = {0};
    alternative(c, back, ti);
    bool nullable = ti->nullable, single = ti->single, alts = false;
    uint32_t alt_start = start;
    while (at(c, 0) == '|' && !c->err && !c->oom) {
        c->i++;
        alts = true;
        // split before the previous alternative, a jump after it
        uint32_t h[2] = {R_SPLIT_ST, 0};
        if (!insert(c, alt_start, h, 2)) break;
        rb_put(c, &jumps, c->code.n);
        emit(c, R_JMP);
        emit(c, 0);
        if (!c->oom) c->code.p[alt_start + 1] = c->code.n - alt_start;
        alt_start = c->code.n;
        tinfo t;
        alternative(c, back, &t);
        if (t.nullable) nullable = true;
    }
    for (uint32_t k = 0; k < jumps.n && !c->oom; k++) c->code.p[jumps.p[k] + 1] = c->code.n - jumps.p[k];
    rb_free(c, &jumps);
    ti->nullable = nullable;
    ti->single = single && !alts;
    ti->cap_lo = g0;
    ti->cap_hi = c->group;
}

int js_re_flags(const uint16_t* f, uint32_t n) {
    int bits = 0;
    for (uint32_t k = 0; k < n; k++) {
        switch (f[k]) {
        case 'g': bits |= JS_RE_G; break;
        case 'i': bits |= JS_RE_I; break;
        case 'm': bits |= JS_RE_M; break;
        case 's': bits |= JS_RE_S; break;
        case 'u': bits |= JS_RE_U; break;
        case 'y': bits |= JS_RE_Y; break;
        case 'd': bits |= JS_RE_D; break;
        case 'v': bits |= JS_RE_V; break;
        }
    }
    return bits;
}

uint32_t* js_re_compile(js_vm* vm, const uint16_t* pat, uint32_t len, int flags, const char** err) {
    rc cc = {0};
    rc* c = &cc;
    c->vm = vm;
    c->s = pat;
    c->len = len;
    c->u = (flags & (JS_RE_U | JS_RE_V)) != 0;
    c->v = (flags & JS_RE_V) != 0;
    c->icase = (flags & JS_RE_I) != 0;
    c->multi = (flags & JS_RE_M) != 0;
    c->dotall = (flags & JS_RE_S) != 0;
    vm->no_gc++;
    // count groups and names, as the checker's prescan
    uint32_t class_depth = 0;
    for (uint32_t i = 0; i < len; i++) {
        uint16_t x = pat[i];
        if (x == '\\') i++;
        else if (x == '[') {
            if (c->v || class_depth == 0) class_depth++;
        } else if (x == ']') {
            if (class_depth) class_depth--;
        } else if (x == '(' && !class_depth) {
            if (i + 1 < len && pat[i + 1] == '?') {
                if (i + 3 < len && pat[i + 2] == '<' && pat[i + 3] != '=' && pat[i + 3] != '!') {
                    c->ngroups++;
                    c->named = true;
                }
            } else {
                c->ngroups++;
            }
        }
    }
    if (c->u) c->named = true;
    collect_names(c);
    c->group = 1;
    for (int k = 0; k < H_SIZE; k++) emit(c, 0);
    // group 0 around the whole pattern
    emit(c, R_SAVE);
    emit(c, 0);
    tinfo ti;
    disjunction(c, false, &ti);
    emit(c, R_SAVE);
    emit(c, 1);
    emit(c, R_MATCH);
    uint32_t* prog = 0;
    if (!c->err && !c->oom) {
        // the names: per group an offset (from the program start) of length + code points, or 0
        uint32_t names = c->code.n;
        for (uint32_t g = 0; g <= c->ngroups; g++) emit(c, 0);
        for (uint32_t g = 1; g <= c->ngroups && !c->oom; g++) {
            uint32_t o = c->names.p[g];
            if (!o) continue;
            c->code.p[names + g] = c->code.n;
            const uint32_t* r = c->nm.p + o - 1;
            for (uint32_t k = 0; k <= r[0]; k++) emit(c, r[k]);
        }
        if (!c->oom) {
            c->code.p[H_FLAGS] = (uint32_t) flags | (c->named && c->nm.n ? 0x10000u : 0);
            c->code.p[H_NCAPS] = c->ngroups + 1;
            c->code.p[H_NREGS] = c->nregs;
            c->code.p[H_NAMES] = names;
            c->code.p[H_CODE] = H_SIZE;
            prog = c->code.p;
            c->code.p = 0;
        }
    }
    if (!prog) *err = c->err ? c->err : "out of memory";
    rb_free(c, &c->code);
    rb_free(c, &c->names);
    rb_free(c, &c->nm);
    rb_free(c, &c->tmp);
    vm->no_gc--;
    return prog;
}

uint32_t js_re_ncaps(const uint32_t* prog) {
    return prog[H_NCAPS];
}

bool js_re_has_names(const uint32_t* prog) {
    return (prog[H_FLAGS] & 0x10000u) != 0;
}

// The name of capture group g (code points), or NULL.
const uint32_t* js_re_group_name(const uint32_t* prog, uint32_t g, uint32_t* len) {
    uint32_t o = prog[prog[H_NAMES] + g];
    if (!o) return 0;
    *len = prog[o];
    return prog + o + 1;
}

// ---- matching ----
enum { BT_ALT, BT_CAP, BT_REG, BT_STAR, BT_LOOK };

typedef struct {
    js_vm* vm;
    const uint32_t* code;
    const uint16_t* s;
    uint32_t len;
    int32_t* caps;
    uint32_t* regs;
    uint32_t* bt;
    uint32_t bn, bcap;
    uint64_t steps;
    int status;  // 0, or -1 when out of memory / budget
} rm;

static bool push(rm* m, uint32_t w0, uint32_t a, uint32_t b, uint32_t d) {
    if (m->bn + 4 > m->bcap) {
        uint32_t cap = m->bcap ? m->bcap * 2 : 1024;
        if (cap > RE_STACK_LIMIT) {
            m->status = -2;
            return false;
        }
        uint32_t* p = (uint32_t*) js_buf_realloc(m->vm, m->bt, (uint64_t) cap * 4);
        if (!p) {
            m->status = -1;
            return false;
        }
        m->bt = p;
        m->bcap = cap;
    }
    uint32_t* e = m->bt + m->bn;
    e[0] = w0, e[1] = a, e[2] = b, e[3] = d;
    m->bn += 4;
    return true;
}

static inline bool is_lt(uint32_t x) {
    return x == 10 || x == 13 || x == 0x2028 || x == 0x2029;
}

// Reads the character after (or with back, before) *pos.
static inline bool rd(rm* m, uint32_t* pos, uint32_t f, uint32_t* out) {
    const uint16_t* s = m->s;
    if (f & F_BACK) {
        uint32_t p = *pos;
        if (!p) return false;
        uint32_t x = s[p - 1];
        if ((f & F_UNI) && x >= 0xDC00 && x <= 0xDFFF && p >= 2 && s[p - 2] >= 0xD800 && s[p - 2] <= 0xDBFF) {
            *out = 0x10000 + ((s[p - 2] - 0xD800u) << 10) + (x - 0xDC00);
            *pos = p - 2;
        } else {
            *out = x;
            *pos = p - 1;
        }
        return true;
    }
    uint32_t p = *pos;
    if (p >= m->len) return false;
    uint32_t x = s[p];
    if ((f & F_UNI) && x >= 0xD800 && x <= 0xDBFF && p + 1 < m->len && s[p + 1] >= 0xDC00 && s[p + 1] <= 0xDFFF) {
        *out = 0x10000 + ((x - 0xD800) << 10) + (s[p + 1] - 0xDC00u);
        *pos = p + 2;
    } else {
        *out = x;
        *pos = p + 1;
    }
    return true;
}

// One single-character instruction at code[pc].
static inline bool match_one(rm* m, uint32_t pc, uint32_t* pos) {
    uint32_t w = m->code[pc];
    uint32_t x;
    uint32_t p = *pos;
    if (!rd(m, &p, w, &x)) return false;
    switch (OPC(w)) {
    case R_CHAR:
        if (w & F_ICASE) {
            if (canon(x, (w & F_UNI) != 0) != m->code[pc + 1]) return false;
        } else if (x != m->code[pc + 1]) {
            return false;
        }
        break;
    case R_ANY:
        if (!(w & F_DOTALL) && is_lt(x)) return false;
        break;
    case R_CLASS:
        if (cs_has(m->code + pc + 2, m->code[pc + 1], x) == ((w & F_NEG) != 0)) return false;
        break;
    default:
        return false;
    }
    *pos = p;
    return true;
}

static uint32_t single_len(const uint32_t* code, uint32_t pc) {
    switch (OPC(code[pc])) {
    case R_CHAR: return 2;
    case R_ANY: return 1;
    default: return 2 + 2 * code[pc + 1];
    }
}

static inline bool is_word(uint32_t x, bool ext) {
    return (x >= 'a' && x <= 'z') || (x >= 'A' && x <= 'Z') || (x >= '0' && x <= '9') || x == '_' ||
           (ext && (x == 0x17F || x == 0x212A));
}

static bool backref(rm* m, uint32_t pc, uint32_t* pos) {
    uint32_t w = m->code[pc], k = m->code[pc + 1];
    int32_t b = -1, e = -1;
    for (uint32_t j = 0; j < k; j++) {
        uint32_t g = m->code[pc + 2 + j];
        if (m->caps[2 * g] >= 0 && m->caps[2 * g + 1] >= 0) {
            b = m->caps[2 * g];
            e = m->caps[2 * g + 1];
            break;
        }
    }
    if (b < 0) return true;
    uint32_t n = (uint32_t) (e - b);
    uint32_t p = *pos;
    if (w & F_BACK) {
        if (p < n) return false;
        p -= n;
    } else if (p + n > m->len) {
        return false;
    }
    if (!(w & F_ICASE)) {
        for (uint32_t j = 0; j < n; j++)
            if (m->s[p + j] != m->s[(uint32_t) b + j]) return false;
    } else {
        uint32_t i1 = (uint32_t) b, i2 = p;
        uint32_t f = w & F_UNI;
        while (i1 < (uint32_t) e) {
            uint32_t x = 0, y = 0;
            uint32_t q1 = i1, q2 = i2;
            rd(m, &q1, f, &x);
            if (!rd(m, &q2, f, &y)) return false;
            if (canon(x, f != 0) != canon(y, f != 0)) return false;
            i1 = q1, i2 = q2;
        }
        if (i2 - p != n) return false;
    }
    *pos = (w & F_BACK) ? p : p + n;
    return true;
}

// Steps one character back over what a forward read from somewhere at or
// before `from` consumed (with back: forward), for STAR's give-back.
static uint32_t step_back(rm* m, uint32_t pos, uint32_t from, uint32_t f) {
    if (f & F_BACK) {
        // the matched characters are before `from`; give back the leftmost one
        if ((f & F_UNI) && pos + 1 < from && m->s[pos] >= 0xD800 && m->s[pos] <= 0xDBFF && m->s[pos + 1] >= 0xDC00 &&
            m->s[pos + 1] <= 0xDFFF)
            return pos + 2;
        return pos + 1;
    }
    if ((f & F_UNI) && pos >= from + 2 && m->s[pos - 1] >= 0xDC00 && m->s[pos - 1] <= 0xDFFF && m->s[pos - 2] >= 0xD800 &&
        m->s[pos - 2] <= 0xDBFF)
        return pos - 2;
    return pos - 1;
}

// Runs the program from start; 1 match, 0 none, < 0 stopped.
static int run(rm* m, uint32_t start) {
    const uint32_t* code = m->code;
    uint32_t pc = code[H_CODE], pos = start;
    uint32_t look = 0xFFFFFFFF;  // the newest active lookaround marker (bt index)
    m->bn = 0;
    for (;;) {
        if (++m->steps > RE_STEP_LIMIT) {
            m->status = -2;
            return -1;
        }
        uint32_t w = code[pc];
        switch (OPC(w)) {
        case R_CHAR: case R_ANY: case R_CLASS:
            if (!match_one(m, pc, &pos)) goto fail;
            pc += single_len(code, pc);
            continue;
        case R_BOL:
            if (pos != 0 && !((w & F_MULTI) && is_lt(m->s[pos - 1]))) goto fail;
            pc++;
            continue;
        case R_EOL:
            if (pos != m->len && !((w & F_MULTI) && is_lt(m->s[pos]))) goto fail;
            pc++;
            continue;
        case R_WORDB: {
            bool ext = (w & F_ICASE) != 0;
            bool a = pos > 0 && is_word(m->s[pos - 1], ext);
            bool b = pos < m->len && is_word(m->s[pos], ext);
            if ((a != b) == ((w & F_NEG) != 0)) goto fail;
            pc++;
            continue;
        }
        case R_BACKREF:
            if (!backref(m, pc, &pos)) goto fail;
            pc += 2 + code[pc + 1];
            continue;
        case R_SPLIT_ST:
            if (!push(m, BT_ALT, pc + code[pc + 1], pos, 0)) return -1;
            pc += 2;
            continue;
        case R_SPLIT_GO:
            if (!push(m, BT_ALT, pc + 2, pos, 0)) return -1;
            pc += code[pc + 1];
            continue;
        case R_JMP:
            pc += code[pc + 1];
            continue;
        case R_SWITCH: {
            uint32_t p = pos, x;
            if (!rd(m, &p, w, &x)) goto fail;
            if (w & F_ICASE) x = canon(x, (w & F_UNI) != 0);
            const uint32_t* t = code + pc + 2;
            uint32_t lo = 0, hi = code[pc + 1];
            while (lo < hi) {
                uint32_t mid = (lo + hi) / 2;
                if (t[2 * mid] < x) lo = mid + 1;
                else hi = mid;
            }
            if (lo >= code[pc + 1] || t[2 * lo] != x) goto fail;
            pos = p;
            pc += t[2 * lo + 1];
            continue;
        }
        case R_SAVE: {
            uint32_t k = code[pc + 1];
            if (!push(m, BT_CAP, k, (uint32_t) m->caps[k], 0)) return -1;
            m->caps[k] = (int32_t) pos;
            pc += 2;
            continue;
        }
        case R_RESET:
            for (uint32_t k = code[pc + 1]; k < code[pc + 2]; k++) {
                if (m->caps[k] < 0) continue;
                if (!push(m, BT_CAP, k, (uint32_t) m->caps[k], 0)) return -1;
                m->caps[k] = -1;
            }
            pc += 3;
            continue;
        case R_LOOK:
            if (!push(m, BT_LOOK | (w & F_NEG), pos, pc + code[pc + 1], look)) return -1;
            look = m->bn - 4;
            pc += 2;
            continue;
        case R_LOOK_END: {
            uint32_t mk = look;
            uint32_t* e = m->bt + mk;
            uint32_t saved_pos = e[1], cont = e[2];
            bool neg = (e[0] & F_NEG) != 0;
            look = e[3];
            if (neg) {
                // the body matched: the lookaround fails; undo it all
                while (m->bn > mk) {
                    m->bn -= 4;
                    uint32_t* t = m->bt + m->bn;
                    if ((t[0] & 0xFF) == BT_CAP) m->caps[t[1]] = (int32_t) t[2];
                    else if ((t[0] & 0xFF) == BT_REG) m->regs[t[1]] = t[2];
                }
                goto fail;
            }
            // positive: atomic - drop its choice points, keep the restores
            uint32_t wi = mk;
            for (uint32_t r = mk + 4; r < m->bn; r += 4) {
                uint32_t tag = m->bt[r] & 0xFF;
                if (tag == BT_CAP || tag == BT_REG) {
                    for (int q = 0; q < 4; q++) m->bt[wi + q] = m->bt[r + q];
                    wi += 4;
                }
            }
            m->bn = wi;
            pos = saved_pos;
            pc = cont;
            continue;
        }
        case R_CNT0: {
            uint32_t r = code[pc + 1];
            if (!push(m, BT_REG, r, m->regs[r], 0)) return -1;
            m->regs[r] = 0;
            pc += 2;
            continue;
        }
        case R_POSSET: {
            uint32_t r = code[pc + 1];
            if (!push(m, BT_REG, r, m->regs[r], 0)) return -1;
            m->regs[r] = pos;
            pc += 2;
            continue;
        }
        case R_INC: {
            uint32_t r = code[pc + 1];
            if (!push(m, BT_REG, r, m->regs[r], 0)) return -1;
            m->regs[r]++;
            pc += 2;
            continue;
        }
        case R_EMPTY:
            if (pos == m->regs[code[pc + 1]] && m->regs[code[pc + 2]] >= code[pc + 3]) goto fail;
            pc += 4;
            continue;
        case R_LOOP: {
            uint32_t cnt = m->regs[code[pc + 1]], min = code[pc + 2], max = code[pc + 3];
            uint32_t body = pc + 5, exit = pc + code[pc + 4];
            if (cnt < min) {
                pc = body;
            } else if (max != INF && cnt >= max) {
                pc = exit;
            } else if (w & F_LAZY) {
                if (!push(m, BT_ALT, body, pos, 0)) return -1;
                pc = exit;
            } else {
                if (!push(m, BT_ALT, exit, pos, 0)) return -1;
                pc = body;
            }
            continue;
        }
        case R_STAR: {
            uint32_t min = code[pc + 1], max = code[pc + 2], one = pc + 3;
            uint32_t next = one + single_len(code, one);
            uint32_t from = pos, count = 0;
            uint32_t lim = (w & F_LAZY) ? min : max;
            while (count < lim) {
                if (!match_one(m, one, &pos)) break;
                count++;
                if ((count & 1023) == 0 && (m->steps += 1024) > RE_STEP_LIMIT) {
                    m->status = -2;
                    return -1;
                }
            }
            if (count < min) goto fail;
            if ((w & F_LAZY) ? count < max : count > min) {
                if (!push(m, BT_STAR | (pc << 8), from, count, pos)) return -1;
            }
            pc = next;
            continue;
        }
        case R_FAIL:
            goto fail;
        case R_MATCH:
            return 1;
        }
    fail:
        for (;;) {
            if (!m->bn) return 0;
            if (++m->steps > RE_STEP_LIMIT) {
                m->status = -2;
                return -1;
            }
            m->bn -= 4;
            uint32_t* e = m->bt + m->bn;
            uint32_t tag = e[0] & 0xFF;
            if (tag == BT_ALT) {
                pc = e[1];
                pos = e[2];
                break;
            }
            if (tag == BT_CAP) {
                m->caps[e[1]] = (int32_t) e[2];
                continue;
            }
            if (tag == BT_REG) {
                m->regs[e[1]] = e[2];
                continue;
            }
            if (tag == BT_LOOK) {
                look = e[3];
                if (e[0] & F_NEG) {
                    pos = e[1];
                    pc = e[2];
                    break;
                }
                continue;
            }
            // BT_STAR
            uint32_t spc = e[0] >> 8, from = e[1], count = e[2], end = e[3];
            uint32_t sw = code[spc], min = code[spc + 1], max = code[spc + 2], one = spc + 3;
            uint32_t next = one + single_len(code, one);
            if (sw & F_LAZY) {
                uint32_t p = end;
                if (count >= max || !match_one(m, one, &p)) continue;
                count++;
                if (count < max && !push(m, BT_STAR | (spc << 8), from, count, p)) return -1;
                pos = p;
            } else {
                if (count <= min) continue;
                count--;
                end = step_back(m, end, from, code[one]);
                if (count > min && !push(m, BT_STAR | (spc << 8), from, count, end)) return -1;
                pos = end;
            }
            pc = next;
            break;
        }
    }
}

int js_re_exec(js_vm* vm, const uint32_t* prog, const uint16_t* s, uint32_t len, uint32_t start, bool sticky,
               int32_t* caps) {
    rm mm = {0};
    rm* m = &mm;
    m->vm = vm;
    m->code = prog;
    m->s = s;
    m->len = len;
    m->caps = caps;
    uint32_t ncaps = prog[H_NCAPS], nregs = prog[H_NREGS];
    bool uni = (prog[H_FLAGS] & (JS_RE_U | JS_RE_V)) != 0;
    vm->no_gc++;
    if (nregs) {
        m->regs = (uint32_t*) js_buf_alloc(vm, (uint64_t) nregs * 4);
        if (!m->regs) {
            vm->no_gc--;
            return js_throw_error(vm, JS_ERR_RANGE, "out of memory");
        }
    }
    for (uint32_t k = 0; k < 2 * ncaps; k++) caps[k] = -1;
    int r = 0;
    for (uint32_t i = start; i <= len;) {
        r = run(m, i);
        if (r != 0) break;
        if (sticky) break;
        if (uni && i + 1 < len && s[i] >= 0xD800 && s[i] <= 0xDBFF && s[i + 1] >= 0xDC00 && s[i + 1] <= 0xDFFF) i += 2;
        else i++;
    }
    vm->steps += m->steps / 64;
    js_buf_free(vm, m->bt);
    js_buf_free(vm, m->regs);
    vm->no_gc--;
    if (r < 0) {
        if (m->status == -1) return js_throw_error(vm, JS_ERR_RANGE, "out of memory");
        return js_throw_error(vm, JS_ERR_RANGE, "Maximum regular expression complexity exceeded");
    }
    return r;
}
