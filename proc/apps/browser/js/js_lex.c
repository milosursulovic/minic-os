// The ECMAScript lexer (ECMA-262 12, Annex B.1): white space and comments
// (HTML-like ones in scripts, a hashbang at the start), names with escapes,
// numeric literals with separators, legacy octal and BigInt, strings and
// templates (cooked and raw, UTF-16), punctuators, and regular expression
// literals when the parser asks for one (jl_regexp).

#include "js_int.h"

// Keyword spellings in enum js_kw order (one blob: no pointer tables in ring3 data).
static const char kw_blob[] =
    "await\0break\0case\0catch\0class\0const\0continue\0debugger\0"
    "default\0delete\0do\0else\0enum\0export\0extends\0false\0"
    "finally\0for\0function\0if\0import\0in\0instanceof\0new\0"
    "null\0return\0super\0switch\0this\0throw\0true\0try\0"
    "typeof\0var\0void\0while\0with\0yield\0"
    "let\0static\0implements\0interface\0package\0private\0protected\0public\0"
    "async\0of\0get\0set\0target\0meta\0from\0as\0"
    "arguments\0eval\0constructor\0prototype\0using\0__proto__\0";

void jl_error(js_parser* p, uint32_t pos, const char* msg) {
    if (!p->failed) {
        p->failed = true;
        p->err_pos = pos;
        uint32_t i = 0;
        for (; msg[i] && i < sizeof p->err - 1; i++) p->err[i] = msg[i];
        p->err[i] = 0;
    }
    p->pos = p->len;
    p->tok.type = JT_EOF;
}

void* jl_alloc(js_parser* p, uint64_t n) {
    void* r = arena_alloc(p->mem, n);
    if (!r) jl_error(p, p->pos, "out of memory");
    return r;
}

static uint32_t hash_bytes(const uint8_t* s, uint32_t n) {
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < n; i++) h = (h ^ s[i]) * 16777619u;
    return h;
}

js_atom* jl_atom(js_parser* p, const char* s, uint32_t len) {
    uint32_t h = hash_bytes((const uint8_t*) s, len);
    if (p->atom_count * 2 >= p->atom_cap) {
        uint32_t ncap = p->atom_cap ? p->atom_cap * 2 : 1024;
        js_atom** nt = arena_alloc(p->mem, (uint64_t) ncap * sizeof *nt);
        if (!nt) {
            jl_error(p, p->pos, "out of memory");
            return 0;
        }
        for (uint32_t i = 0; i < p->atom_cap; i++) {
            js_atom* a = p->atoms[i];
            while (a) {
                js_atom* n = a->next;
                a->next = nt[a->hash & (ncap - 1)];
                nt[a->hash & (ncap - 1)] = a;
                a = n;
            }
        }
        p->atoms = nt;
        p->atom_cap = ncap;
    }
    js_atom** slot = &p->atoms[h & (p->atom_cap - 1)];
    for (js_atom* a = *slot; a; a = a->next) {
        if (a->hash == h && a->len == len) {
            uint32_t i = 0;
            while (i < len && a->s[i] == s[i]) i++;
            if (i == len) return a;
        }
    }
    js_atom* a = jl_alloc(p, sizeof(js_atom) + len + 1);
    if (!a) return 0;
    a->hash = h;
    a->len = len;
    for (uint32_t i = 0; i < len; i++) a->s[i] = s[i];
    a->next = *slot;
    *slot = a;
    p->atom_count++;
    return a;
}

js_str* jl_str_ascii(js_parser* p, const char* s) {
    uint32_t n = 0;
    while (s[n]) n++;
    js_str* r = jl_alloc(p, sizeof(js_str) + 2 * (uint64_t) n);
    if (!r) return 0;
    r->len = n;
    for (uint32_t i = 0; i < n; i++) r->u[i] = (uint8_t) s[i];
    return r;
}

void jl_init(js_parser* p) {
    const char* s = kw_blob;
    for (int k = 1; k < JK_COUNT; k++) {
        uint32_t n = 0;
        while (s[n]) n++;
        js_atom* a = jl_atom(p, s, n);
        if (!a) return;
        a->kw = (uint16_t) k;
        p->kw_atoms[k] = a;
        s += n + 1;
    }
    p->line_start = true;
    // A hashbang comment: only at the very start.
    if (p->len >= 2 && p->src[0] == '#' && p->src[1] == '!') {
        uint32_t i = 2;
        while (i < p->len) {
            uint8_t c = p->src[i];
            if (c == '\n' || c == '\r') break;
            if (c == 0xE2 && i + 2 < p->len && p->src[i + 1] == 0x80 && (p->src[i + 2] == 0xA8 || p->src[i + 2] == 0xA9)) break;
            i++;
        }
        p->pos = i;
    }
}

// ---- characters ----

// Decodes the code point at i (U+FFFD for a bad sequence); *n gets its length.
static uint32_t cp_at(js_parser* p, uint32_t i, uint32_t* n) {
    const uint8_t* s = p->src;
    uint32_t len = p->len;
    if (i >= len) {
        *n = 0;
        return 0xFFFFFFFF;
    }
    uint8_t c = s[i];
    if (c < 0x80) {
        *n = 1;
        return c;
    }
    uint32_t need, cp, min;
    if (c >= 0xC2 && c <= 0xDF) need = 1, cp = c & 0x1F, min = 0x80;
    else if (c >= 0xE0 && c <= 0xEF) need = 2, cp = c & 0x0F, min = 0x800;
    else if (c >= 0xF0 && c <= 0xF4) need = 3, cp = c & 0x07, min = 0x10000;
    else {
        *n = 1;
        return 0xFFFD;
    }
    for (uint32_t k = 1; k <= need; k++) {
        if (i + k >= len || (s[i + k] & 0xC0) != 0x80) {
            *n = k;
            return 0xFFFD;
        }
        cp = (cp << 6) | (s[i + k] & 0x3F);
    }
    *n = need + 1;
    if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF && !p->wtf8)) return 0xFFFD;
    return cp;
}

static bool is_lt(uint32_t c) {
    return c == '\n' || c == '\r' || c == 0x2028 || c == 0x2029;
}

static int hexval(uint32_t c) {
    if (c >= '0' && c <= '9') return (int) (c - '0');
    if (c >= 'a' && c <= 'f') return (int) (c - 'a' + 10);
    if (c >= 'A' && c <= 'F') return (int) (c - 'A' + 10);
    return -1;
}

static bool id_start(uint32_t c) {
    return c == '$' || c == '_' || js_id_start(c);
}

static bool id_part(uint32_t c) {
    return c == '$' || c == 0x200C || c == 0x200D || js_id_continue(c);
}

static uint8_t peekb(js_parser* p, uint32_t off) {
    return p->pos + off < p->len ? p->src[p->pos + off] : 0;
}

// ---- white space and comments ----

static bool skip_space(js_parser* p) {
    bool nl = false;
    while (p->pos < p->len) {
        uint8_t c = p->src[p->pos];
        if (c == ' ' || c == '\t' || c == 11 || c == 12) {
            p->pos++;
        } else if (c == '\n' || c == '\r') {
            p->pos++;
            nl = true;
            p->line_start = true;
        } else if (c == '/' && peekb(p, 1) == '/') {
            p->pos += 2;
            goto line_comment;
        } else if (c == '/' && peekb(p, 1) == '*') {
            uint32_t start = p->pos;
            p->pos += 2;
            bool closed = false;
            while (p->pos < p->len) {
                if (p->src[p->pos] == '*' && peekb(p, 1) == '/') {
                    p->pos += 2;
                    closed = true;
                    break;
                }
                uint32_t n;
                uint32_t cp = cp_at(p, p->pos, &n);
                if (is_lt(cp)) {
                    nl = true;
                    p->line_start = true;
                }
                p->pos += n;
            }
            if (!closed) {
                jl_error(p, start, "unterminated comment");
                return nl;
            }
        } else if (!p->module && c == '<' && peekb(p, 1) == '!' && peekb(p, 2) == '-' && peekb(p, 3) == '-') {
            p->pos += 4;
            goto line_comment;
        } else if (!p->module && c == '-' && p->line_start && peekb(p, 1) == '-' && peekb(p, 2) == '>') {
            p->pos += 3;
            goto line_comment;
        } else if (c >= 0x80) {
            uint32_t n;
            uint32_t cp = cp_at(p, p->pos, &n);
            if (cp == 0x2028 || cp == 0x2029) {
                nl = true;
                p->line_start = true;
            } else if (!js_is_space(cp)) {
                break;
            }
            p->pos += n;
        } else {
            break;
        }
        continue;
    line_comment:
        while (p->pos < p->len) {
            uint32_t n;
            uint32_t cp = cp_at(p, p->pos, &n);
            if (is_lt(cp)) break;
            p->pos += n;
        }
    }
    return nl;
}

// ---- names ----

// \uXXXX or \u{X...} at p->pos (just past the backslash is 'u'); returns
// the code point or -1 (an error is not raised here).
static int32_t read_unicode_escape(js_parser* p, uint32_t* i) {
    const uint8_t* s = p->src;
    uint32_t j = *i;
    if (j >= p->len || s[j] != 'u') return -1;
    j++;
    int32_t v = 0;
    if (j < p->len && s[j] == '{') {
        j++;
        int digits = 0;
        while (j < p->len && hexval(s[j]) >= 0) {
            v = v * 16 + hexval(s[j]);
            if (v > 0x10FFFF) return -1;
            j++;
            digits++;
        }
        if (!digits || j >= p->len || s[j] != '}') return -1;
        j++;
    } else {
        for (int k = 0; k < 4; k++) {
            if (j >= p->len || hexval(s[j]) < 0) return -1;
            v = v * 16 + hexval(s[j]);
            j++;
        }
    }
    *i = j;
    return v;
}

static void put_utf8(hbuf* b, uint32_t c) {
    hbuf_put_utf8(b, c);
}

static void lex_name(js_parser* p, uint8_t type) {
    p->sb.len = 0;
    bool first = true;
    while (p->pos < p->len) {
        uint32_t n;
        uint32_t cp = cp_at(p, p->pos, &n);
        if (cp == '\\') {
            uint32_t at = p->pos;
            uint32_t j = p->pos + 1;
            int32_t v = read_unicode_escape(p, &j);
            if (v < 0 || (v >= 0xD800 && v <= 0xDFFF) || !(first ? id_start((uint32_t) v) : id_part((uint32_t) v))) {
                jl_error(p, at, "invalid escape in identifier");
                return;
            }
            p->tok.escaped = true;
            put_utf8(&p->sb, (uint32_t) v);
            p->pos = j;
        } else if (first ? id_start(cp) : id_part(cp)) {
            hbuf_push(&p->sb, p->src + p->pos, n);
            p->pos += n;
        } else {
            break;
        }
        first = false;
    }
    if (p->sb.failed) {
        jl_error(p, p->tok.pos, "out of memory");
        return;
    }
    p->tok.type = type;
    p->tok.atom = jl_atom(p, (const char*) p->sb.p, p->sb.len);
}

// ---- numbers ----

static bool is_digit_in(uint32_t c, int radix) {
    if (radix == 16) return hexval(c) >= 0;
    return c >= '0' && c < (uint32_t) ('0' + radix);
}

// Digits with separators; returns how many digits were read (0: none).
static uint32_t scan_digits(js_parser* p, int radix, bool seps) {
    uint32_t count = 0;
    while (p->pos < p->len) {
        uint8_t c = p->src[p->pos];
        if (c == '_' && seps) {
            if (!count || !is_digit_in(peekb(p, 1), radix)) {
                jl_error(p, p->pos, "invalid numeric separator");
                return count;
            }
            p->pos++;
            continue;
        }
        if (!is_digit_in(c, radix)) break;
        p->pos++;
        count++;
    }
    return count;
}


static void lex_number(js_parser* p) {
    const uint8_t* s = p->src;
    uint32_t start = p->pos;
    bool can_big = true, fraction = false;
    p->tok.type = JT_NUM;
    uint8_t c0 = s[start], c1 = (uint8_t) (peekb(p, 1) | 0x20);
    if (c0 == '0' && (c1 == 'x' || c1 == 'o' || c1 == 'b')) {
        int radix = c1 == 'x' ? 16 : c1 == 'o' ? 8 : 2;
        p->pos += 2;
        if (!scan_digits(p, radix, true)) {
            if (!p->failed) jl_error(p, start, "missing digits in numeric literal");
            return;
        }
    } else if (c0 == '0' && peekb(p, 1) >= '0' && peekb(p, 1) <= '9') {
        // LegacyOctalIntegerLiteral or NonOctalDecimalIntegerLiteral
        bool octal = true;
        p->tok.octal = true;
        can_big = false;
        p->pos++;
        while (p->pos < p->len && s[p->pos] >= '0' && s[p->pos] <= '9') {
            if (s[p->pos] >= '8') octal = false;
            p->pos++;
        }
        if (peekb(p, 0) == '_') {
            jl_error(p, p->pos, "invalid numeric separator");
            return;
        }
        fraction = !octal;
    } else if (c0 == '.') {
        p->pos++;
        scan_digits(p, 10, true);
        can_big = false;
        goto exponent;
    } else {
        if (c0 == '0') {
            p->pos++;
            if (peekb(p, 0) == '_') {
                jl_error(p, p->pos, "invalid numeric separator");
                return;
            }
        } else {
            scan_digits(p, 10, true);
        }
        fraction = true;
    }
    if (fraction) {
        if (peekb(p, 0) == '.') {
            p->pos++;
            can_big = false;
            if (peekb(p, 0) == '_') {
                jl_error(p, p->pos, "invalid numeric separator");
                return;
            }
            scan_digits(p, 10, true);
        }
    exponent:
        if ((peekb(p, 0) | 0x20) == 'e') {
            p->pos++;
            can_big = false;
            if (peekb(p, 0) == '+' || peekb(p, 0) == '-') p->pos++;
            if (!scan_digits(p, 10, true)) {
                if (!p->failed) jl_error(p, start, "missing exponent");
                return;
            }
        }
    }
    if (p->failed) return;
    if (peekb(p, 0) == 'n') {
        if (!can_big) {
            jl_error(p, start, "invalid BigInt literal");
            return;
        }
        p->pos++;
        p->tok.type = JT_BIGINT;
    }
    uint32_t n;
    uint32_t cp = cp_at(p, p->pos, &n);
    if (n && (id_start(cp) || (cp >= '0' && cp <= '9') || cp == '\\'))
        jl_error(p, p->pos, "identifier starts immediately after numeric literal");
}

// ---- strings and templates ----

static void put16(hbuf* b, uint32_t u) {
    uint16_t v = (uint16_t) u;
    hbuf_push(b, &v, 2);
}

static void put_cp16(hbuf* b, uint32_t c) {
    if (c >= 0x10000) {
        c -= 0x10000;
        put16(b, 0xD800 + (c >> 10));
        put16(b, 0xDC00 + (c & 0x3FF));
    } else {
        put16(b, c);
    }
}

static js_str* make_str(js_parser* p, hbuf* b) {
    if (b->failed) {
        jl_error(p, p->tok.pos, "out of memory");
        return 0;
    }
    uint32_t n = b->len / 2;
    js_str* r = jl_alloc(p, sizeof(js_str) + 2 * (uint64_t) n);
    if (!r) return 0;
    r->len = n;
    for (uint32_t i = 0; i < b->len; i++) ((uint8_t*) r->u)[i] = b->p[i];
    return r;
}

// An escape sequence; p->pos is just past the backslash. In a template a bad
// escape only marks the token (cooked becomes undefined); in a string it is
// an error. Returns false after an error.
static bool read_escape(js_parser* p, bool tpl) {
    uint32_t at = p->pos - 1;
    if (p->pos >= p->len) {
        jl_error(p, at, tpl ? "unterminated template" : "unterminated string");
        return false;
    }
    hbuf* b = &p->sb;
    uint32_t n;
    uint32_t c = cp_at(p, p->pos, &n);
    switch (c) {
    case '\r':
        p->pos++;
        if (peekb(p, 0) == '\n') p->pos++;
        return true;
    case '\n': case 0x2028: case 0x2029:
        p->pos += n;
        return true;
    case 'b': put16(b, 8); p->pos++; return true;
    case 't': put16(b, 9); p->pos++; return true;
    case 'n': put16(b, 10); p->pos++; return true;
    case 'v': put16(b, 11); p->pos++; return true;
    case 'f': put16(b, 12); p->pos++; return true;
    case 'r': put16(b, 13); p->pos++; return true;
    case 'x': {
        int h1 = hexval(peekb(p, 1)), h2 = hexval(peekb(p, 2));
        if (h1 < 0 || h2 < 0) goto bad;
        put16(b, (uint32_t) (h1 * 16 + h2));
        p->pos += 3;
        return true;
    }
    case 'u': {
        uint32_t j = p->pos;
        int32_t v = read_unicode_escape(p, &j);
        if (v < 0) goto bad;
        put_cp16(b, (uint32_t) v);
        p->pos = j;
        return true;
    }
    case '0': case '1': case '2': case '3': case '4': case '5': case '6': case '7': {
        uint8_t next = peekb(p, 1);
        if (c == '0' && !(next >= '0' && next <= '9')) {
            put16(b, 0);
            p->pos++;
            return true;
        }
        if (tpl) goto bad;
        p->tok.octal = true;
        uint32_t v = c - '0';
        p->pos++;
        int max = c <= '3' ? 2 : 1;
        for (int k = 0; k < max && peekb(p, 0) >= '0' && peekb(p, 0) <= '7'; k++) {
            v = v * 8 + (uint32_t) (peekb(p, 0) - '0');
            p->pos++;
        }
        put16(b, v);
        return true;
    }
    case '8': case '9':
        if (tpl) goto bad;
        p->tok.octal = true;
        put16(b, c);
        p->pos++;
        return true;
    default:
        put_cp16(b, c);
        p->pos += n;
        return true;
    }
bad:
    if (!tpl) {
        jl_error(p, at, "invalid escape sequence");
        return false;
    }
    p->tok.bad_escape = true;
    p->pos++;
    return true;
}

static void lex_string(js_parser* p) {
    uint8_t q = p->src[p->pos++];
    p->sb.len = 0;
    for (;;) {
        if (p->pos >= p->len) {
            jl_error(p, p->tok.pos, "unterminated string");
            return;
        }
        uint32_t n;
        uint32_t c = cp_at(p, p->pos, &n);
        if (c == q) {
            p->pos++;
            break;
        }
        if (c == '\n' || c == '\r') {
            jl_error(p, p->tok.pos, "unterminated string");
            return;
        }
        if (c == '\\') {
            p->pos++;
            if (!read_escape(p, false)) return;
            continue;
        }
        put_cp16(&p->sb, c);
        p->pos += n;
    }
    p->tok.type = JT_STRING;
    p->tok.str = make_str(p, &p->sb);
}

// Template characters from p->pos to a backquote or `${`.
static void lex_template(js_parser* p) {
    p->sb.len = 0;
    uint32_t raw_start = p->pos, raw_end;
    for (;;) {
        if (p->pos >= p->len) {
            jl_error(p, p->tok.pos, "unterminated template");
            return;
        }
        uint8_t c = p->src[p->pos];
        if (c == '`') {
            raw_end = p->pos++;
            p->tok.tail = true;
            break;
        }
        if (c == '$' && peekb(p, 1) == '{') {
            raw_end = p->pos;
            p->pos += 2;
            break;
        }
        if (c == '\\') {
            p->pos++;
            if (!read_escape(p, true)) return;
            continue;
        }
        if (c == '\r') {
            p->pos++;
            if (peekb(p, 0) == '\n') p->pos++;
            put16(&p->sb, '\n');
            continue;
        }
        uint32_t n;
        uint32_t cp = cp_at(p, p->pos, &n);
        put_cp16(&p->sb, cp);
        p->pos += n;
    }
    p->tok.type = JT_TEMPLATE;
    p->tok.str = p->tok.bad_escape ? 0 : make_str(p, &p->sb);
    // raw: the source text with CR LF and CR as LF
    p->sb.len = 0;
    for (uint32_t i = raw_start; i < raw_end;) {
        uint32_t n;
        uint32_t cp = cp_at(p, i, &n);
        if (cp == '\r') {
            cp = '\n';
            if (i + 1 < raw_end && p->src[i + 1] == '\n') n = 2;
        }
        put_cp16(&p->sb, cp);
        i += n;
    }
    p->tok.raw = make_str(p, &p->sb);
}

void jl_template_cont(js_parser* p) {
    // p->tok is the `}`; the template continues right after it.
    p->pos = p->tok.pos + 1;
    uint32_t pos = p->tok.pos;
    p->tok = (js_token) {0};
    p->tok.pos = pos;
    lex_template(p);
    p->tok.end = p->pos;
}

// ---- regular expressions ----

void jl_regexp(js_parser* p) {
    uint32_t start = p->tok.pos;
    bool nl = p->tok.nl_before;
    p->tok = (js_token) {0};
    p->tok.pos = start;
    p->tok.nl_before = nl;
    p->pos = start + 1;
    bool in_class = false;
    for (;;) {
        if (p->pos >= p->len) {
            jl_error(p, start, "unterminated regular expression");
            return;
        }
        uint32_t n;
        uint32_t c = cp_at(p, p->pos, &n);
        if (is_lt(c)) {
            jl_error(p, start, "unterminated regular expression");
            return;
        }
        if (c == '\\') {
            p->pos++;
            uint32_t c2 = cp_at(p, p->pos, &n);
            if (!n || is_lt(c2)) {
                jl_error(p, start, "unterminated regular expression");
                return;
            }
            p->pos += n;
            continue;
        }
        if (c == '[') in_class = true;
        else if (c == ']') in_class = false;
        else if (c == '/' && !in_class) break;
        p->pos += n;
    }
    uint32_t body_end = p->pos++;
    p->sb.len = 0;
    for (uint32_t i = start + 1; i < body_end;) {
        uint32_t n;
        put_cp16(&p->sb, cp_at(p, i, &n));
        i += n;
    }
    js_str* body = make_str(p, &p->sb);
    p->sb.len = 0;
    while (p->pos < p->len) {
        uint32_t n;
        uint32_t c = cp_at(p, p->pos, &n);
        if (c == '\\') {
            jl_error(p, p->pos, "invalid regular expression flags");
            return;
        }
        if (!id_part(c)) break;
        put_cp16(&p->sb, c);
        p->pos += n;
    }
    js_str* flags = make_str(p, &p->sb);
    if (!body || !flags) return;
    p->tok.type = JT_REGEXP;
    p->tok.str = body;
    p->tok.raw = flags;
    p->tok.end = p->pos;
    p->line_start = false;
    const char* e = js_regexp_check(body->u, body->len, flags->u, flags->len);
    if (e) jl_error(p, start, e);
}

// ---- tokens ----

static void punct(js_parser* p, uint8_t type, uint32_t n) {
    p->tok.type = type;
    p->pos += n;
}

void jl_next(js_parser* p) {
    if (p->failed) {
        p->tok.type = JT_EOF;
        return;
    }
    p->prev_end = p->tok.end;
    bool nl = skip_space(p);
    if (p->failed) return;
    p->tok = (js_token) {0};
    p->tok.nl_before = nl;
    p->tok.pos = p->pos;
    if (p->pos >= p->len) {
        p->tok.type = JT_EOF;
        p->tok.end = p->len;
        return;
    }
    uint8_t c = p->src[p->pos];
    uint8_t c1 = peekb(p, 1), c2 = peekb(p, 2), c3 = peekb(p, 3);
    switch (c) {
    case '{': punct(p, JT_LBRACE, 1); break;
    case '}': punct(p, JT_RBRACE, 1); break;
    case '(': punct(p, JT_LPAREN, 1); break;
    case ')': punct(p, JT_RPAREN, 1); break;
    case '[': punct(p, JT_LBRACKET, 1); break;
    case ']': punct(p, JT_RBRACKET, 1); break;
    case ';': punct(p, JT_SEMI, 1); break;
    case ',': punct(p, JT_COMMA, 1); break;
    case ':': punct(p, JT_COLON, 1); break;
    case '~': punct(p, JT_TILDE, 1); break;
    case '@': punct(p, JT_AT, 1); break;
    case '.':
        if (c1 >= '0' && c1 <= '9') lex_number(p);
        else if (c1 == '.' && c2 == '.') punct(p, JT_ELLIPSIS, 3);
        else punct(p, JT_DOT, 1);
        break;
    case '?':
        if (c1 == '?') punct(p, c2 == '=' ? JT_COALESCE_ASSIGN : JT_COALESCE, c2 == '=' ? 3 : 2);
        else if (c1 == '.' && !(c2 >= '0' && c2 <= '9')) punct(p, JT_QDOT, 2);
        else punct(p, JT_QUESTION, 1);
        break;
    case '=':
        if (c1 == '>') punct(p, JT_ARROW, 2);
        else if (c1 == '=') punct(p, c2 == '=' ? JT_SEQ : JT_EQ, c2 == '=' ? 3 : 2);
        else punct(p, JT_ASSIGN, 1);
        break;
    case '!':
        if (c1 == '=') punct(p, c2 == '=' ? JT_SNE : JT_NE, c2 == '=' ? 3 : 2);
        else punct(p, JT_NOT, 1);
        break;
    case '+':
        if (c1 == '+') punct(p, JT_INC, 2);
        else if (c1 == '=') punct(p, JT_ADD_ASSIGN, 2);
        else punct(p, JT_PLUS, 1);
        break;
    case '-':
        if (c1 == '-') punct(p, JT_DEC, 2);
        else if (c1 == '=') punct(p, JT_SUB_ASSIGN, 2);
        else punct(p, JT_MINUS, 1);
        break;
    case '*':
        if (c1 == '*') punct(p, c2 == '=' ? JT_EXP_ASSIGN : JT_EXP, c2 == '=' ? 3 : 2);
        else if (c1 == '=') punct(p, JT_MUL_ASSIGN, 2);
        else punct(p, JT_STAR, 1);
        break;
    case '/':
        if (c1 == '=') punct(p, JT_DIV_ASSIGN, 2);
        else punct(p, JT_SLASH, 1);
        break;
    case '%':
        if (c1 == '=') punct(p, JT_MOD_ASSIGN, 2);
        else punct(p, JT_PERCENT, 1);
        break;
    case '<':
        if (c1 == '<') punct(p, c2 == '=' ? JT_SHL_ASSIGN : JT_SHL, c2 == '=' ? 3 : 2);
        else if (c1 == '=') punct(p, JT_LE, 2);
        else punct(p, JT_LT, 1);
        break;
    case '>':
        if (c1 == '>' && c2 == '>') punct(p, c3 == '=' ? JT_SHR_ASSIGN : JT_SHR, c3 == '=' ? 4 : 3);
        else if (c1 == '>') punct(p, c2 == '=' ? JT_SAR_ASSIGN : JT_SAR, c2 == '=' ? 3 : 2);
        else if (c1 == '=') punct(p, JT_GE, 2);
        else punct(p, JT_GT, 1);
        break;
    case '&':
        if (c1 == '&') punct(p, c2 == '=' ? JT_LAND_ASSIGN : JT_AND, c2 == '=' ? 3 : 2);
        else if (c1 == '=') punct(p, JT_AND_ASSIGN, 2);
        else punct(p, JT_BITAND, 1);
        break;
    case '|':
        if (c1 == '|') punct(p, c2 == '=' ? JT_LOR_ASSIGN : JT_OR, c2 == '=' ? 3 : 2);
        else if (c1 == '=') punct(p, JT_OR_ASSIGN, 2);
        else punct(p, JT_BITOR, 1);
        break;
    case '^':
        if (c1 == '=') punct(p, JT_XOR_ASSIGN, 2);
        else punct(p, JT_BITXOR, 1);
        break;
    case '"': case '\'':
        lex_string(p);
        break;
    case '`':
        p->pos++;
        lex_template(p);
        break;
    case '#': {
        uint32_t n;
        uint32_t cp = cp_at(p, p->pos + 1, &n);
        if (n && (id_start(cp) || cp == '\\')) {
            p->pos++;
            lex_name(p, JT_PRIVATE);
        } else {
            jl_error(p, p->pos, "unexpected character '#'");
        }
        break;
    }
    default:
        if (c >= '0' && c <= '9') {
            lex_number(p);
        } else {
            uint32_t n;
            uint32_t cp = cp_at(p, p->pos, &n);
            if (id_start(cp) || cp == '\\') lex_name(p, JT_NAME);
            else jl_error(p, p->pos, "unexpected character");
        }
    }
    p->tok.end = p->pos;
    p->line_start = false;
}
