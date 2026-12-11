// The HTML tokenizer (tokenizer.h), state by state from HTML Standard
// 13.2.5. Parse errors are not reported; the parser recovers exactly as the
// standard says, which is all the tree needs.

#include "tokenizer.h"
#include "entities_data.h"

enum {
    S_DATA,
    S_RCDATA,
    S_RAWTEXT,
    S_SCRIPT,
    S_PLAINTEXT,
    S_TAG_OPEN,
    S_END_TAG_OPEN,
    S_TAG_NAME,
    S_RCDATA_LT,
    S_RCDATA_END_OPEN,
    S_RCDATA_END_NAME,
    S_RAWTEXT_LT,
    S_RAWTEXT_END_OPEN,
    S_RAWTEXT_END_NAME,
    S_SCRIPT_LT,
    S_SCRIPT_END_OPEN,
    S_SCRIPT_END_NAME,
    S_SCRIPT_ESC_START,
    S_SCRIPT_ESC_START_DASH,
    S_SCRIPT_ESC,
    S_SCRIPT_ESC_DASH,
    S_SCRIPT_ESC_DASH_DASH,
    S_SCRIPT_ESC_LT,
    S_SCRIPT_ESC_END_OPEN,
    S_SCRIPT_ESC_END_NAME,
    S_SCRIPT_DESC_START,
    S_SCRIPT_DESC,
    S_SCRIPT_DESC_DASH,
    S_SCRIPT_DESC_DASH_DASH,
    S_SCRIPT_DESC_LT,
    S_SCRIPT_DESC_END,
    S_BEFORE_ATTR_NAME,
    S_ATTR_NAME,
    S_AFTER_ATTR_NAME,
    S_BEFORE_ATTR_VALUE,
    S_ATTR_VALUE_DQ,
    S_ATTR_VALUE_SQ,
    S_ATTR_VALUE_UQ,
    S_AFTER_ATTR_VALUE_Q,
    S_SELF_CLOSING,
    S_BOGUS_COMMENT,
    S_MARKUP_DECL,
    S_COMMENT_START,
    S_COMMENT_START_DASH,
    S_COMMENT,
    S_COMMENT_LT,
    S_COMMENT_LT_BANG,
    S_COMMENT_LT_BANG_DASH,
    S_COMMENT_LT_BANG_DASH_DASH,
    S_COMMENT_END_DASH,
    S_COMMENT_END,
    S_COMMENT_END_BANG,
    S_DOCTYPE,
    S_BEFORE_DOCTYPE_NAME,
    S_DOCTYPE_NAME,
    S_AFTER_DOCTYPE_NAME,
    S_AFTER_DOCTYPE_PUBLIC_KW,
    S_BEFORE_DOCTYPE_PUBLIC_ID,
    S_DOCTYPE_PUBLIC_ID_DQ,
    S_DOCTYPE_PUBLIC_ID_SQ,
    S_AFTER_DOCTYPE_PUBLIC_ID,
    S_BETWEEN_DOCTYPE_IDS,
    S_AFTER_DOCTYPE_SYSTEM_KW,
    S_BEFORE_DOCTYPE_SYSTEM_ID,
    S_DOCTYPE_SYSTEM_ID_DQ,
    S_DOCTYPE_SYSTEM_ID_SQ,
    S_AFTER_DOCTYPE_SYSTEM_ID,
    S_BOGUS_DOCTYPE,
    S_CDATA,
    S_CDATA_BRACKET,
    S_CDATA_END,
    S_PI_OPEN,
    S_PI_TARGET,
    S_AFTER_PI_TARGET,
    S_PI_DATA,
    S_PI_QUESTION,
    S_CHAR_REF,
    S_NAMED_CHAR_REF,
    S_AMBIGUOUS_AMP,
    S_NUMERIC_CHAR_REF,
    S_HEX_REF_START,
    S_HEX_REF,
    S_DEC_REF,
    S_NUMERIC_REF_END,
};

#define EOF_CP 0xFFFFFFFFu

// An attribute while its tag is being built: offsets into attr_bytes.
typedef struct {
    uint32_t name_off;
    uint32_t name_len;
    uint32_t value_off;
    uint32_t value_len;
    uint32_t dropped;
} attr_rec;

static bool is_ws(uint32_t c) {
    return c == '\t' || c == '\n' || c == '\f' || c == ' ';
}
static bool is_upper(uint32_t c) {
    return c >= 'A' && c <= 'Z';
}
static bool is_lower(uint32_t c) {
    return c >= 'a' && c <= 'z';
}
static bool is_alpha(uint32_t c) {
    return is_upper(c) || is_lower(c);
}
static bool is_digit(uint32_t c) {
    return c >= '0' && c <= '9';
}
static bool is_alnum(uint32_t c) {
    return is_alpha(c) || is_digit(c);
}
static bool is_hex(uint32_t c) {
    return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}
static uint32_t lower(uint32_t c) {
    return is_upper(c) ? c + 0x20 : c;
}

// ---- output ----

static void oom(html_tokenizer* t, bool ok) {
    if (!ok) {
        t->out_of_memory = true;
    }
}

static void emit_char(html_tokenizer* t, uint32_t c) {
    oom(t, hbuf_put_u32(&t->chars, c));
}

static void emit_eof(html_tokenizer* t) {
    t->eof_emitted = true;
}

static void put(html_tokenizer* t, hbuf* b, uint32_t c) {
    oom(t, hbuf_put_utf8(b, c));
}

static void reset_tag(html_tokenizer* t, html_token_type type) {
    t->tok.type = type;
    t->tok.self_closing = false;
    t->name.len = 0;
    t->attrs.len = 0;
    t->attr_bytes.len = 0;
    t->attr_hash_slots = 0;
    t->cur_attr_dropped = false;
}

static void new_comment(html_tokenizer* t) {
    t->tok.type = HTML_TOK_COMMENT;
    t->data.len = 0;
}

static void new_doctype(html_tokenizer* t) {
    t->tok.type = HTML_TOK_DOCTYPE;
    t->name.len = 0;
    t->public_id.len = 0;
    t->system_id.len = 0;
    t->tok.has_name = false;
    t->tok.has_public = false;
    t->tok.has_system = false;
    t->tok.force_quirks = false;
}

static attr_rec* cur_attr(html_tokenizer* t) {
    return (attr_rec*) (t->attrs.p + t->attrs.len - sizeof(attr_rec));
}

static void start_attr(html_tokenizer* t) {
    attr_rec r = {t->attr_bytes.len, 0, 0, 0, 0};
    oom(t, hbuf_push(&t->attrs, &r, sizeof(r)));
    t->cur_attr_dropped = false;
}

static void attr_name_char(html_tokenizer* t, uint32_t c) {
    if (t->attrs.len == 0) {
        return;
    }
    uint32_t before = t->attr_bytes.len;
    put(t, &t->attr_bytes, c);
    cur_attr(t)->name_len += t->attr_bytes.len - before;
}

static void attr_value_char(html_tokenizer* t, uint32_t c) {
    if (t->attrs.len == 0) {
        return;
    }
    uint32_t before = t->attr_bytes.len;
    put(t, &t->attr_bytes, c);
    cur_attr(t)->value_len += t->attr_bytes.len - before;
}

static bool bytes_equal(const uint8_t* a, uint32_t alen, const uint8_t* b, uint32_t blen) {
    if (alen != blen) {
        return false;
    }
    for (uint32_t i = 0; i < alen; i++) {
        if (a[i] != b[i]) {
            return false;
        }
    }
    return true;
}

static uint32_t attr_name_hash(const html_tokenizer* t, const attr_rec* r) {
    uint32_t h = 2166136261u;  // FNV-1a
    for (uint32_t i = 0; i < r->name_len; i++) {
        h = (h ^ t->attr_bytes.p[r->name_off + i]) * 16777619u;
    }
    return h;
}

// Looks index up in the hash of the tag's attribute names (slots hold
// index + 1, 0 = empty); adds it when its name is new. False = a repeat.
static bool attr_hash_add(html_tokenizer* t, uint32_t index) {
    attr_rec* all = (attr_rec*) t->attrs.p;
    uint32_t mask = t->attr_hash_slots - 1;
    uint32_t* slots = HBUF_U32(&t->attr_hash);
    for (uint32_t i = attr_name_hash(t, &all[index]) & mask;; i = (i + 1) & mask) {
        if (slots[i] == 0) {
            slots[i] = index + 1;
            return true;
        }
        attr_rec* o = &all[slots[i] - 1];
        if (bytes_equal(t->attr_bytes.p + o->name_off, o->name_len, t->attr_bytes.p + all[index].name_off,
                        all[index].name_len)) {
            return false;
        }
    }
}

// Leaving the attribute name state: a repeated name drops the attribute.
// A tag with many attributes checks through a hash table, so a page with
// thousands of them on one tag stays linear.
static void finish_attr_name(html_tokenizer* t) {
    if (t->attrs.len == 0) {
        return;
    }
    attr_rec* r = cur_attr(t);
    r->value_off = t->attr_bytes.len;
    uint32_t n = t->attrs.len / sizeof(attr_rec) - 1;
    attr_rec* all = (attr_rec*) t->attrs.p;
    if (n < 8) {
        for (uint32_t i = 0; i < n; i++) {
            if (!all[i].dropped && bytes_equal(t->attr_bytes.p + all[i].name_off, all[i].name_len,
                                               t->attr_bytes.p + r->name_off, r->name_len)) {
                r->dropped = 1;
                break;
            }
        }
        return;
    }
    if (t->attr_hash_slots < 2 * (n + 1)) {
        // (Re)build at four times the count: earlier names were all unique
        // or dropped, so only the kept ones go in.
        uint32_t slots = 16;
        while (slots < 4 * (n + 1)) {
            slots *= 2;
        }
        t->attr_hash.len = 0;
        if (!hbuf_reserve(&t->attr_hash, slots * 4)) {
            t->out_of_memory = true;
            t->attr_hash_slots = 0;
            return;
        }
        for (uint32_t i = 0; i < slots; i++) {
            HBUF_U32(&t->attr_hash)[i] = 0;
        }
        t->attr_hash.len = slots * 4;
        t->attr_hash_slots = slots;
        for (uint32_t i = 0; i < n; i++) {
            if (!all[i].dropped) {
                attr_hash_add(t, i);
            }
        }
    }
    if (!attr_hash_add(t, n)) {
        r->dropped = 1;
    }
}

static void emit_token(html_tokenizer* t) {
    html_token* k = &t->tok;
    k->name = (const char*) t->name.p;
    k->name_len = t->name.len;
    k->attrs = NULL;
    k->attr_count = 0;
    if (k->type == HTML_TOK_START || k->type == HTML_TOK_END) {
        t->attr_out.len = 0;
        uint32_t n = t->attrs.len / sizeof(attr_rec);
        attr_rec* all = (attr_rec*) t->attrs.p;
        for (uint32_t i = 0; i < n; i++) {
            if (all[i].dropped) {
                continue;
            }
            html_attr a;
            a.name = (const char*) t->attr_bytes.p + all[i].name_off;
            a.name_len = all[i].name_len;
            a.value = (const char*) t->attr_bytes.p + all[i].value_off;
            a.value_len = all[i].value_len;
            oom(t, hbuf_push(&t->attr_out, &a, sizeof(a)));
        }
        k->attrs = (const html_attr*) t->attr_out.p;
        k->attr_count = t->attr_out.len / sizeof(html_attr);
        if (k->type == HTML_TOK_START) {
            t->last_start_tag.len = 0;
            oom(t, hbuf_push(&t->last_start_tag, t->name.p, t->name.len));
        }
    }
    k->data = (const char*) t->data.p;
    k->data_len = t->data.len;
    k->public_id = (const char*) t->public_id.p;
    k->public_len = t->public_id.len;
    k->system_id = (const char*) t->system_id.p;
    k->system_len = t->system_id.len;
    t->pending = (int) k->type;
}

static bool appropriate_end_tag(html_tokenizer* t) {
    return t->last_start_tag.len > 0
           && bytes_equal(t->name.p, t->name.len, t->last_start_tag.p, t->last_start_tag.len);
}

// "<", "/" and the temporary buffer as characters.
static void emit_lt_slash_temp(html_tokenizer* t) {
    emit_char(t, '<');
    emit_char(t, '/');
    for (uint32_t i = 0; i < HBUF_U32_LEN(&t->temp); i++) {
        emit_char(t, HBUF_U32(&t->temp)[i]);
    }
}

static bool temp_is(html_tokenizer* t, const char* s) {
    uint32_t n = HBUF_U32_LEN(&t->temp);
    uint32_t i = 0;
    for (; s[i] != '\0'; i++) {
        if (i >= n || HBUF_U32(&t->temp)[i] != (uint32_t) (uint8_t) s[i]) {
            return false;
        }
    }
    return i == n;
}

static bool in_attribute(html_tokenizer* t) {
    return t->return_state == S_ATTR_VALUE_DQ || t->return_state == S_ATTR_VALUE_SQ
           || t->return_state == S_ATTR_VALUE_UQ;
}

static void flush_char_ref(html_tokenizer* t) {
    uint32_t n = HBUF_U32_LEN(&t->temp);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t c = HBUF_U32(&t->temp)[i];
        if (in_attribute(t)) {
            attr_value_char(t, c);
        } else {
            emit_char(t, c);
        }
    }
}

// Case-insensitive (for ASCII letters in s) lookahead from the current
// position, which is the character after the one just consumed.
static bool lookahead(html_tokenizer* t, uint32_t from, const char* s, bool nocase) {
    for (uint32_t i = 0; s[i] != '\0'; i++) {
        if (from + i >= t->len) {
            return false;
        }
        uint32_t c = t->in[from + i];
        uint32_t w = (uint32_t) (uint8_t) s[i];
        if (nocase ? lower(c) != lower(w) : c != w) {
            return false;
        }
    }
    return true;
}

static uint32_t strlen32(const char* s) {
    uint32_t n = 0;
    while (s[n] != '\0') {
        n++;
    }
    return n;
}

// ---- entities ----

static uint32_t entity_len(uint32_t i) {
    return (uint32_t) (g_entity_offsets[i + 1] - g_entity_offsets[i]);
}

// Character k of entity i, or -1 if it is shorter.
static int entity_char(uint32_t i, uint32_t k) {
    return k < entity_len(i) ? (int) (uint8_t) g_entity_names[g_entity_offsets[i] + k] : -1;
}

uint32_t html_entity_match(const uint32_t* in, uint32_t len, uint32_t cp[2]) {
    uint32_t lo = 0;
    uint32_t hi = HTML_ENTITY_COUNT;
    uint32_t best = 0;
    for (uint32_t k = 0; k < len && k < 64; k++) {
        uint32_t c = in[k];
        if (c >= 128) {
            break;
        }
        // Names in [lo, hi) share the first k characters, so their k-th
        // characters (-1 for none) are sorted: binary search both ends.
        uint32_t a = lo;
        uint32_t b = hi;
        while (a < b) {
            uint32_t m = a + (b - a) / 2;
            if (entity_char(m, k) < (int) c) {
                a = m + 1;
            } else {
                b = m;
            }
        }
        uint32_t new_lo = a;
        b = hi;
        while (a < b) {
            uint32_t m = a + (b - a) / 2;
            if (entity_char(m, k) <= (int) c) {
                a = m + 1;
            } else {
                b = m;
            }
        }
        if (new_lo == a) {
            break;
        }
        lo = new_lo;
        hi = a;
        if (entity_len(lo) == k + 1) {
            best = k + 1;
            cp[0] = g_entity_codepoints[lo][0];
            cp[1] = g_entity_codepoints[lo][1];
        }
    }
    return best;
}

// ---- numeric reference replacements (13.2.5.84) ----

static uint32_t c1_replacement(uint32_t c) {
    static const uint16_t table[32] = {
        0x20AC, 0x81,   0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160,
        0x2039, 0x0152, 0x8D,   0x017D, 0x8F,   0x90,   0x2018, 0x2019, 0x201C, 0x201D, 0x2022,
        0x2013, 0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x9D,   0x017E, 0x0178,
    };
    return (c >= 0x80 && c <= 0x9F) ? table[c - 0x80] : c;
}

// ---- the state machine ----

static uint32_t next_char(html_tokenizer* t) {
    if (t->reconsume) {
        t->reconsume = false;
        return t->pos > 0 && t->pos <= t->len ? t->in[t->pos - 1] : EOF_CP;
    }
    if (t->pos >= t->len) {
        t->pos = t->len + 1;  // EOF consumed: a reconsume sees EOF again
        return EOF_CP;
    }
    return t->in[t->pos++];
}

static void reconsume_in(html_tokenizer* t, int state) {
    t->reconsume = true;
    t->state = state;
}

// The end tag name states of RCDATA, RAWTEXT and script data (escaped)
// are the same apart from where "anything else" returns.
static void end_tag_name_state(html_tokenizer* t, uint32_t c, int text_state) {
    if (is_ws(c) && appropriate_end_tag(t)) {
        t->state = S_BEFORE_ATTR_NAME;
    } else if (c == '/' && appropriate_end_tag(t)) {
        t->state = S_SELF_CLOSING;
    } else if (c == '>' && appropriate_end_tag(t)) {
        t->state = S_DATA;
        emit_token(t);
    } else if (is_alpha(c)) {
        put(t, &t->name, lower(c));
        oom(t, hbuf_put_u32(&t->temp, c));
    } else {
        emit_lt_slash_temp(t);
        reconsume_in(t, text_state);
    }
}

static void doctype_eof(html_tokenizer* t) {
    t->tok.force_quirks = true;
    emit_token(t);
    emit_eof(t);
}

static void step(html_tokenizer* t) {
    uint32_t c;
    switch (t->state) {
    case S_DATA:
        c = next_char(t);
        if (c == '&') {
            t->return_state = S_DATA;
            t->state = S_CHAR_REF;
        } else if (c == '<') {
            t->state = S_TAG_OPEN;
        } else if (c == EOF_CP) {
            emit_eof(t);
        } else {
            emit_char(t, c);  // NUL included: the tree builder handles it
        }
        break;
    case S_RCDATA:
        c = next_char(t);
        if (c == '&') {
            t->return_state = S_RCDATA;
            t->state = S_CHAR_REF;
        } else if (c == '<') {
            t->state = S_RCDATA_LT;
        } else if (c == 0) {
            emit_char(t, 0xFFFD);
        } else if (c == EOF_CP) {
            emit_eof(t);
        } else {
            emit_char(t, c);
        }
        break;
    case S_RAWTEXT:
    case S_SCRIPT:
        c = next_char(t);
        if (c == '<') {
            t->state = t->state == S_RAWTEXT ? S_RAWTEXT_LT : S_SCRIPT_LT;
        } else if (c == 0) {
            emit_char(t, 0xFFFD);
        } else if (c == EOF_CP) {
            emit_eof(t);
        } else {
            emit_char(t, c);
        }
        break;
    case S_PLAINTEXT:
        c = next_char(t);
        if (c == 0) {
            emit_char(t, 0xFFFD);
        } else if (c == EOF_CP) {
            emit_eof(t);
        } else {
            emit_char(t, c);
        }
        break;
    case S_TAG_OPEN:
        c = next_char(t);
        if (c == '!') {
            t->state = S_MARKUP_DECL;
        } else if (c == '/') {
            t->state = S_END_TAG_OPEN;
        } else if (is_alpha(c)) {
            reset_tag(t, HTML_TOK_START);
            reconsume_in(t, S_TAG_NAME);
        } else if (c == '?') {
            t->temp.len = 0;
            t->state = S_PI_OPEN;
        } else if (c == EOF_CP) {
            emit_char(t, '<');
            emit_eof(t);
        } else {
            emit_char(t, '<');
            reconsume_in(t, S_DATA);
        }
        break;
    case S_END_TAG_OPEN:
        c = next_char(t);
        if (is_alpha(c)) {
            reset_tag(t, HTML_TOK_END);
            reconsume_in(t, S_TAG_NAME);
        } else if (c == '>') {
            t->state = S_DATA;
        } else if (c == EOF_CP) {
            emit_char(t, '<');
            emit_char(t, '/');
            emit_eof(t);
        } else {
            new_comment(t);
            reconsume_in(t, S_BOGUS_COMMENT);
        }
        break;
    case S_TAG_NAME:
        c = next_char(t);
        if (is_ws(c)) {
            t->state = S_BEFORE_ATTR_NAME;
        } else if (c == '/') {
            t->state = S_SELF_CLOSING;
        } else if (c == '>') {
            t->state = S_DATA;
            emit_token(t);
        } else if (c == 0) {
            put(t, &t->name, 0xFFFD);
        } else if (c == EOF_CP) {
            emit_eof(t);
        } else {
            put(t, &t->name, lower(c));
        }
        break;
    case S_RCDATA_LT:
    case S_RAWTEXT_LT: {
        int text = t->state == S_RCDATA_LT ? S_RCDATA : S_RAWTEXT;
        c = next_char(t);
        if (c == '/') {
            t->temp.len = 0;
            t->state = text == S_RCDATA ? S_RCDATA_END_OPEN : S_RAWTEXT_END_OPEN;
        } else {
            emit_char(t, '<');
            reconsume_in(t, text);
        }
        break;
    }
    case S_RCDATA_END_OPEN:
    case S_RAWTEXT_END_OPEN:
    case S_SCRIPT_END_OPEN:
    case S_SCRIPT_ESC_END_OPEN: {
        int text, name_state;
        if (t->state == S_RCDATA_END_OPEN) {
            text = S_RCDATA;
            name_state = S_RCDATA_END_NAME;
        } else if (t->state == S_RAWTEXT_END_OPEN) {
            text = S_RAWTEXT;
            name_state = S_RAWTEXT_END_NAME;
        } else if (t->state == S_SCRIPT_END_OPEN) {
            text = S_SCRIPT;
            name_state = S_SCRIPT_END_NAME;
        } else {
            text = S_SCRIPT_ESC;
            name_state = S_SCRIPT_ESC_END_NAME;
        }
        c = next_char(t);
        if (is_alpha(c)) {
            reset_tag(t, HTML_TOK_END);
            reconsume_in(t, name_state);
        } else {
            emit_char(t, '<');
            emit_char(t, '/');
            reconsume_in(t, text);
        }
        break;
    }
    case S_RCDATA_END_NAME:
        end_tag_name_state(t, next_char(t), S_RCDATA);
        break;
    case S_RAWTEXT_END_NAME:
        end_tag_name_state(t, next_char(t), S_RAWTEXT);
        break;
    case S_SCRIPT_END_NAME:
        end_tag_name_state(t, next_char(t), S_SCRIPT);
        break;
    case S_SCRIPT_ESC_END_NAME:
        end_tag_name_state(t, next_char(t), S_SCRIPT_ESC);
        break;
    case S_SCRIPT_LT:
        c = next_char(t);
        if (c == '/') {
            t->temp.len = 0;
            t->state = S_SCRIPT_END_OPEN;
        } else if (c == '!') {
            t->state = S_SCRIPT_ESC_START;
            emit_char(t, '<');
            emit_char(t, '!');
        } else {
            emit_char(t, '<');
            reconsume_in(t, S_SCRIPT);
        }
        break;
    case S_SCRIPT_ESC_START:
    case S_SCRIPT_ESC_START_DASH:
        c = next_char(t);
        if (c == '-') {
            t->state = t->state == S_SCRIPT_ESC_START ? S_SCRIPT_ESC_START_DASH : S_SCRIPT_ESC_DASH_DASH;
            emit_char(t, '-');
        } else {
            reconsume_in(t, S_SCRIPT);
        }
        break;
    case S_SCRIPT_ESC:
        c = next_char(t);
        if (c == '-') {
            t->state = S_SCRIPT_ESC_DASH;
            emit_char(t, '-');
        } else if (c == '<') {
            t->state = S_SCRIPT_ESC_LT;
        } else if (c == 0) {
            emit_char(t, 0xFFFD);
        } else if (c == EOF_CP) {
            emit_eof(t);
        } else {
            emit_char(t, c);
        }
        break;
    case S_SCRIPT_ESC_DASH:
        c = next_char(t);
        if (c == '-') {
            t->state = S_SCRIPT_ESC_DASH_DASH;
            emit_char(t, '-');
        } else if (c == '<') {
            t->state = S_SCRIPT_ESC_LT;
        } else if (c == 0) {
            t->state = S_SCRIPT_ESC;
            emit_char(t, 0xFFFD);
        } else if (c == EOF_CP) {
            emit_eof(t);
        } else {
            t->state = S_SCRIPT_ESC;
            emit_char(t, c);
        }
        break;
    case S_SCRIPT_ESC_DASH_DASH:
        c = next_char(t);
        if (c == '-') {
            emit_char(t, '-');
        } else if (c == '<') {
            t->state = S_SCRIPT_ESC_LT;
        } else if (c == '>') {
            t->state = S_SCRIPT;
            emit_char(t, '>');
        } else if (c == 0) {
            t->state = S_SCRIPT_ESC;
            emit_char(t, 0xFFFD);
        } else if (c == EOF_CP) {
            emit_eof(t);
        } else {
            t->state = S_SCRIPT_ESC;
            emit_char(t, c);
        }
        break;
    case S_SCRIPT_ESC_LT:
        c = next_char(t);
        if (c == '/') {
            t->temp.len = 0;
            t->state = S_SCRIPT_ESC_END_OPEN;
        } else if (is_alpha(c)) {
            t->temp.len = 0;
            emit_char(t, '<');
            reconsume_in(t, S_SCRIPT_DESC_START);
        } else {
            emit_char(t, '<');
            reconsume_in(t, S_SCRIPT_ESC);
        }
        break;
    case S_SCRIPT_DESC_START:
    case S_SCRIPT_DESC_END: {
        bool start = t->state == S_SCRIPT_DESC_START;
        c = next_char(t);
        if (is_ws(c) || c == '/' || c == '>') {
            if (temp_is(t, "script")) {
                t->state = start ? S_SCRIPT_DESC : S_SCRIPT_ESC;
            } else {
                t->state = start ? S_SCRIPT_ESC : S_SCRIPT_DESC;
            }
            emit_char(t, c);
        } else if (is_alpha(c)) {
            oom(t, hbuf_put_u32(&t->temp, lower(c)));
            emit_char(t, c);
        } else {
            reconsume_in(t, start ? S_SCRIPT_ESC : S_SCRIPT_DESC);
        }
        break;
    }
    case S_SCRIPT_DESC:
    case S_SCRIPT_DESC_DASH:
    case S_SCRIPT_DESC_DASH_DASH: {
        int s = t->state;
        c = next_char(t);
        if (c == '-') {
            if (s == S_SCRIPT_DESC) {
                t->state = S_SCRIPT_DESC_DASH;
            } else if (s == S_SCRIPT_DESC_DASH) {
                t->state = S_SCRIPT_DESC_DASH_DASH;
            }
            emit_char(t, '-');
        } else if (c == '<') {
            t->state = S_SCRIPT_DESC_LT;
            emit_char(t, '<');
        } else if (c == '>' && s == S_SCRIPT_DESC_DASH_DASH) {
            t->state = S_SCRIPT;
            emit_char(t, '>');
        } else if (c == 0) {
            t->state = S_SCRIPT_DESC;
            emit_char(t, 0xFFFD);
        } else if (c == EOF_CP) {
            emit_eof(t);
        } else {
            t->state = S_SCRIPT_DESC;
            emit_char(t, c);
        }
        break;
    }
    case S_SCRIPT_DESC_LT:
        c = next_char(t);
        if (c == '/') {
            t->temp.len = 0;
            t->state = S_SCRIPT_DESC_END;
            emit_char(t, '/');
        } else {
            reconsume_in(t, S_SCRIPT_DESC);
        }
        break;
    case S_BEFORE_ATTR_NAME:
        c = next_char(t);
        if (is_ws(c)) {
            break;
        } else if (c == '/' || c == '>' || c == EOF_CP) {
            reconsume_in(t, S_AFTER_ATTR_NAME);
        } else if (c == '=') {
            start_attr(t);
            attr_name_char(t, c);
            t->state = S_ATTR_NAME;
        } else {
            start_attr(t);
            reconsume_in(t, S_ATTR_NAME);
        }
        break;
    case S_ATTR_NAME:
        c = next_char(t);
        if (is_ws(c) || c == '/' || c == '>' || c == EOF_CP) {
            finish_attr_name(t);
            reconsume_in(t, S_AFTER_ATTR_NAME);
        } else if (c == '=') {
            finish_attr_name(t);
            t->state = S_BEFORE_ATTR_VALUE;
        } else if (c == 0) {
            attr_name_char(t, 0xFFFD);
        } else {
            attr_name_char(t, lower(c));
        }
        break;
    case S_AFTER_ATTR_NAME:
        c = next_char(t);
        if (is_ws(c)) {
            break;
        } else if (c == '/') {
            t->state = S_SELF_CLOSING;
        } else if (c == '=') {
            t->state = S_BEFORE_ATTR_VALUE;
        } else if (c == '>') {
            t->state = S_DATA;
            emit_token(t);
        } else if (c == EOF_CP) {
            emit_eof(t);
        } else {
            start_attr(t);
            reconsume_in(t, S_ATTR_NAME);
        }
        break;
    case S_BEFORE_ATTR_VALUE:
        c = next_char(t);
        if (is_ws(c)) {
            break;
        } else if (c == '"') {
            t->state = S_ATTR_VALUE_DQ;
        } else if (c == '\'') {
            t->state = S_ATTR_VALUE_SQ;
        } else if (c == '>') {
            t->state = S_DATA;
            emit_token(t);
        } else {
            reconsume_in(t, S_ATTR_VALUE_UQ);
        }
        break;
    case S_ATTR_VALUE_DQ:
    case S_ATTR_VALUE_SQ: {
        uint32_t quote = t->state == S_ATTR_VALUE_DQ ? '"' : '\'';
        c = next_char(t);
        if (c == quote) {
            t->state = S_AFTER_ATTR_VALUE_Q;
        } else if (c == '&') {
            t->return_state = t->state;
            t->state = S_CHAR_REF;
        } else if (c == 0) {
            attr_value_char(t, 0xFFFD);
        } else if (c == EOF_CP) {
            emit_eof(t);
        } else {
            attr_value_char(t, c);
        }
        break;
    }
    case S_ATTR_VALUE_UQ:
        c = next_char(t);
        if (is_ws(c)) {
            t->state = S_BEFORE_ATTR_NAME;
        } else if (c == '&') {
            t->return_state = S_ATTR_VALUE_UQ;
            t->state = S_CHAR_REF;
        } else if (c == '>') {
            t->state = S_DATA;
            emit_token(t);
        } else if (c == 0) {
            attr_value_char(t, 0xFFFD);
        } else if (c == EOF_CP) {
            emit_eof(t);
        } else {
            attr_value_char(t, c);
        }
        break;
    case S_AFTER_ATTR_VALUE_Q:
        c = next_char(t);
        if (is_ws(c)) {
            t->state = S_BEFORE_ATTR_NAME;
        } else if (c == '/') {
            t->state = S_SELF_CLOSING;
        } else if (c == '>') {
            t->state = S_DATA;
            emit_token(t);
        } else if (c == EOF_CP) {
            emit_eof(t);
        } else {
            reconsume_in(t, S_BEFORE_ATTR_NAME);
        }
        break;
    case S_SELF_CLOSING:
        c = next_char(t);
        if (c == '>') {
            t->tok.self_closing = true;
            t->state = S_DATA;
            emit_token(t);
        } else if (c == EOF_CP) {
            emit_eof(t);
        } else {
            reconsume_in(t, S_BEFORE_ATTR_NAME);
        }
        break;
    case S_BOGUS_COMMENT:
        c = next_char(t);
        if (c == '>') {
            t->state = S_DATA;
            emit_token(t);
        } else if (c == EOF_CP) {
            emit_token(t);
            emit_eof(t);
        } else if (c == 0) {
            put(t, &t->data, 0xFFFD);
        } else {
            put(t, &t->data, c);
        }
        break;
    case S_MARKUP_DECL:
        if (lookahead(t, t->pos, "--", false)) {
            t->pos += 2;
            new_comment(t);
            t->state = S_COMMENT_START;
        } else if (lookahead(t, t->pos, "doctype", true)) {
            t->pos += 7;
            t->state = S_DOCTYPE;
        } else if (lookahead(t, t->pos, "[CDATA[", false)) {
            t->pos += 7;
            if (t->foreign_content) {
                t->state = S_CDATA;
            } else {
                new_comment(t);
                oom(t, hbuf_push(&t->data, "[CDATA[", 7));
                t->state = S_BOGUS_COMMENT;
            }
        } else {
            new_comment(t);
            t->state = S_BOGUS_COMMENT;
        }
        break;
    case S_COMMENT_START:
        c = next_char(t);
        if (c == '-') {
            t->state = S_COMMENT_START_DASH;
        } else if (c == '>') {
            t->state = S_DATA;
            emit_token(t);
        } else {
            reconsume_in(t, S_COMMENT);
        }
        break;
    case S_COMMENT_START_DASH:
        c = next_char(t);
        if (c == '-') {
            t->state = S_COMMENT_END;
        } else if (c == '>') {
            t->state = S_DATA;
            emit_token(t);
        } else if (c == EOF_CP) {
            emit_token(t);
            emit_eof(t);
        } else {
            put(t, &t->data, '-');
            reconsume_in(t, S_COMMENT);
        }
        break;
    case S_COMMENT:
        c = next_char(t);
        if (c == '<') {
            put(t, &t->data, c);
            t->state = S_COMMENT_LT;
        } else if (c == '-') {
            t->state = S_COMMENT_END_DASH;
        } else if (c == 0) {
            put(t, &t->data, 0xFFFD);
        } else if (c == EOF_CP) {
            emit_token(t);
            emit_eof(t);
        } else {
            put(t, &t->data, c);
        }
        break;
    case S_COMMENT_LT:
        c = next_char(t);
        if (c == '!') {
            put(t, &t->data, c);
            t->state = S_COMMENT_LT_BANG;
        } else if (c == '<') {
            put(t, &t->data, c);
        } else {
            reconsume_in(t, S_COMMENT);
        }
        break;
    case S_COMMENT_LT_BANG:
        c = next_char(t);
        if (c == '-') {
            t->state = S_COMMENT_LT_BANG_DASH;
        } else {
            reconsume_in(t, S_COMMENT);
        }
        break;
    case S_COMMENT_LT_BANG_DASH:
        c = next_char(t);
        if (c == '-') {
            t->state = S_COMMENT_LT_BANG_DASH_DASH;
        } else {
            reconsume_in(t, S_COMMENT_END_DASH);
        }
        break;
    case S_COMMENT_LT_BANG_DASH_DASH:
        next_char(t);
        reconsume_in(t, S_COMMENT_END);
        break;
    case S_COMMENT_END_DASH:
        c = next_char(t);
        if (c == '-') {
            t->state = S_COMMENT_END;
        } else if (c == EOF_CP) {
            emit_token(t);
            emit_eof(t);
        } else {
            put(t, &t->data, '-');
            reconsume_in(t, S_COMMENT);
        }
        break;
    case S_COMMENT_END:
        c = next_char(t);
        if (c == '>') {
            t->state = S_DATA;
            emit_token(t);
        } else if (c == '!') {
            t->state = S_COMMENT_END_BANG;
        } else if (c == '-') {
            put(t, &t->data, '-');
        } else if (c == EOF_CP) {
            emit_token(t);
            emit_eof(t);
        } else {
            put(t, &t->data, '-');
            put(t, &t->data, '-');
            reconsume_in(t, S_COMMENT);
        }
        break;
    case S_COMMENT_END_BANG:
        c = next_char(t);
        if (c == '-') {
            oom(t, hbuf_push(&t->data, "--!", 3));
            t->state = S_COMMENT_END_DASH;
        } else if (c == '>') {
            t->state = S_DATA;
            emit_token(t);
        } else if (c == EOF_CP) {
            emit_token(t);
            emit_eof(t);
        } else {
            oom(t, hbuf_push(&t->data, "--!", 3));
            reconsume_in(t, S_COMMENT);
        }
        break;
    case S_DOCTYPE:
        c = next_char(t);
        if (is_ws(c)) {
            t->state = S_BEFORE_DOCTYPE_NAME;
        } else if (c == '>') {
            reconsume_in(t, S_BEFORE_DOCTYPE_NAME);
        } else if (c == EOF_CP) {
            new_doctype(t);
            doctype_eof(t);
        } else {
            reconsume_in(t, S_BEFORE_DOCTYPE_NAME);
        }
        break;
    case S_BEFORE_DOCTYPE_NAME:
        c = next_char(t);
        if (is_ws(c)) {
            break;
        }
        new_doctype(t);
        if (c == '>') {
            t->tok.force_quirks = true;
            t->state = S_DATA;
            emit_token(t);
        } else if (c == EOF_CP) {
            doctype_eof(t);
        } else {
            t->tok.has_name = true;
            put(t, &t->name, c == 0 ? 0xFFFD : lower(c));
            t->state = S_DOCTYPE_NAME;
        }
        break;
    case S_DOCTYPE_NAME:
        c = next_char(t);
        if (is_ws(c)) {
            t->state = S_AFTER_DOCTYPE_NAME;
        } else if (c == '>') {
            t->state = S_DATA;
            emit_token(t);
        } else if (c == EOF_CP) {
            doctype_eof(t);
        } else {
            put(t, &t->name, c == 0 ? 0xFFFD : lower(c));
        }
        break;
    case S_AFTER_DOCTYPE_NAME:
        c = next_char(t);
        if (is_ws(c)) {
            break;
        } else if (c == '>') {
            t->state = S_DATA;
            emit_token(t);
        } else if (c == EOF_CP) {
            doctype_eof(t);
        } else if (lookahead(t, t->pos - 1, "public", true)) {
            t->pos += 5;
            t->state = S_AFTER_DOCTYPE_PUBLIC_KW;
        } else if (lookahead(t, t->pos - 1, "system", true)) {
            t->pos += 5;
            t->state = S_AFTER_DOCTYPE_SYSTEM_KW;
        } else {
            t->tok.force_quirks = true;
            reconsume_in(t, S_BOGUS_DOCTYPE);
        }
        break;
    case S_AFTER_DOCTYPE_PUBLIC_KW:
    case S_BEFORE_DOCTYPE_PUBLIC_ID:
    case S_AFTER_DOCTYPE_SYSTEM_KW:
    case S_BEFORE_DOCTYPE_SYSTEM_ID: {
        bool is_public = t->state == S_AFTER_DOCTYPE_PUBLIC_KW || t->state == S_BEFORE_DOCTYPE_PUBLIC_ID;
        bool keyword = t->state == S_AFTER_DOCTYPE_PUBLIC_KW || t->state == S_AFTER_DOCTYPE_SYSTEM_KW;
        c = next_char(t);
        if (is_ws(c)) {
            if (keyword) {
                t->state = is_public ? S_BEFORE_DOCTYPE_PUBLIC_ID : S_BEFORE_DOCTYPE_SYSTEM_ID;
            }
        } else if (c == '"' || c == '\'') {
            if (is_public) {
                t->tok.has_public = true;
                t->public_id.len = 0;
                t->state = c == '"' ? S_DOCTYPE_PUBLIC_ID_DQ : S_DOCTYPE_PUBLIC_ID_SQ;
            } else {
                t->tok.has_system = true;
                t->system_id.len = 0;
                t->state = c == '"' ? S_DOCTYPE_SYSTEM_ID_DQ : S_DOCTYPE_SYSTEM_ID_SQ;
            }
        } else if (c == '>') {
            t->tok.force_quirks = true;
            t->state = S_DATA;
            emit_token(t);
        } else if (c == EOF_CP) {
            doctype_eof(t);
        } else {
            t->tok.force_quirks = true;
            reconsume_in(t, S_BOGUS_DOCTYPE);
        }
        break;
    }
    case S_DOCTYPE_PUBLIC_ID_DQ:
    case S_DOCTYPE_PUBLIC_ID_SQ:
    case S_DOCTYPE_SYSTEM_ID_DQ:
    case S_DOCTYPE_SYSTEM_ID_SQ: {
        bool is_public = t->state == S_DOCTYPE_PUBLIC_ID_DQ || t->state == S_DOCTYPE_PUBLIC_ID_SQ;
        uint32_t quote = (t->state == S_DOCTYPE_PUBLIC_ID_DQ || t->state == S_DOCTYPE_SYSTEM_ID_DQ) ? '"' : '\'';
        hbuf* b = is_public ? &t->public_id : &t->system_id;
        c = next_char(t);
        if (c == quote) {
            t->state = is_public ? S_AFTER_DOCTYPE_PUBLIC_ID : S_AFTER_DOCTYPE_SYSTEM_ID;
        } else if (c == 0) {
            put(t, b, 0xFFFD);
        } else if (c == '>') {
            t->tok.force_quirks = true;
            t->state = S_DATA;
            emit_token(t);
        } else if (c == EOF_CP) {
            doctype_eof(t);
        } else {
            put(t, b, c);
        }
        break;
    }
    case S_AFTER_DOCTYPE_PUBLIC_ID:
    case S_BETWEEN_DOCTYPE_IDS: {
        bool after = t->state == S_AFTER_DOCTYPE_PUBLIC_ID;
        c = next_char(t);
        if (is_ws(c)) {
            if (after) {
                t->state = S_BETWEEN_DOCTYPE_IDS;
            }
        } else if (c == '>') {
            t->state = S_DATA;
            emit_token(t);
        } else if (c == '"' || c == '\'') {
            t->tok.has_system = true;
            t->system_id.len = 0;
            t->state = c == '"' ? S_DOCTYPE_SYSTEM_ID_DQ : S_DOCTYPE_SYSTEM_ID_SQ;
        } else if (c == EOF_CP) {
            doctype_eof(t);
        } else {
            t->tok.force_quirks = true;
            reconsume_in(t, S_BOGUS_DOCTYPE);
        }
        break;
    }
    case S_AFTER_DOCTYPE_SYSTEM_ID:
        c = next_char(t);
        if (is_ws(c)) {
            break;
        } else if (c == '>') {
            t->state = S_DATA;
            emit_token(t);
        } else if (c == EOF_CP) {
            doctype_eof(t);
        } else {
            reconsume_in(t, S_BOGUS_DOCTYPE);  // force-quirks stays as it is
        }
        break;
    case S_BOGUS_DOCTYPE:
        c = next_char(t);
        if (c == '>') {
            t->state = S_DATA;
            emit_token(t);
        } else if (c == EOF_CP) {
            emit_token(t);
            emit_eof(t);
        }
        break;
    case S_CDATA:
        c = next_char(t);
        if (c == ']') {
            t->state = S_CDATA_BRACKET;
        } else if (c == EOF_CP) {
            emit_eof(t);
        } else {
            emit_char(t, c);
        }
        break;
    case S_CDATA_BRACKET:
        c = next_char(t);
        if (c == ']') {
            t->state = S_CDATA_END;
        } else {
            emit_char(t, ']');
            reconsume_in(t, S_CDATA);
        }
        break;
    case S_CDATA_END:
        c = next_char(t);
        if (c == ']') {
            emit_char(t, ']');
        } else if (c == '>') {
            t->state = S_DATA;
        } else {
            emit_char(t, ']');
            emit_char(t, ']');
            reconsume_in(t, S_CDATA);
        }
        break;
    case S_PI_OPEN:
        c = next_char(t);
        if (is_alpha(c) || c == '_') {
            reconsume_in(t, S_PI_TARGET);
        } else if (c == EOF_CP) {
            emit_eof(t);
        } else {
            new_comment(t);
            put(t, &t->data, '?');
            reconsume_in(t, S_BOGUS_COMMENT);
        }
        break;
    case S_PI_TARGET:
        c = next_char(t);
        if (is_ws(c) || c == '?' || c == '>') {
            // The target, ASCII-lowercased, decides xml / xml-stylesheet.
            bool reserved = false;
            uint32_t n = HBUF_U32_LEN(&t->temp);
            static const char k_xml[] = "xml";
            static const char k_xss[] = "xml-stylesheet";
            for (int which = 0; which < 2 && !reserved; which++) {
                const char* w = which == 0 ? k_xml : k_xss;
                uint32_t wl = strlen32(w);
                if (wl != n) {
                    continue;
                }
                bool same = true;
                for (uint32_t i = 0; i < n && same; i++) {
                    same = lower(HBUF_U32(&t->temp)[i]) == (uint32_t) (uint8_t) w[i];
                }
                reserved = same;
            }
            if (reserved) {
                new_comment(t);
                put(t, &t->data, '?');
                for (uint32_t i = 0; i < n; i++) {
                    put(t, &t->data, HBUF_U32(&t->temp)[i]);
                }
                reconsume_in(t, S_BOGUS_COMMENT);
            } else {
                t->tok.type = HTML_TOK_PI;
                t->name.len = 0;
                t->data.len = 0;
                for (uint32_t i = 0; i < n; i++) {
                    put(t, &t->name, HBUF_U32(&t->temp)[i]);
                }
                reconsume_in(t, S_AFTER_PI_TARGET);
            }
        } else if (is_alnum(c) || c == '-' || c == '_') {
            oom(t, hbuf_put_u32(&t->temp, c));
        } else if (c == EOF_CP) {
            emit_eof(t);
        } else {
            new_comment(t);
            put(t, &t->data, '?');
            for (uint32_t i = 0; i < HBUF_U32_LEN(&t->temp); i++) {
                put(t, &t->data, HBUF_U32(&t->temp)[i]);
            }
            reconsume_in(t, S_BOGUS_COMMENT);
        }
        break;
    case S_AFTER_PI_TARGET:
        c = next_char(t);
        if (!is_ws(c)) {
            reconsume_in(t, S_PI_DATA);
        }
        break;
    case S_PI_DATA:
        c = next_char(t);
        if (c == '?') {
            t->state = S_PI_QUESTION;
        } else if (c == '>') {
            t->state = S_DATA;
            emit_token(t);
        } else if (c == EOF_CP) {
            emit_eof(t);
        } else {
            put(t, &t->data, c);
        }
        break;
    case S_PI_QUESTION:
        c = next_char(t);
        if (c == '>') {
            t->state = S_DATA;
            emit_token(t);
        } else if (c == EOF_CP) {
            emit_eof(t);
        } else {
            put(t, &t->data, '?');
            reconsume_in(t, S_PI_DATA);
        }
        break;
    case S_CHAR_REF:
        t->temp.len = 0;
        oom(t, hbuf_put_u32(&t->temp, '&'));
        c = next_char(t);
        if (is_alnum(c)) {
            reconsume_in(t, S_NAMED_CHAR_REF);
        } else if (c == '#') {
            oom(t, hbuf_put_u32(&t->temp, c));
            t->state = S_NUMERIC_CHAR_REF;
        } else {
            flush_char_ref(t);
            reconsume_in(t, t->return_state);
        }
        break;
    case S_NAMED_CHAR_REF: {
        // The reconsumed alphanumeric is in[pos - 1].
        t->reconsume = false;
        uint32_t start = t->pos - 1;
        uint32_t cp[2];
        uint32_t n = html_entity_match(t->in + start, t->len - start, cp);
        if (n > 0) {
            for (uint32_t i = 0; i < n; i++) {
                oom(t, hbuf_put_u32(&t->temp, t->in[start + i]));
            }
            t->pos = start + n;
            uint32_t last = t->in[start + n - 1];
            uint32_t next = t->pos < t->len ? t->in[t->pos] : EOF_CP;
            if (in_attribute(t) && last != ';' && (next == '=' || is_alnum(next))) {
                flush_char_ref(t);
                t->state = t->return_state;
            } else {
                t->temp.len = 0;
                oom(t, hbuf_put_u32(&t->temp, cp[0]));
                if (cp[1] != 0) {
                    oom(t, hbuf_put_u32(&t->temp, cp[1]));
                }
                flush_char_ref(t);
                t->state = t->return_state;
            }
        } else {
            t->pos = start;  // nothing consumed beyond the '&'
            flush_char_ref(t);
            t->state = S_AMBIGUOUS_AMP;
        }
        break;
    }
    case S_AMBIGUOUS_AMP:
        c = next_char(t);
        if (is_alnum(c)) {
            if (in_attribute(t)) {
                attr_value_char(t, c);
            } else {
                emit_char(t, c);
            }
        } else {
            reconsume_in(t, t->return_state);
        }
        break;
    case S_NUMERIC_CHAR_REF:
        t->char_ref_code = 0;
        t->char_ref_overflow = false;
        c = next_char(t);
        if (c == 'x' || c == 'X') {
            oom(t, hbuf_put_u32(&t->temp, c));
            t->state = S_HEX_REF_START;
        } else if (is_digit(c)) {
            reconsume_in(t, S_DEC_REF);
        } else {
            flush_char_ref(t);
            reconsume_in(t, t->return_state);
        }
        break;
    case S_HEX_REF_START:
        c = next_char(t);
        if (is_hex(c)) {
            reconsume_in(t, S_HEX_REF);
        } else {
            flush_char_ref(t);
            reconsume_in(t, t->return_state);
        }
        break;
    case S_HEX_REF:
    case S_DEC_REF: {
        bool hex = t->state == S_HEX_REF;
        c = next_char(t);
        uint32_t digit;
        if (is_digit(c)) {
            digit = c - '0';
        } else if (hex && c >= 'A' && c <= 'F') {
            digit = c - 0x37;
        } else if (hex && c >= 'a' && c <= 'f') {
            digit = c - 0x57;
        } else if (c == ';') {
            t->state = S_NUMERIC_REF_END;
            break;
        } else {
            reconsume_in(t, S_NUMERIC_REF_END);
            break;
        }
        // Past 0x10FFFF the value only matters as "too big".
        if (t->char_ref_code > 0x10FFFF) {
            t->char_ref_overflow = true;
        } else {
            t->char_ref_code = t->char_ref_code * (hex ? 16 : 10) + digit;
        }
        break;
    }
    case S_NUMERIC_REF_END: {
        // Consumes nothing: a reconsume pending from the previous state
        // stays for the return state.
        uint32_t code = t->char_ref_code;
        if (code == 0 || code > 0x10FFFF || t->char_ref_overflow || (code >= 0xD800 && code <= 0xDFFF)) {
            code = 0xFFFD;
        } else {
            code = c1_replacement(code);
        }
        t->temp.len = 0;
        oom(t, hbuf_put_u32(&t->temp, code));
        flush_char_ref(t);
        t->state = t->return_state;
        break;
    }
    default:
        emit_eof(t);
        break;
    }
}

// ---- input ----

typedef struct {
    uint32_t* out;
    uint32_t n;
    bool after_cr;
} decode_out;

static void decoded(decode_out* d, uint32_t c) {
    if (c == '\n' && d->after_cr) {
        d->after_cr = false;
        return;  // CR LF: the CR already became the LF
    }
    d->after_cr = c == '\r';
    d->out[d->n++] = c == '\r' ? '\n' : c;
}

uint32_t html_decode_utf8(const uint8_t* in, uint32_t len, uint32_t* out) {
    decode_out d = {out, 0, false};
    uint32_t i = 0;
    if (len >= 3 && in[0] == 0xEF && in[1] == 0xBB && in[2] == 0xBF) {
        i = 3;
    }
    uint32_t cp = 0;
    uint32_t needed = 0;
    uint32_t seen = 0;
    uint8_t lo = 0x80;
    uint8_t hi = 0xBF;
    while (i < len) {
        uint8_t b = in[i];
        if (needed == 0) {
            i++;
            if (b < 0x80) {
                decoded(&d, b);
            } else if (b >= 0xC2 && b <= 0xDF) {
                needed = 1;
                cp = b & 0x1F;
            } else if (b >= 0xE0 && b <= 0xEF) {
                if (b == 0xE0) {
                    lo = 0xA0;
                } else if (b == 0xED) {
                    hi = 0x9F;
                }
                needed = 2;
                cp = b & 0x0F;
            } else if (b >= 0xF0 && b <= 0xF4) {
                if (b == 0xF0) {
                    lo = 0x90;
                } else if (b == 0xF4) {
                    hi = 0x8F;
                }
                needed = 3;
                cp = b & 0x07;
            } else {
                decoded(&d, 0xFFFD);
            }
            continue;
        }
        if (b < lo || b > hi) {
            // The sequence so far is one error; the byte starts over.
            needed = 0;
            seen = 0;
            lo = 0x80;
            hi = 0xBF;
            decoded(&d, 0xFFFD);
            continue;
        }
        i++;
        lo = 0x80;
        hi = 0xBF;
        cp = (cp << 6) | (b & 0x3F);
        if (++seen == needed) {
            decoded(&d, cp);
            needed = 0;
            seen = 0;
        }
    }
    if (needed != 0) {
        decoded(&d, 0xFFFD);
    }
    return d.n;
}

void html_tokenizer_init(html_tokenizer* t, const uint32_t* in, uint32_t len) {
    uint8_t* p = (uint8_t*) t;
    for (uint32_t i = 0; i < sizeof(*t); i++) {
        p[i] = 0;
    }
    t->in = in;
    t->len = len;
    t->state = S_DATA;
    t->pending = -1;
}

void html_tokenizer_free(html_tokenizer* t) {
    hbuf_free(&t->chars);
    hbuf_free(&t->out_chars);
    hbuf_free(&t->name);
    hbuf_free(&t->data);
    hbuf_free(&t->public_id);
    hbuf_free(&t->system_id);
    hbuf_free(&t->attrs);
    hbuf_free(&t->attr_bytes);
    hbuf_free(&t->attr_out);
    hbuf_free(&t->attr_hash);
    hbuf_free(&t->temp);
    hbuf_free(&t->last_start_tag);
}

void html_tokenizer_set_state(html_tokenizer* t, html_tokenizer_state s) {
    static const uint8_t map[] = {S_DATA, S_RCDATA, S_RAWTEXT, S_SCRIPT, S_PLAINTEXT, S_CDATA};
    t->state = map[s];
}

void html_tokenizer_set_last_start_tag(html_tokenizer* t, const char* name, uint32_t len) {
    t->last_start_tag.len = 0;
    oom(t, hbuf_push(&t->last_start_tag, name, len));
}

const html_token* html_tokenizer_next(html_tokenizer* t) {
    while (t->pending < 0 && !t->eof_emitted) {
        if (t->out_of_memory) {
            t->eof_emitted = true;
            break;
        }
        step(t);
    }
    if (t->chars.len > 0) {
        // Swap the run out so more characters can collect behind it.
        hbuf tmp = t->out_chars;
        t->out_chars = t->chars;
        t->chars = tmp;
        t->chars.len = 0;
        t->char_tok.type = HTML_TOK_CHARS;
        t->char_tok.chars = HBUF_U32(&t->out_chars);
        t->char_tok.char_count = HBUF_U32_LEN(&t->out_chars);
        return &t->char_tok;
    }
    if (t->pending >= 0) {
        t->pending = -1;
        return &t->tok;
    }
    t->eof_tok.type = HTML_TOK_EOF;
    return &t->eof_tok;
}
