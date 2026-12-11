// CSS Syntax Level 3 tokenizer (syntax.h), section 4 step by step.

#include "syntax.h"
#include "../html/tokenizer.h"

typedef struct {
    const uint32_t* in;
    uint32_t len;
    uint32_t pos;
    arena* mem;
    hbuf str;   // the string being built (UTF-8)
    hbuf unit;
    hbuf toks;  // css_token records
    bool oom;
} lexer;

#define EOF_CP 0xFFFFFFFFu

static uint32_t peek(const lexer* l, uint32_t k) {
    return l->pos + k < l->len ? l->in[l->pos + k] : EOF_CP;
}

static bool is_digit(uint32_t c) {
    return c >= '0' && c <= '9';
}

static bool is_hex(uint32_t c) {
    return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static uint32_t hex_value(uint32_t c) {
    return is_digit(c) ? c - '0' : (c | 0x20) - 'a' + 10;
}

static bool is_letter(uint32_t c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static bool is_ident_start(uint32_t c) {
    return c != EOF_CP && (is_letter(c) || c >= 0x80 || c == '_');
}

static bool is_ident_char(uint32_t c) {
    return is_ident_start(c) || is_digit(c) || c == '-';
}

static bool is_ws(uint32_t c) {
    return c == '\n' || c == '\t' || c == ' ';
}

static bool is_non_printable(uint32_t c) {
    return c <= 8 || c == 0x0B || (c >= 0x0E && c <= 0x1F) || c == 0x7F;
}

// Two code points start a valid escape (4.3.8).
static bool valid_escape(uint32_t a, uint32_t b) {
    return a == '\\' && b != '\n';
}

// Three code points would start an ident sequence (4.3.9).
static bool starts_ident(uint32_t a, uint32_t b, uint32_t c) {
    if (a == '-') {
        return is_ident_start(b) || b == '-' || valid_escape(b, c);
    }
    if (is_ident_start(a)) {
        return true;
    }
    return a == '\\' && valid_escape(a, b);
}

// Three code points would start a number (4.3.10).
static bool starts_number(uint32_t a, uint32_t b, uint32_t c) {
    if (a == '+' || a == '-') {
        return is_digit(b) || (b == '.' && is_digit(c));
    }
    if (a == '.') {
        return is_digit(b);
    }
    return is_digit(a);
}

static void put(lexer* l, hbuf* b, uint32_t cp) {
    if (!hbuf_put_utf8(b, cp)) {
        l->oom = true;
    }
}

// Consumes an escaped code point; the backslash is already consumed (4.3.7).
static uint32_t consume_escape(lexer* l) {
    uint32_t c = peek(l, 0);
    if (c == EOF_CP) {
        return 0xFFFD;
    }
    l->pos++;
    if (!is_hex(c)) {
        return c;
    }
    uint32_t v = hex_value(c);
    for (int i = 1; i < 6 && is_hex(peek(l, 0)); i++) {
        v = v * 16 + hex_value(peek(l, 0));
        l->pos++;
    }
    if (is_ws(peek(l, 0))) {
        l->pos++;
    }
    if (v == 0 || (v >= 0xD800 && v <= 0xDFFF) || v > 0x10FFFF) {
        return 0xFFFD;
    }
    return v;
}

// Consumes an ident sequence into b (4.3.11).
static void consume_ident_seq(lexer* l, hbuf* b) {
    b->len = 0;
    for (;;) {
        uint32_t c = peek(l, 0);
        if (is_ident_char(c)) {
            l->pos++;
            put(l, b, c);
        } else if (valid_escape(c, peek(l, 1))) {
            l->pos++;
            put(l, b, consume_escape(l));
        } else {
            return;
        }
    }
}

static const char* save(lexer* l, const hbuf* b) {
    char* s = (char*) arena_alloc(l->mem, b->len + 1);
    if (s == NULL) {
        l->oom = true;
        return "";
    }
    for (uint32_t i = 0; i < b->len; i++) {
        s[i] = (char) b->p[i];
    }
    s[b->len] = '\0';
    return s;
}

static void emit(lexer* l, css_token* t) {
    if (!hbuf_push(&l->toks, t, sizeof(*t))) {
        l->oom = true;
    }
}

static void emit_simple(lexer* l, uint8_t type) {
    css_token t = {0};
    t.type = type;
    t.s = "";
    emit(l, &t);
}

static void emit_str(lexer* l, uint8_t type, const hbuf* b) {
    css_token t = {0};
    t.type = type;
    t.s = save(l, b);
    t.len = b->len;
    emit(l, &t);
}

// Consumes a number (4.3.12), converting it per 4.3.13.
static double consume_number(lexer* l, uint8_t* flags) {
    double sign = 1;
    *flags = CTF_INTEGER;
    if (peek(l, 0) == '+' || peek(l, 0) == '-') {
        sign = peek(l, 0) == '-' ? -1 : 1;
        *flags |= CTF_SIGN;
        l->pos++;
    }
    double v = 0;
    while (is_digit(peek(l, 0))) {
        v = v * 10 + (peek(l, 0) - '0');
        l->pos++;
    }
    if (peek(l, 0) == '.' && is_digit(peek(l, 1))) {
        *flags &= (uint8_t) ~CTF_INTEGER;
        l->pos++;
        double scale = 0.1;
        while (is_digit(peek(l, 0))) {
            v += (peek(l, 0) - '0') * scale;
            scale *= 0.1;
            l->pos++;
        }
    }
    uint32_t e = peek(l, 0);
    if ((e == 'e' || e == 'E')
        && (is_digit(peek(l, 1)) || ((peek(l, 1) == '+' || peek(l, 1) == '-') && is_digit(peek(l, 2))))) {
        *flags &= (uint8_t) ~CTF_INTEGER;
        l->pos++;
        int esign = 1;
        if (peek(l, 0) == '+' || peek(l, 0) == '-') {
            esign = peek(l, 0) == '-' ? -1 : 1;
            l->pos++;
        }
        int exp = 0;
        while (is_digit(peek(l, 0))) {
            if (exp < 10000) {
                exp = exp * 10 + (int) (peek(l, 0) - '0');
            }
            l->pos++;
        }
        for (int i = 0; i < exp && v != 0; i++) {
            v = esign > 0 ? v * 10 : v / 10;
            if (v > 1e300) {
                break;
            }
        }
    }
    return sign * v;
}

static void consume_numeric(lexer* l) {
    css_token t = {0};
    t.s = "";
    t.num = consume_number(l, &t.flags);
    if (starts_ident(peek(l, 0), peek(l, 1), peek(l, 2))) {
        t.type = CT_DIMENSION;
        consume_ident_seq(l, &l->unit);
        t.u = save(l, &l->unit);
        t.ulen = l->unit.len;
    } else if (peek(l, 0) == '%') {
        l->pos++;
        t.type = CT_PERCENT;
    } else {
        t.type = CT_NUMBER;
    }
    emit(l, &t);
}

static void consume_string(lexer* l, uint32_t quote) {
    l->str.len = 0;
    for (;;) {
        uint32_t c = peek(l, 0);
        if (c == EOF_CP) {
            break;
        }
        l->pos++;
        if (c == quote) {
            break;
        }
        if (c == '\n') {
            l->pos--;  // reconsume
            emit_str(l, CT_BAD_STRING, &l->str);
            return;
        }
        if (c == '\\') {
            uint32_t n = peek(l, 0);
            if (n == EOF_CP) {
                continue;
            }
            if (n == '\n') {
                l->pos++;
                continue;
            }
            put(l, &l->str, consume_escape(l));
            continue;
        }
        put(l, &l->str, c);
    }
    emit_str(l, CT_STRING, &l->str);
}

// The rest of a bad URL (4.3.14).
static void consume_bad_url(lexer* l) {
    for (;;) {
        uint32_t c = peek(l, 0);
        if (c == EOF_CP) {
            return;
        }
        l->pos++;
        if (c == ')') {
            return;
        }
        if (valid_escape(c, peek(l, 0))) {
            consume_escape(l);
        }
    }
}

// url( with an unquoted argument; "url(" is consumed (4.3.6).
static void consume_url(lexer* l) {
    l->str.len = 0;
    while (is_ws(peek(l, 0))) {
        l->pos++;
    }
    for (;;) {
        uint32_t c = peek(l, 0);
        if (c == EOF_CP) {
            break;
        }
        l->pos++;
        if (c == ')') {
            break;
        }
        if (is_ws(c)) {
            while (is_ws(peek(l, 0))) {
                l->pos++;
            }
            if (peek(l, 0) == ')' || peek(l, 0) == EOF_CP) {
                if (peek(l, 0) == ')') {
                    l->pos++;
                }
                break;
            }
            consume_bad_url(l);
            emit_simple(l, CT_BAD_URL);
            return;
        }
        if (c == '"' || c == '\'' || c == '(' || is_non_printable(c)) {
            consume_bad_url(l);
            emit_simple(l, CT_BAD_URL);
            return;
        }
        if (c == '\\') {
            if (valid_escape(c, peek(l, 0))) {
                put(l, &l->str, consume_escape(l));
                continue;
            }
            consume_bad_url(l);
            emit_simple(l, CT_BAD_URL);
            return;
        }
        put(l, &l->str, c);
    }
    emit_str(l, CT_URL, &l->str);
}

// An ident-like token (4.3.4).
static void consume_ident_like(lexer* l) {
    consume_ident_seq(l, &l->str);
    if (css_ieq((const char*) l->str.p, l->str.len, "url") && peek(l, 0) == '(') {
        l->pos++;
        while (is_ws(peek(l, 0)) && is_ws(peek(l, 1))) {
            l->pos++;
        }
        uint32_t a = peek(l, 0);
        uint32_t b = peek(l, 1);
        if (a == '"' || a == '\'' || (is_ws(a) && (b == '"' || b == '\''))) {
            emit_str(l, CT_FUNCTION, &l->str);
        } else {
            consume_url(l);
        }
        return;
    }
    if (peek(l, 0) == '(') {
        l->pos++;
        emit_str(l, CT_FUNCTION, &l->str);
        return;
    }
    emit_str(l, CT_IDENT, &l->str);
}

static void delim(lexer* l, uint32_t c) {
    css_token t = {0};
    t.type = CT_DELIM;
    t.cp = c;
    t.s = "";
    emit(l, &t);
}

static void next_token(lexer* l) {
    // Comments (4.3.2) first.
    while (peek(l, 0) == '/' && peek(l, 1) == '*') {
        l->pos += 2;
        while (peek(l, 0) != EOF_CP && !(peek(l, 0) == '*' && peek(l, 1) == '/')) {
            l->pos++;
        }
        if (peek(l, 0) != EOF_CP) {
            l->pos += 2;
        }
    }
    uint32_t c = peek(l, 0);
    if (c == EOF_CP) {
        return;
    }
    l->pos++;
    switch (c) {
    case '\n':
    case '\t':
    case ' ':
        while (is_ws(peek(l, 0))) {
            l->pos++;
        }
        emit_simple(l, CT_WS);
        return;
    case '"':
    case '\'':
        consume_string(l, c);
        return;
    case '#':
        if (is_ident_char(peek(l, 0)) || valid_escape(peek(l, 0), peek(l, 1))) {
            bool id = starts_ident(peek(l, 0), peek(l, 1), peek(l, 2));
            consume_ident_seq(l, &l->str);
            emit_str(l, CT_HASH, &l->str);
            if (id) {
                ((css_token*) (l->toks.p + l->toks.len - sizeof(css_token)))->flags |= CTF_ID;
            }
            return;
        }
        delim(l, c);
        return;
    case '(':
        emit_simple(l, CT_LPAREN);
        return;
    case ')':
        emit_simple(l, CT_RPAREN);
        return;
    case '+':
    case '.':
        if (starts_number(c, peek(l, 0), peek(l, 1))) {
            l->pos--;
            consume_numeric(l);
            return;
        }
        delim(l, c);
        return;
    case ',':
        emit_simple(l, CT_COMMA);
        return;
    case '-':
        if (starts_number(c, peek(l, 0), peek(l, 1))) {
            l->pos--;
            consume_numeric(l);
        } else if (peek(l, 0) == '-' && peek(l, 1) == '>') {
            l->pos += 2;
            emit_simple(l, CT_CDC);
        } else if (starts_ident(c, peek(l, 0), peek(l, 1))) {
            l->pos--;
            consume_ident_like(l);
        } else {
            delim(l, c);
        }
        return;
    case ':':
        emit_simple(l, CT_COLON);
        return;
    case ';':
        emit_simple(l, CT_SEMI);
        return;
    case '<':
        if (peek(l, 0) == '!' && peek(l, 1) == '-' && peek(l, 2) == '-') {
            l->pos += 3;
            emit_simple(l, CT_CDO);
            return;
        }
        delim(l, c);
        return;
    case '@':
        if (starts_ident(peek(l, 0), peek(l, 1), peek(l, 2))) {
            consume_ident_seq(l, &l->str);
            emit_str(l, CT_AT, &l->str);
            return;
        }
        delim(l, c);
        return;
    case '[':
        emit_simple(l, CT_LBRACKET);
        return;
    case '\\':
        if (valid_escape(c, peek(l, 0))) {
            l->pos--;
            consume_ident_like(l);
            return;
        }
        delim(l, c);
        return;
    case ']':
        emit_simple(l, CT_RBRACKET);
        return;
    case '{':
        emit_simple(l, CT_LBRACE);
        return;
    case '}':
        emit_simple(l, CT_RBRACE);
        return;
    default:
        break;
    }
    if (is_digit(c)) {
        l->pos--;
        consume_numeric(l);
    } else if (is_ident_start(c)) {
        l->pos--;
        consume_ident_like(l);
    } else {
        delim(l, c);
    }
}

// Records each opener's matching closer. A closer that doesn't match the
// innermost open block is an ordinary token inside it (5.4.8).
static bool match_blocks_in(css_tokens* ts, hbuf* stack) {
    bool ok = true;
    stack->len = 0;
    for (uint32_t i = 0; i < ts->n; i++) {
        css_token* t = &ts->t[i];
        uint8_t want = 0;
        uint32_t depth = HBUF_U32_LEN(stack);
        if (depth > 0) {
            uint8_t top = ts->t[HBUF_U32(stack)[depth - 1]].type;
            want = top == CT_LBRACE ? CT_RBRACE : top == CT_LBRACKET ? CT_RBRACKET : CT_RPAREN;
        }
        if (t->type == CT_FUNCTION || t->type == CT_LPAREN || t->type == CT_LBRACKET || t->type == CT_LBRACE) {
            t->end = ts->n - 1;
            ok = ok && hbuf_put_u32(stack, i);
        } else if (depth > 0 && t->type == want) {
            ts->t[HBUF_U32(stack)[depth - 1]].end = i;
            stack->len -= 4;
        }
    }
    return ok;
}

bool css_match_blocks(css_tokens* ts) {
    hbuf stack = {0};
    bool ok = match_blocks_in(ts, &stack);
    hbuf_free(&stack);
    return ok;
}

void css_lex_scratch_free(css_lex_scratch* s) {
    hbuf_free(&s->cps);
    hbuf_free(&s->str);
    hbuf_free(&s->unit);
    hbuf_free(&s->toks);
    hbuf_free(&s->stack);
}

static bool tokenize_in(arena* mem, const uint8_t* text, uint32_t len, css_tokens* out, css_lex_scratch* s) {
    out->t = NULL;
    out->n = 0;
    s->cps.len = 0;
    if (!hbuf_reserve(&s->cps, (len + 1) * 4)) {
        return false;
    }
    uint32_t* cps = (uint32_t*) s->cps.p;
    uint32_t n = html_decode_utf8(text, len, cps);
    for (uint32_t i = 0; i < n; i++) {
        if (cps[i] == '\f') {
            cps[i] = '\n';
        } else if (cps[i] == 0 || (cps[i] >= 0xD800 && cps[i] <= 0xDFFF)) {
            cps[i] = 0xFFFD;
        }
    }
    // The lexer grows the scratch buffers; they go back to s after.
    lexer l = {0};
    l.in = cps;
    l.len = n;
    l.mem = mem;
    l.str = s->str;
    l.unit = s->unit;
    l.toks = s->toks;
    l.str.len = l.unit.len = l.toks.len = 0;
    while (l.pos < l.len && !l.oom) {
        next_token(&l);
    }
    emit_simple(&l, CT_EOF);
    s->str = l.str;
    s->unit = l.unit;
    s->toks = l.toks;
    if (l.oom) {
        return false;
    }
    // Into the arena, so the tokens live as long as the sheet.
    uint32_t count = l.toks.len / sizeof(css_token);
    css_token* t = (css_token*) arena_alloc(mem, (uint64_t) count * sizeof(css_token));
    if (t == NULL) {
        return false;
    }
    const css_token* src = (const css_token*) l.toks.p;
    for (uint32_t i = 0; i < count; i++) {
        t[i] = src[i];
    }
    out->t = t;
    out->n = count;
    return match_blocks_in(out, &s->stack);
}

bool css_tokenize(arena* mem, const uint8_t* text, uint32_t len, css_tokens* out, css_lex_scratch* scratch) {
    if (len >= (UINT32_MAX - 4) / 4) {
        return false;
    }
    if (scratch != NULL) {
        return tokenize_in(mem, text, len, out, scratch);
    }
    css_lex_scratch own = {0};
    bool ok = tokenize_in(mem, text, len, out, &own);
    css_lex_scratch_free(&own);
    return ok;
}

uint32_t css_hash_bytes(const char* s, uint32_t len) {
    uint32_t h = 2166136261u;
    for (uint32_t k = 0; k < len; k++) {
        h = (h ^ (uint8_t) s[k]) * 16777619u;
    }
    return h;
}

uint32_t css_skip_ws(const css_tokens* ts, uint32_t i, uint32_t end) {
    while (i < end && ts->t[i].type == CT_WS) {
        i++;
    }
    return i;
}

uint32_t css_next(const css_tokens* ts, uint32_t i) {
    uint8_t type = ts->t[i].type;
    if (type == CT_FUNCTION || type == CT_LPAREN || type == CT_LBRACKET || type == CT_LBRACE) {
        uint32_t e = ts->t[i].end;
        return e >= ts->n - 1 ? ts->n - 1 : e + 1;
    }
    return i + 1;
}

bool css_ieq(const char* s, uint32_t len, const char* lower) {
    uint32_t i = 0;
    for (; i < len; i++) {
        uint8_t c = (uint8_t) s[i];
        if (c >= 'A' && c <= 'Z') {
            c = (uint8_t) (c + 32);
        }
        if (lower[i] == '\0' || c != (uint8_t) lower[i]) {
            return false;
        }
    }
    return lower[i] == '\0';
}

bool css_is_ident(const css_token* t, const char* lower) {
    return t->type == CT_IDENT && css_ieq(t->s, t->len, lower);
}

bool css_is_delim(const css_token* t, uint32_t cp) {
    return t->type == CT_DELIM && t->cp == cp;
}
