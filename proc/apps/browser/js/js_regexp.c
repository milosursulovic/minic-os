// Regular expression pattern checker: ECMA-262 22.2.1 (the pattern grammar
// and its early errors) with Annex B.1.2 for patterns without u or v, the v
// flag's class set expressions, duplicate named groups (only in different
// alternatives) and modifiers. The pattern is UTF-16 as the RegExp
// constructor sees it; with u or v surrogate pairs read as one code point.

#include "js.h"

#define RE_MAX_DEPTH 512

typedef struct {
    uint32_t start, len;  // in names_cp
    uint32_t hash;
    uint32_t visible;     // declarations of it currently visible
} re_name;

typedef struct {
    uint32_t name;  // index into names
    bool visible;
} re_decl;

typedef struct {
    const uint16_t* s;
    uint32_t len, i;
    bool u, v, named;
    uint32_t ngroups;
    uint32_t depth;
    const char* err;
    hbuf names_cp;  // uint32 code points of every distinct name
    hbuf names;     // re_name
    hbuf decls;     // re_decl
    hbuf refs;      // uint32 pairs: start, len in names_cp (temporary copies)
    hbuf name_tab;  // uint32 index+1 hash table over names
} re_state;

static void fail(re_state* r, const char* e) {
    if (!r->err) r->err = e;
    r->i = r->len;
}

static bool more(re_state* r) {
    return !r->err && r->i < r->len;
}

static uint32_t at(re_state* r, uint32_t k) {
    return r->i + k < r->len ? r->s[r->i + k] : 0xFFFFFFFF;
}

// The character at r->i: a code point in Unicode mode, a code unit otherwise.
static uint32_t peek_cp(re_state* r, uint32_t* n) {
    uint32_t c = at(r, 0);
    *n = 1;
    if (r->u && c >= 0xD800 && c <= 0xDBFF) {
        uint32_t d = at(r, 1);
        if (d >= 0xDC00 && d <= 0xDFFF) {
            *n = 2;
            return 0x10000 + ((c - 0xD800) << 10) + (d - 0xDC00);
        }
    }
    return c;
}

static int hexv(uint32_t c) {
    if (c >= '0' && c <= '9') return (int) (c - '0');
    if (c >= 'a' && c <= 'f') return (int) (c - 'a' + 10);
    if (c >= 'A' && c <= 'F') return (int) (c - 'A' + 10);
    return -1;
}

static bool is_digit(uint32_t c) {
    return c >= '0' && c <= '9';
}

static bool is_syntax_char(uint32_t c) {
    switch (c) {
    case '^': case '$': case '\\': case '.': case '*': case '+': case '?':
    case '(': case ')': case '[': case ']': case '{': case '}': case '|':
        return true;
    }
    return false;
}

// ---- prescan: capture count and whether any group is named ----

static void prescan(re_state* r) {
    uint32_t class_depth = 0;
    for (uint32_t i = 0; i < r->len; i++) {
        uint16_t c = r->s[i];
        if (c == '\\') {
            i++;
        } else if (c == '[') {
            if (r->v || class_depth == 0) class_depth++;
        } else if (c == ']') {
            if (class_depth) class_depth--;
        } else if (c == '(' && !class_depth) {
            if (i + 1 < r->len && r->s[i + 1] == '?') {
                if (i + 2 < r->len && r->s[i + 2] == '<' && i + 3 < r->len && r->s[i + 3] != '=' && r->s[i + 3] != '!') {
                    r->ngroups++;
                    r->named = true;
                }
            } else {
                r->ngroups++;
            }
        }
    }
}

// ---- escapes shared by atoms and classes ----

// \u escape after the backslash (r->i at 'u'). Unicode mode (or a group
// name) reads \u{...} and joins an escaped surrogate pair. Returns -1 when
// malformed (r->i unchanged).
static int32_t unicode_escape(re_state* r, bool umode) {
    uint32_t save = r->i;
    r->i++;
    if (umode && at(r, 0) == '{') {
        r->i++;
        int32_t v = 0;
        int digits = 0;
        while (hexv(at(r, 0)) >= 0) {
            v = v * 16 + hexv(at(r, 0));
            if (v > 0x10FFFF) {
                r->i = save;
                return -1;
            }
            r->i++;
            digits++;
        }
        if (!digits || at(r, 0) != '}') {
            r->i = save;
            return -1;
        }
        r->i++;
        return v;
    }
    int32_t v = 0;
    for (int k = 0; k < 4; k++) {
        int h = hexv(at(r, 0));
        if (h < 0) {
            r->i = save;
            return -1;
        }
        v = v * 16 + h;
        r->i++;
    }
    if (umode && v >= 0xD800 && v <= 0xDBFF && at(r, 0) == '\\' && at(r, 1) == 'u') {
        uint32_t s2 = r->i;
        int32_t lo = 0;
        bool ok = true;
        r->i += 2;
        for (int k = 0; k < 4; k++) {
            int h = hexv(at(r, 0));
            if (h < 0) {
                ok = false;
                break;
            }
            lo = lo * 16 + h;
            r->i++;
        }
        if (ok && lo >= 0xDC00 && lo <= 0xDFFF) return 0x10000 + ((v - 0xD800) << 10) + (lo - 0xDC00);
        r->i = s2;
    }
    return v;
}

// ---- group names ----

static uint32_t* cps(re_state* r) {
    return (uint32_t*) r->names_cp.p;
}

// Reads a RegExpIdentifierName after `<`, up to and including `>`, appending
// its code points to names_cp; returns false (error set) when invalid.
static bool read_group_name(re_state* r, uint32_t* start, uint32_t* len) {
    *start = r->names_cp.len / 4;
    bool first = true;
    for (;;) {
        if (r->i >= r->len) {
            fail(r, "invalid capture group name");
            return false;
        }
        uint32_t c = at(r, 0);
        if (c == '>' && !first) {
            r->i++;
            break;
        }
        uint32_t cp;
        if (c == '\\') {
            r->i++;
            if (at(r, 0) != 'u') {
                fail(r, "invalid capture group name");
                return false;
            }
            int32_t v = unicode_escape(r, true);
            if (v < 0) {
                fail(r, "invalid capture group name");
                return false;
            }
            cp = (uint32_t) v;
        } else {
            // surrogate pairs join in names whatever the mode
            cp = c;
            r->i++;
            if (c >= 0xD800 && c <= 0xDBFF && at(r, 0) >= 0xDC00 && at(r, 0) <= 0xDFFF) {
                cp = 0x10000 + ((c - 0xD800) << 10) + (at(r, 0) - 0xDC00);
                r->i++;
            }
        }
        bool ok = first ? (cp == '$' || cp == '_' || js_id_start(cp))
                        : (cp == '$' || cp == 0x200C || cp == 0x200D || js_id_continue(cp));
        if (!ok) {
            fail(r, "invalid capture group name");
            return false;
        }
        hbuf_put_u32(&r->names_cp, cp);
        first = false;
    }
    *len = r->names_cp.len / 4 - *start;
    if (r->names_cp.failed) {
        fail(r, "out of memory");
        return false;
    }
    return true;
}

static uint32_t name_hash(const uint32_t* c, uint32_t n) {
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < n; i++) h = (h ^ c[i]) * 16777619u;
    return h;
}

static re_name* names_arr(re_state* r) {
    return (re_name*) r->names.p;
}

// Finds (or with add, adds) the distinct name for the code points at
// names_cp[start..start+len); returns its index or -1.
static int32_t name_index(re_state* r, uint32_t start, uint32_t len, bool add) {
    uint32_t h = name_hash(cps(r) + start, len);
    uint32_t count = r->names.len / sizeof(re_name);
    uint32_t cap = r->name_tab.len / 4;
    if (add && (count + 1) * 2 > cap) {
        uint32_t ncap = cap ? cap * 2 : 64;
        hbuf nt = {0};
        if (!hbuf_reserve(&nt, ncap * 4)) {
            fail(r, "out of memory");
            return -1;
        }
        for (uint32_t k = 0; k < ncap; k++) hbuf_put_u32(&nt, 0);
        for (uint32_t k = 0; k < count; k++) {
            uint32_t j = names_arr(r)[k].hash & (ncap - 1);
            while (HBUF_U32(&nt)[j]) j = (j + 1) & (ncap - 1);
            HBUF_U32(&nt)[j] = k + 1;
        }
        hbuf_free(&r->name_tab);
        r->name_tab = nt;
        cap = ncap;
    }
    if (!cap) return -1;
    uint32_t j = h & (cap - 1);
    for (;;) {
        uint32_t e = HBUF_U32(&r->name_tab)[j];
        if (!e) break;
        re_name* nm = &names_arr(r)[e - 1];
        if (nm->hash == h && nm->len == len) {
            uint32_t k = 0;
            while (k < len && cps(r)[nm->start + k] == cps(r)[start + k]) k++;
            if (k == len) return (int32_t) (e - 1);
        }
        j = (j + 1) & (cap - 1);
    }
    if (!add) return -1;
    re_name nm = {start, len, h, 0};
    if (!hbuf_push(&r->names, &nm, sizeof nm)) {
        fail(r, "out of memory");
        return -1;
    }
    HBUF_U32(&r->name_tab)[j] = count + 1;
    return (int32_t) count;
}

static void declare_name(re_state* r, uint32_t start, uint32_t len) {
    int32_t k = name_index(r, start, len, true);
    if (k < 0) return;
    re_name* nm = &names_arr(r)[k];
    if (nm->visible) {
        fail(r, "duplicate capture group name");
        return;
    }
    nm->visible++;
    re_decl d = {(uint32_t) k, true};
    if (!hbuf_push(&r->decls, &d, sizeof d)) fail(r, "out of memory");
}

// Declarations from index `from` on become (in)visible to what follows.
static void set_visible(re_state* r, uint32_t from, bool vis) {
    re_decl* d = (re_decl*) r->decls.p;
    uint32_t n = r->decls.len / sizeof(re_decl);
    for (uint32_t k = from; k < n; k++) {
        if (d[k].visible == vis) continue;
        d[k].visible = vis;
        if (vis) names_arr(r)[d[k].name].visible++;
        else names_arr(r)[d[k].name].visible--;
    }
}

// ---- property escapes ----

// After \p or \P (r->i at '{'). Returns 1 for a property of strings, 0 for
// a character property, -1 on error.
static int property_escape(re_state* r, bool negated, bool in_neg_class) {
    if (at(r, 0) != '{') {
        fail(r, "invalid property name");
        return -1;
    }
    r->i++;
    char buf[96];
    uint32_t n = 0, eq = 0;
    for (;;) {
        uint32_t c = at(r, 0);
        if (c == '}') break;
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || is_digit(c) || c == '_' || (c == '=' && !eq && n);
        if (!ok || n >= sizeof buf - 4) {
            fail(r, "invalid property name");
            return -1;
        }
        if (c == '=') eq = n + 1;
        buf[n++] = (char) c;
        r->i++;
    }
    r->i++;
    if (!n || eq == n) {
        fail(r, "invalid property name");
        return -1;
    }
    char key[100];
    if (eq) {
        uint32_t nl = eq - 1;
        const char* prefix = 0;
        #define NAME_IS(lit) (nl == sizeof(lit) - 1 && __builtin_memcmp(buf, lit, nl) == 0)
        if (NAME_IS("General_Category") || NAME_IS("gc")) prefix = "gc=";
        else if (NAME_IS("Script") || NAME_IS("sc") || NAME_IS("Script_Extensions") || NAME_IS("scx")) prefix = "sc=";
        #undef NAME_IS
        if (!prefix) {
            fail(r, "invalid property name");
            return -1;
        }
        uint32_t k = 0;
        for (; prefix[k]; k++) key[k] = prefix[k];
        for (uint32_t j = eq; j < n; j++) key[k++] = buf[j];
        int kind = js_uprop_kind(key, k);
        if (kind != (prefix[0] == 'g' ? 2 : 3)) {
            fail(r, "invalid property name");
            return -1;
        }
        return 0;
    }
    int kind = js_uprop_kind(buf, n);
    if (kind == 1) return 0;
    if (kind == 4) {
        if (!r->v || negated || in_neg_class) {
            fail(r, "invalid property name");
            return -1;
        }
        return 1;
    }
    key[0] = 'g', key[1] = 'c', key[2] = '=';
    for (uint32_t j = 0; j < n; j++) key[3 + j] = buf[j];
    if (js_uprop_kind(key, n + 3) == 2) return 0;
    fail(r, "invalid property name");
    return -1;
}

// A CharacterEscape (and the class-only ones) after the backslash, r->i at
// the escape letter. Returns the character value, -2 for a class escape
// (\d, \p{...}: no single value), -3 for a property of strings, -1 on error.
// in_class: inside [...] (\b is backspace, \- allowed with u).
static int32_t char_escape(re_state* r, bool in_class, bool in_neg_class) {
    uint32_t n;
    uint32_t c = peek_cp(r, &n);
    if (r->i >= r->len) {
        fail(r, "\\ at end of pattern");
        return -1;
    }
    switch (c) {
    case 'd': case 'D': case 's': case 'S': case 'w': case 'W':
        r->i++;
        return -2;
    case 'p': case 'P':
        if (r->u) {
            r->i++;
            int k = property_escape(r, c == 'P', in_neg_class);
            if (k < 0) return -1;
            return k ? -3 : -2;
        }
        r->i++;
        return (int32_t) c;
    case 'f': r->i++; return 12;
    case 'n': r->i++; return 10;
    case 'r': r->i++; return 13;
    case 't': r->i++; return 9;
    case 'v': r->i++; return 11;
    case 'b':
        if (in_class) {
            r->i++;
            return 8;
        }
        break;
    case 'c': {
        uint32_t d = at(r, 1);
        if ((d >= 'a' && d <= 'z') || (d >= 'A' && d <= 'Z')) {
            r->i += 2;
            return (int32_t) (d % 32);
        }
        if (!r->u && in_class && (is_digit(d) || d == '_')) {
            r->i += 2;
            return (int32_t) (d % 32);
        }
        if (r->u) {
            fail(r, "invalid unicode escape");
            return -1;
        }
        return '\\';  // the backslash alone; `c` is read next
    }
    case 'x': {
        int h1 = hexv(at(r, 1)), h2 = hexv(at(r, 2));
        if (h1 >= 0 && h2 >= 0) {
            r->i += 3;
            return h1 * 16 + h2;
        }
        if (r->u) {
            fail(r, "invalid escape");
            return -1;
        }
        r->i++;
        return 'x';
    }
    case 'u': {
        int32_t v = unicode_escape(r, r->u);
        if (v >= 0) return v;
        if (r->u) {
            fail(r, "invalid unicode escape");
            return -1;
        }
        r->i++;
        return 'u';
    }
    case '0':
        if (!is_digit(at(r, 1))) {
            r->i++;
            return 0;
        }
        if (r->u) {
            fail(r, "invalid decimal escape");
            return -1;
        }
        break;
    case '-':
        if (in_class && r->u) {
            r->i++;
            return '-';
        }
        break;
    }
    if (r->u) {
        if (is_syntax_char(c) || c == '/') {
            r->i += n;
            return (int32_t) c;
        }
        fail(r, "invalid escape");
        return -1;
    }
    // Annex B: legacy octal, then identity escapes (not `k` with named groups)
    if (c >= '0' && c <= '7') {
        uint32_t v = c - '0';
        r->i++;
        int max = c <= '3' ? 2 : 1;
        for (int k = 0; k < max && at(r, 0) >= '0' && at(r, 0) <= '7'; k++) {
            v = v * 8 + at(r, 0) - '0';
            r->i++;
        }
        return (int32_t) v;
    }
    if (c == 'k' && r->named) {
        fail(r, "invalid named reference");
        return -1;
    }
    r->i += n;
    return (int32_t) c;
}

// ---- classes ----

// One ClassAtom of a non-v class: its value, -2 for a class escape.
static int32_t class_atom(re_state* r, bool neg) {
    uint32_t n;
    uint32_t c = peek_cp(r, &n);
    if (c == '\\') {
        r->i++;
        uint32_t d = at(r, 0);
        if (is_digit(d) && d != '0' && r->u) {
            fail(r, "invalid class escape");
            return -1;
        }
        if (d == 'B' && r->u) {
            fail(r, "invalid class escape");
            return -1;
        }
        if (is_digit(d) && !r->u) {
            // ClassEscape digits are legacy octal (or 8 / 9 themselves)
            if (d >= '8') {
                r->i++;
                return (int32_t) d;
            }
        }
        return char_escape(r, true, neg);
    }
    r->i += n;
    return (int32_t) c;
}

static void class_ranges(re_state* r) {
    bool neg = at(r, 0) == '^';
    if (neg) r->i++;
    for (;;) {
        if (r->err) return;
        if (r->i >= r->len) {
            fail(r, "unterminated character class");
            return;
        }
        if (at(r, 0) == ']') {
            r->i++;
            return;
        }
        int32_t a = class_atom(r, neg);
        if (a == -1) return;
        if (at(r, 0) == '-' && at(r, 1) != ']' && r->i + 1 < r->len) {
            r->i++;
            int32_t b = class_atom(r, neg);
            if (b == -1) return;
            if (a == -2 || b == -2) {
                if (r->u) {
                    fail(r, "invalid character class range");
                    return;
                }
            } else if (a > b) {
                fail(r, "range out of order in character class");
                return;
            }
        }
    }
}

// ---- v-mode class set expressions ----

static bool is_set_syntax(uint32_t c) {
    switch (c) {
    case '(': case ')': case '[': case ']': case '{': case '}': case '/': case '-': case '\\': case '|':
        return true;
    }
    return false;
}

static bool is_reserved_double(re_state* r) {
    uint32_t c = at(r, 0);
    if (c != at(r, 1)) return false;
    switch (c) {
    case '&': case '!': case '#': case '$': case '%': case '*': case '+': case ',': case '.':
    case ':': case ';': case '<': case '=': case '>': case '?': case '@': case '^': case '`': case '~':
        return true;
    }
    return false;
}

static bool is_set_reserved_punct(uint32_t c) {
    switch (c) {
    case '&': case '-': case '!': case '#': case '%': case ',': case ':': case ';':
    case '<': case '=': case '>': case '@': case '`': case '~':
        return true;
    }
    return false;
}

// A ClassSetCharacter: its value, or -1 on error.
static int32_t set_char(re_state* r, bool neg) {
    uint32_t n;
    uint32_t c = peek_cp(r, &n);
    if (c == '\\') {
        r->i++;
        uint32_t d = at(r, 0);
        if (is_set_reserved_punct(d)) {
            r->i++;
            return (int32_t) d;
        }
        if (d == 'b') {
            r->i++;
            return 8;
        }
        int32_t v = char_escape(r, false, neg);
        if (v == -2 || v == -3) {
            fail(r, "invalid set operation in character class");
            return -1;
        }
        return v;
    }
    if (is_set_syntax(c) || is_reserved_double(r)) {
        fail(r, "invalid character in character class");
        return -1;
    }
    r->i += n;
    return (int32_t) c;
}

static int class_set(re_state* r, bool nested_in_neg);

// A ClassSetOperand: returns 1 if it may contain strings, 0 if not, -1 on error.
// single: set when it was a single ClassSetCharacter (*value its value).
static int set_operand(re_state* r, bool neg, bool* single, int32_t* value) {
    *single = false;
    uint32_t c = at(r, 0);
    if (c == '[') {
        r->i++;
        return class_set(r, neg);
    }
    if (c == '\\') {
        uint32_t d = at(r, 1);
        if (d == 'q') {
            r->i += 2;
            if (at(r, 0) != '{') {
                fail(r, "invalid escape");
                return -1;
            }
            r->i++;
            int strings = 0;
            uint32_t count = 0;
            for (;;) {
                if (r->err) return -1;
                if (r->i >= r->len) {
                    fail(r, "unterminated class string");
                    return -1;
                }
                uint32_t e = at(r, 0);
                if (e == '}' || e == '|') {
                    if (count != 1) strings = 1;
                    count = 0;
                    r->i++;
                    if (e == '}') break;
                    continue;
                }
                if (set_char(r, neg) < 0) return -1;
                count++;
            }
            if (strings && neg) {
                fail(r, "negated character class may contain strings");
                return -1;
            }
            return strings;
        }
        if (d == 'd' || d == 'D' || d == 's' || d == 'S' || d == 'w' || d == 'W' || d == 'p' || d == 'P') {
            r->i++;
            int32_t v = char_escape(r, true, neg);
            if (v == -1) return -1;
            return v == -3 ? 1 : 0;
        }
    }
    int32_t v = set_char(r, neg);
    if (v < 0) return -1;
    *single = true;
    *value = v;
    return 0;
}

// The contents of a v-mode class after `[`, through its `]`. Returns 1 if it
// may contain strings, 0 if not, -1 on error.
static int class_set(re_state* r, bool outer_neg) {
    if (++r->depth > RE_MAX_DEPTH) {
        fail(r, "regular expression too deeply nested");
        return -1;
    }
    bool neg = at(r, 0) == '^';
    if (neg) r->i++;
    bool in_neg = neg || outer_neg;
    int result = 0;
    if (at(r, 0) == ']') {
        r->i++;
        r->depth--;
        return 0;
    }
    bool single;
    int32_t v;
    int first = set_operand(r, in_neg, &single, &v);
    if (first < 0) return -1;
    uint32_t c0 = at(r, 0), c1 = at(r, 1);
    if ((c0 == '&' && c1 == '&') || (c0 == '-' && c1 == '-')) {
        // intersection / subtraction
        uint32_t op = c0;
        bool all = first == 1;
        while (at(r, 0) == op && at(r, 1) == op) {
            r->i += 2;
            if (op == '&' && at(r, 0) == '&') {
                fail(r, "invalid set operation in character class");
                return -1;
            }
            int k = set_operand(r, in_neg, &single, &v);
            if (k < 0) return -1;
            if (!k) all = false;
        }
        if (at(r, 0) != ']') {
            fail(r, "invalid set operation in character class");
            return -1;
        }
        result = op == '&' ? all : first;
    } else {
        // union: operands and ranges
        result = first;
        bool prev_single = single;
        int32_t prev = v;
        for (;;) {
            if (r->err) return -1;
            if (r->i >= r->len) {
                fail(r, "unterminated character class");
                return -1;
            }
            uint32_t c = at(r, 0);
            if (c == ']') break;
            if (c == '-' && at(r, 1) != '-') {
                if (!prev_single) {
                    fail(r, "invalid character class range");
                    return -1;
                }
                r->i++;
                int32_t b = set_char(r, in_neg);
                if (b < 0) return -1;
                if (prev > b) {
                    fail(r, "range out of order in character class");
                    return -1;
                }
                prev_single = false;
                continue;
            }
            if ((c == '&' && at(r, 1) == '&') || (c == '-' && at(r, 1) == '-')) {
                fail(r, "invalid set operation in character class");
                return -1;
            }
            int k = set_operand(r, in_neg, &prev_single, &prev);
            if (k < 0) return -1;
            if (k) result = 1;
        }
    }
    r->i++;  // ]
    if (neg && result) {
        fail(r, "negated character class may contain strings");
        return -1;
    }
    r->depth--;
    return result;
}

// ---- the pattern ----

static void disjunction(re_state* r);

// {n}, {n,}, {n,m} at r->i; returns true (and consumes it) if it is one.
static bool braced_quantifier(re_state* r, bool consume) {
    uint32_t j = r->i + 1;
    uint32_t a0 = j;
    while (j < r->len && is_digit(r->s[j])) j++;
    if (j == a0) return false;
    uint32_t a1 = j, b0 = 0, b1 = 0;
    bool comma = false;
    if (j < r->len && r->s[j] == ',') {
        comma = true;
        j++;
        b0 = j;
        while (j < r->len && is_digit(r->s[j])) j++;
        b1 = j;
    }
    if (j >= r->len || r->s[j] != '}') return false;
    if (!consume) return true;
    if (comma && b1 > b0) {
        // n <= m, compared as decimal numbers of any length
        while (a0 < a1 - 1 && r->s[a0] == '0') a0++;
        while (b0 < b1 - 1 && r->s[b0] == '0') b0++;
        int cmp = 0;
        if (a1 - a0 != b1 - b0) cmp = a1 - a0 > b1 - b0 ? 1 : -1;
        else
            for (uint32_t k = 0; k < a1 - a0 && !cmp; k++)
                if (r->s[a0 + k] != r->s[b0 + k]) cmp = r->s[a0 + k] > r->s[b0 + k] ? 1 : -1;
        if (cmp > 0) {
            fail(r, "numbers out of order in {} quantifier");
            return true;
        }
    }
    r->i = j + 1;
    return true;
}

static bool quantifier(re_state* r) {
    uint32_t c = at(r, 0);
    if (c == '*' || c == '+' || c == '?') {
        r->i++;
    } else if (c == '{' && braced_quantifier(r, false)) {
        braced_quantifier(r, true);
    } else {
        return false;
    }
    if (at(r, 0) == '?') r->i++;
    return true;
}

static void group_body(re_state* r) {
    if (++r->depth > RE_MAX_DEPTH) {
        fail(r, "regular expression too deeply nested");
        return;
    }
    disjunction(r);
    r->depth--;
    if (r->err) return;
    if (at(r, 0) != ')') {
        fail(r, "unterminated group");
        return;
    }
    r->i++;
}

static void modifiers(re_state* r) {
    // r->i after "(?"; [ims]* ( - [ims]* )? :
    uint32_t seen = 0, add = 0, rem = 0;
    bool dash = false;
    for (;;) {
        uint32_t c = at(r, 0);
        uint32_t bit = c == 'i' ? 1 : c == 'm' ? 2 : c == 's' ? 4 : 0;
        if (bit) {
            if (seen & bit) {
                fail(r, "repeated flag in modifiers");
                return;
            }
            seen |= bit;
            if (dash) rem++;
            else add++;
            r->i++;
        } else if (c == '-' && !dash) {
            dash = true;
            r->i++;
        } else if (c == ':') {
            r->i++;
            break;
        } else {
            fail(r, "invalid group");
            return;
        }
    }
    if (dash && !add && !rem) {
        fail(r, "invalid group modifiers");
        return;
    }
    group_body(r);
}

static void term(re_state* r) {
    uint32_t c = at(r, 0);
    switch (c) {
    case '^': case '$':
        r->i++;
        if (quantifier(r)) fail(r, "nothing to repeat");
        return;
    case '\\':
        if (at(r, 1) == 'b' || at(r, 1) == 'B') {
            r->i += 2;
            if (quantifier(r)) fail(r, "nothing to repeat");
            return;
        }
        r->i++;
        if (r->i >= r->len) {
            fail(r, "\\ at end of pattern");
            return;
        }
        {
            uint32_t d = at(r, 0);
            if (d >= '1' && d <= '9') {
                // DecimalEscape: a back reference, or (Annex B) octal / identity
                uint32_t j = r->i;
                uint64_t v = 0;
                while (j < r->len && is_digit(r->s[j])) {
                    if (v < 1000000) v = v * 10 + (r->s[j] - '0');
                    j++;
                }
                if (v <= r->ngroups) {
                    r->i = j;
                } else if (r->u) {
                    fail(r, "invalid back reference");
                    return;
                } else {
                    char_escape(r, false, false);
                }
            } else if (d == 'k' && r->named) {
                r->i++;
                if (at(r, 0) != '<') {
                    fail(r, "invalid named reference");
                    return;
                }
                r->i++;
                uint32_t s, n;
                if (!read_group_name(r, &s, &n)) return;
                uint32_t pair[2] = {s, n};
                hbuf_push(&r->refs, pair, sizeof pair);
            } else {
                if (char_escape(r, false, false) == -1) return;
            }
        }
        break;
    case '(':
        if (at(r, 1) == '?') {
            uint32_t d = at(r, 2);
            if (d == '=' || d == '!') {
                r->i += 3;
                group_body(r);
                if (!r->err && r->u && quantifier(r)) fail(r, "invalid quantifier");
                if (r->err) return;
                break;  // Annex B: quantifiable without u
            }
            if (d == '<' && (at(r, 3) == '=' || at(r, 3) == '!')) {
                r->i += 4;
                group_body(r);
                if (!r->err && quantifier(r)) fail(r, "invalid quantifier");
                return;
            }
            if (d == '<') {
                r->i += 3;
                uint32_t s, n;
                if (!read_group_name(r, &s, &n)) return;
                declare_name(r, s, n);
                group_body(r);
                break;
            }
            r->i += 2;
            if (d == ':') {
                r->i++;
                group_body(r);
            } else {
                modifiers(r);
            }
            break;
        }
        r->i++;
        group_body(r);
        break;
    case '.':
        r->i++;
        break;
    case '[':
        r->i++;
        if (r->v) class_set(r, false);
        else class_ranges(r);
        break;
    case '*': case '+': case '?':
        fail(r, "nothing to repeat");
        return;
    case '{':
        if (r->u || braced_quantifier(r, false)) {
            fail(r, r->u ? "lone quantifier brackets" : "nothing to repeat");
            return;
        }
        r->i++;
        break;
    case '}': case ']':
        if (r->u) {
            fail(r, "lone quantifier brackets");
            return;
        }
        r->i++;
        break;
    default: {
        uint32_t n;
        peek_cp(r, &n);
        r->i += n;
    }
    }
    if (!r->err) quantifier(r);
}

static void disjunction(re_state* r) {
    uint32_t first_decl = r->decls.len / sizeof(re_decl);
    for (;;) {
        uint32_t alt_decl = r->decls.len / sizeof(re_decl);
        while (more(r) && at(r, 0) != '|' && at(r, 0) != ')') term(r);
        if (r->err || at(r, 0) != '|') break;
        r->i++;
        set_visible(r, alt_decl, false);
    }
    set_visible(r, first_decl, true);
}

const char* js_regexp_check(const uint16_t* pat, uint32_t len, const uint16_t* flags, uint32_t flen) {
    re_state r = {0};
    uint32_t seen = 0;
    for (uint32_t k = 0; k < flen; k++) {
        const char* all = "dgimsuvy";
        int bit = -1;
        for (int j = 0; all[j]; j++)
            if (flags[k] == (uint16_t) all[j]) bit = j;
        if (bit < 0 || (seen & (1u << bit))) return "invalid regular expression flags";
        seen |= 1u << bit;
    }
    r.u = (seen & (1u << 5)) || (seen & (1u << 6));
    r.v = seen & (1u << 6);
    if ((seen & (1u << 5)) && r.v) return "invalid regular expression flags";
    r.s = pat;
    r.len = len;
    prescan(&r);
    if (r.u) r.named = true;  // Unicode mode always parses with [+NamedCaptureGroups]
    disjunction(&r);
    if (!r.err && r.i < r.len) fail(&r, at(&r, 0) == ')' ? "unmatched ')'" : "unexpected character");
    if (!r.err) {
        uint32_t* refs = (uint32_t*) r.refs.p;
        for (uint32_t k = 0; k + 1 < r.refs.len / 4; k += 2)
            if (name_index(&r, refs[k], refs[k + 1], false) < 0) {
                fail(&r, "invalid named capture referenced");
                break;
            }
    }
    if (!r.err && (r.names_cp.failed || r.names.failed || r.decls.failed || r.refs.failed)) fail(&r, "out of memory");
    hbuf_free(&r.names_cp);
    hbuf_free(&r.names);
    hbuf_free(&r.decls);
    hbuf_free(&r.refs);
    hbuf_free(&r.name_tab);
    return r.err;
}
