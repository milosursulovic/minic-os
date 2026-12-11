// Selectors Level 4 (selectors.h): parsing, specificity, matching.

#include "selectors.h"
#include "../html/tags.h"

// ---- helpers ----

static uint32_t slen(const char* s) {
    uint32_t n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

static uint8_t lower(uint8_t c) {
    return c >= 'A' && c <= 'Z' ? (uint8_t) (c + 32) : c;
}

static bool eq(const char* a, uint32_t al, const char* b, uint32_t bl, bool ci) {
    if (al != bl) {
        return false;
    }
    for (uint32_t i = 0; i < al; i++) {
        uint8_t x = (uint8_t) a[i];
        uint8_t y = (uint8_t) b[i];
        if (ci) {
            x = lower(x);
            y = lower(y);
        }
        if (x != y) {
            return false;
        }
    }
    return true;
}

static char* lower_dup(arena* mem, const char* s, uint32_t len) {
    char* o = (char*) arena_alloc(mem, len + 1);
    if (o == NULL) {
        return NULL;
    }
    for (uint32_t i = 0; i < len; i++) {
        o[i] = (char) lower((uint8_t) s[i]);
    }
    return o;
}

static uint32_t trim_end(const css_tokens* ts, uint32_t i, uint32_t end) {
    while (end > i && ts->t[end - 1].type == CT_WS) {
        end--;
    }
    return end;
}

static uint32_t spec_add(uint32_t a, uint32_t b) {
    uint32_t x = ((a >> 20) & 1023) + ((b >> 20) & 1023);
    uint32_t y = ((a >> 10) & 1023) + ((b >> 10) & 1023);
    uint32_t z = (a & 1023) + (b & 1023);
    x = x > 1023 ? 1023 : x;
    y = y > 1023 ? 1023 : y;
    z = z > 1023 ? 1023 : z;
    return (x << 20) | (y << 10) | z;
}

static uint32_t list_max_spec(const css_selector_list* l) {
    uint32_t m = 0;
    for (uint32_t i = 0; l != NULL && i < l->n; i++) {
        if (l->s[i].specificity > m) {
            m = l->s[i].specificity;
        }
    }
    return m;
}

// ---- parsing ----

typedef struct {
    arena* mem;
    const css_tokens* ts;
    const css_selector_parse_ctx* ctx;
    hbuf* st;      // scratch, used as a stack: compounds' simples, lists' selectors
    uint32_t depth;  // nesting of :is() and friends (bounds the C stack)
    bool oom;
} sel_parser;

static css_selector_list* parse_list(sel_parser* p, uint32_t i, uint32_t end, bool forgiving, bool relative);

typedef struct {
    char name[22];
    uint8_t pc;
} pc_name;

static const pc_name g_pseudo_classes[] = {
    {"active", PC_ACTIVE},
    {"any-link", PC_ANY_LINK},
    {"autofill", PC_NEVER},
    {"checked", PC_CHECKED},
    {"default", PC_DEFAULT},
    {"defined", PC_DEFINED},
    {"disabled", PC_DISABLED},
    {"empty", PC_EMPTY},
    {"enabled", PC_ENABLED},
    {"first-child", PC_FIRST_CHILD},
    {"first-of-type", PC_FIRST_OF_TYPE},
    {"focus", PC_FOCUS},
    {"focus-visible", PC_FOCUS_VISIBLE},
    {"focus-within", PC_FOCUS_WITHIN},
    {"fullscreen", PC_NEVER},
    {"hover", PC_HOVER},
    {"in-range", PC_IN_RANGE},
    {"indeterminate", PC_INDETERMINATE},
    {"invalid", PC_INVALID},
    {"last-child", PC_LAST_CHILD},
    {"last-of-type", PC_LAST_OF_TYPE},
    {"link", PC_LINK},
    {"modal", PC_NEVER},
    {"only-child", PC_ONLY_CHILD},
    {"only-of-type", PC_ONLY_OF_TYPE},
    {"open", PC_OPEN},
    {"optional", PC_OPTIONAL},
    {"out-of-range", PC_OUT_OF_RANGE},
    {"placeholder-shown", PC_PLACEHOLDER_SHOWN},
    {"popover-open", PC_NEVER},
    {"read-only", PC_READ_ONLY},
    {"read-write", PC_READ_WRITE},
    {"required", PC_REQUIRED},
    {"root", PC_ROOT},
    {"scope", PC_SCOPE},
    {"target", PC_TARGET},
    {"user-invalid", PC_NEVER},
    {"user-valid", PC_NEVER},
    {"valid", PC_VALID},
    {"visited", PC_VISITED},
    {"-webkit-autofill", PC_NEVER},
    {"host", PC_NEVER},
    {"closed", PC_NEVER},
    {"playing", PC_NEVER},
    {"paused", PC_NEVER},
    {"target-within", PC_NEVER},
    {"local-link", PC_NEVER},
};

typedef struct {
    char name[24];
    uint8_t pe;
} pe_name;

static const pe_name g_pseudo_elements[] = {
    {"after", PE_AFTER},           {"backdrop", PE_BACKDROP},
    {"before", PE_BEFORE},         {"file-selector-button", PE_OTHER},
    {"first-letter", PE_FIRST_LETTER}, {"first-line", PE_FIRST_LINE},
    {"marker", PE_MARKER},         {"placeholder", PE_PLACEHOLDER},
    {"selection", PE_SELECTION},   {"target-text", PE_OTHER},
    {"cue", PE_OTHER},             {"grammar-error", PE_OTHER},
    {"spelling-error", PE_OTHER},  {"checkmark", PE_OTHER},
    {"picker-icon", PE_OTHER},     {"details-content", PE_OTHER},
};

static bool add_simple(sel_parser* p, const css_simple* s) {
    if (!hbuf_push(p->st, s, sizeof(*s))) {
        p->oom = true;
        return false;
    }
    return true;
}

// An+B (CSS Syntax 6.2) over [i, end); sets *a, *b. Returns the index after
// it (before an "of"), or 0 on failure.
static uint32_t parse_anb(const css_tokens* ts, uint32_t i, uint32_t end, int32_t* a, int32_t* b) {
    i = css_skip_ws(ts, i, end);
    if (i >= end) {
        return 0;
    }
    const css_token* t = &ts->t[i];
    // "odd" / "even" / integer
    if (css_is_ident(t, "odd")) {
        *a = 2;
        *b = 1;
        return i + 1;
    }
    if (css_is_ident(t, "even")) {
        *a = 2;
        *b = 0;
        return i + 1;
    }
    if (t->type == CT_NUMBER && (t->flags & CTF_INTEGER)) {
        *a = 0;
        *b = (int32_t) t->num;
        return i + 1;
    }
    // Work out A and what follows "n" from the first token(s).
    int32_t A;
    const char* rest = NULL;  // what came after the "n" in the same token
    uint32_t rest_len = 0;
    uint32_t k = i + 1;
    if (t->type == CT_DIMENSION && (t->flags & CTF_INTEGER) && t->ulen >= 1 && lower((uint8_t) t->u[0]) == 'n') {
        A = (int32_t) t->num;
        rest = t->u + 1;
        rest_len = t->ulen - 1;
    } else if (t->type == CT_IDENT && t->len >= 1
               && (lower((uint8_t) t->s[0]) == 'n' || (t->len >= 2 && t->s[0] == '-' && lower((uint8_t) t->s[1]) == 'n'))) {
        bool neg = t->s[0] == '-';
        A = neg ? -1 : 1;
        rest = t->s + (neg ? 2 : 1);
        rest_len = t->len - (neg ? 2 : 1);
    } else if (css_is_delim(t, '+') && i + 1 < end && ts->t[i + 1].type == CT_IDENT && ts->t[i + 1].len >= 1
               && lower((uint8_t) ts->t[i + 1].s[0]) == 'n') {
        A = 1;
        rest = ts->t[i + 1].s + 1;
        rest_len = ts->t[i + 1].len - 1;
        k = i + 2;
    } else {
        return 0;
    }
    if (rest_len == 0) {
        // "An" then optionally: ['+'|'-'] signless-integer, or a signed integer.
        uint32_t j = css_skip_ws(ts, k, end);
        if (j >= end || css_is_ident(&ts->t[j], "of")) {
            *a = A;
            *b = 0;
            return k;
        }
        const css_token* u = &ts->t[j];
        if (u->type == CT_NUMBER && (u->flags & CTF_INTEGER) && (u->flags & CTF_SIGN)) {
            *a = A;
            *b = (int32_t) u->num;
            return j + 1;
        }
        if (css_is_delim(u, '+') || css_is_delim(u, '-')) {
            uint32_t m = css_skip_ws(ts, j + 1, end);
            if (m < end && ts->t[m].type == CT_NUMBER && (ts->t[m].flags & CTF_INTEGER)
                && !(ts->t[m].flags & CTF_SIGN)) {
                *a = A;
                *b = (int32_t) ts->t[m].num * (css_is_delim(u, '-') ? -1 : 1);
                return m + 1;
            }
            return 0;
        }
        *a = A;
        *b = 0;
        return k;
    }
    if (rest[0] != '-') {
        return 0;
    }
    if (rest_len == 1) {
        // "An-" then a signless integer.
        uint32_t m = css_skip_ws(ts, k, end);
        if (m < end && ts->t[m].type == CT_NUMBER && (ts->t[m].flags & CTF_INTEGER) && !(ts->t[m].flags & CTF_SIGN)) {
            *a = A;
            *b = -(int32_t) ts->t[m].num;
            return m + 1;
        }
        return 0;
    }
    // "An-<digits>"
    int32_t v = 0;
    for (uint32_t q = 1; q < rest_len; q++) {
        if (rest[q] < '0' || rest[q] > '9') {
            return 0;
        }
        v = v * 10 + (rest[q] - '0');
    }
    *a = A;
    *b = -v;
    return k;
}

// One compound selector starting at *pos. Returns false if invalid.
static bool parse_compound(sel_parser* p, uint32_t* pos, uint32_t end, css_compound* out, uint32_t* spec,
                           uint8_t* pseudo) {
    const css_tokens* ts = p->ts;
    uint32_t i = *pos;
    uint32_t mark = p->st->len;
    *spec = 0;
    bool any = false;
    // Type selector, with an optional namespace prefix.
    {
        const css_token* t = &ts->t[i];
        int ns = -1;  // -1: no prefix written
        uint32_t k = i;
        if (k + 1 < end && css_is_delim(&ts->t[k + 1], '|')
            && (t->type == CT_IDENT || css_is_delim(t, '*'))
            && (k + 2 < end && (ts->t[k + 2].type == CT_IDENT || css_is_delim(&ts->t[k + 2], '*')))) {
            ns = css_is_delim(t, '*') ? 0 : css_ieq(t->s, t->len, "svg") ? 2 : css_ieq(t->s, t->len, "math") ? 3 : 1;
            k += 2;
        } else if (css_is_delim(t, '|') && k + 1 < end
                   && (ts->t[k + 1].type == CT_IDENT || css_is_delim(&ts->t[k + 1], '*'))) {
            ns = 4;  // no namespace: never matches an element here
            k += 1;
        }
        const css_token* n = &ts->t[k];
        if (n->type == CT_IDENT || css_is_delim(n, '*')) {
            css_simple s = {0};
            s.ns = ns >= 0 ? (uint8_t) ns : p->ctx->default_ns;
            if (n->type == CT_IDENT) {
                s.kind = SS_TYPE;
                s.name = n->s;
                s.name_len = n->len;
                s.value = lower_dup(p->mem, n->s, n->len);
                s.value_len = n->len;
                *spec = spec_add(*spec, 1);
            } else {
                s.kind = SS_UNIVERSAL;
            }
            if (s.kind == SS_UNIVERSAL && s.ns == 0) {
                // a plain "*" with no namespace adds nothing
            } else if (!add_simple(p, &s)) {
                return false;
            }
            i = k + 1;
            any = true;
        } else if (ns >= 0) {
            return false;
        }
    }
    for (;;) {
        if (i >= end) {
            break;
        }
        const css_token* t = &ts->t[i];
        css_simple s = {0};
        if (t->type == CT_HASH && (t->flags & CTF_ID)) {
            s.kind = SS_ID;
            s.name = t->s;
            s.name_len = t->len;
            *spec = spec_add(*spec, 1u << 20);
            i++;
        } else if (css_is_delim(t, '.') && i + 1 < end && ts->t[i + 1].type == CT_IDENT) {
            s.kind = SS_CLASS;
            s.name = ts->t[i + 1].s;
            s.name_len = ts->t[i + 1].len;
            *spec = spec_add(*spec, 1u << 10);
            i += 2;
        } else if (css_is_delim(t, '&')) {
            if (p->ctx->parent == NULL) {
                // & at the top level means :scope, with zero specificity.
                s.kind = SS_PSEUDO;
                s.pc = PC_SCOPE;
            } else {
                s.kind = SS_IS;
                s.sub = (css_selector_list*) p->ctx->parent;
                *spec = spec_add(*spec, list_max_spec(p->ctx->parent));
            }
            i++;
        } else if (t->type == CT_LBRACKET) {
            uint32_t e = t->end;
            uint32_t k = css_skip_ws(ts, i + 1, e);
            // [ns|]name
            if (k + 1 < e && css_is_delim(&ts->t[k + 1], '|') && !(k + 2 < e && ts->t[k + 2].type == CT_DELIM)
                && (ts->t[k].type == CT_IDENT || css_is_delim(&ts->t[k], '*'))) {
                k += 2;
            } else if (k < e && css_is_delim(&ts->t[k], '|') && k + 1 < e && ts->t[k + 1].type == CT_IDENT) {
                k += 1;
            }
            if (k >= e || ts->t[k].type != CT_IDENT) {
                return false;
            }
            s.kind = SS_ATTR;
            s.name = lower_dup(p->mem, ts->t[k].s, ts->t[k].len);
            s.name_len = ts->t[k].len;
            k = css_skip_ws(ts, k + 1, e);
            if (k < e) {
                const css_token* o = &ts->t[k];
                if (css_is_delim(o, '=')) {
                    s.op = ATTR_EQ;
                    k++;
                } else if (o->type == CT_DELIM && k + 1 < e && css_is_delim(&ts->t[k + 1], '=')) {
                    switch (o->cp) {
                    case '~':
                        s.op = ATTR_INCLUDES;
                        break;
                    case '|':
                        s.op = ATTR_DASH;
                        break;
                    case '^':
                        s.op = ATTR_PREFIX;
                        break;
                    case '$':
                        s.op = ATTR_SUFFIX;
                        break;
                    case '*':
                        s.op = ATTR_SUBSTR;
                        break;
                    default:
                        return false;
                    }
                    k += 2;
                } else {
                    return false;
                }
                k = css_skip_ws(ts, k, e);
                if (k >= e || (ts->t[k].type != CT_IDENT && ts->t[k].type != CT_STRING)) {
                    return false;
                }
                s.value = ts->t[k].s;
                s.value_len = ts->t[k].len;
                k = css_skip_ws(ts, k + 1, e);
                if (k < e && ts->t[k].type == CT_IDENT && ts->t[k].len == 1) {
                    if (lower((uint8_t) ts->t[k].s[0]) == 'i') {
                        s.ci = 1;
                    } else if (lower((uint8_t) ts->t[k].s[0]) == 's') {
                        s.ci = 2;
                    } else {
                        return false;
                    }
                    k = css_skip_ws(ts, k + 1, e);
                }
                if (k != e) {
                    return false;
                }
            } else {
                s.op = ATTR_EXISTS;
            }
            *spec = spec_add(*spec, 1u << 10);
            i = e + 1;
        } else if (t->type == CT_COLON) {
            bool element = i + 1 < end && ts->t[i + 1].type == CT_COLON;
            uint32_t k = i + (element ? 2 : 1);
            if (k >= end) {
                return false;
            }
            const css_token* n = &ts->t[k];
            if (element || (n->type == CT_IDENT
                            && (css_ieq(n->s, n->len, "before") || css_ieq(n->s, n->len, "after")
                                || css_ieq(n->s, n->len, "first-line") || css_ieq(n->s, n->len, "first-letter")))) {
                // A pseudo-element.
                uint8_t pe = PE_NONE;
                if (n->type == CT_IDENT) {
                    for (uint32_t q = 0; q < sizeof(g_pseudo_elements) / sizeof(g_pseudo_elements[0]); q++) {
                        if (css_ieq(n->s, n->len, g_pseudo_elements[q].name)) {
                            pe = g_pseudo_elements[q].pe;
                        }
                    }
                    if (pe == PE_NONE && n->len > 8 && css_ieq(n->s, 8, "-webkit-")) {
                        pe = PE_OTHER;
                    }
                } else if (n->type == CT_FUNCTION
                           && (css_ieq(n->s, n->len, "part") || css_ieq(n->s, n->len, "slotted")
                               || css_ieq(n->s, n->len, "highlight") || css_ieq(n->s, n->len, "picker")
                               || css_ieq(n->s, n->len, "view-transition-group"))) {
                    pe = PE_OTHER;
                }
                if (pe == PE_NONE || *pseudo != PE_NONE) {
                    return false;
                }
                *pseudo = pe;
                *spec = spec_add(*spec, 1);
                i = css_next(ts, k);
                any = true;
                continue;
            }
            if (n->type == CT_IDENT) {
                bool found = false;
                for (uint32_t q = 0; q < sizeof(g_pseudo_classes) / sizeof(g_pseudo_classes[0]); q++) {
                    if (css_ieq(n->s, n->len, g_pseudo_classes[q].name)) {
                        s.kind = SS_PSEUDO;
                        s.pc = g_pseudo_classes[q].pc;
                        found = true;
                    }
                }
                if (!found && css_ieq(n->s, n->len, "heading")) {
                    s.kind = SS_HEADING;
                    s.a = 0x7E;  // levels 1-6
                    found = true;
                }
                if (!found) {
                    return false;
                }
                *spec = spec_add(*spec, 1u << 10);
                i = k + 1;
            } else if (n->type == CT_FUNCTION) {
                uint32_t e = n->end;
                if (css_ieq(n->s, n->len, "not") || css_ieq(n->s, n->len, "is") || css_ieq(n->s, n->len, "where")
                    || css_ieq(n->s, n->len, "matches") || css_ieq(n->s, n->len, "-webkit-any")
                    || css_ieq(n->s, n->len, "has")) {
                    bool is_not = css_ieq(n->s, n->len, "not");
                    bool has = css_ieq(n->s, n->len, "has");
                    bool where = css_ieq(n->s, n->len, "where");
                    css_selector_list* l = parse_list(p, k + 1, e, !is_not && !has, has);
                    if (l == NULL) {
                        return false;
                    }
                    s.kind = is_not ? SS_NOT : has ? SS_HAS : SS_IS;
                    s.op = where ? 1 : 0;
                    s.sub = l;
                    if (!where) {
                        *spec = spec_add(*spec, list_max_spec(l));
                    }
                } else if (css_ieq(n->s, n->len, "nth-child") || css_ieq(n->s, n->len, "nth-last-child")
                           || css_ieq(n->s, n->len, "nth-of-type") || css_ieq(n->s, n->len, "nth-last-of-type")) {
                    bool last = css_ieq(n->s, n->len, "nth-last-child") || css_ieq(n->s, n->len, "nth-last-of-type");
                    bool of_type = css_ieq(n->s, n->len, "nth-of-type") || css_ieq(n->s, n->len, "nth-last-of-type");
                    s.kind = SS_NTH;
                    s.op = (uint8_t) ((last ? 1 : 0) | (of_type ? 2 : 0));
                    uint32_t after = parse_anb(ts, k + 1, e, &s.a, &s.b);
                    if (after == 0) {
                        return false;
                    }
                    after = css_skip_ws(ts, after, e);
                    if (after < e) {
                        if (of_type || !css_is_ident(&ts->t[after], "of")) {
                            return false;
                        }
                        s.sub = parse_list(p, after + 1, e, false, false);
                        if (s.sub == NULL) {
                            return false;
                        }
                        *spec = spec_add(*spec, list_max_spec(s.sub));
                    }
                    *spec = spec_add(*spec, 1u << 10);
                } else if (css_ieq(n->s, n->len, "lang")) {
                    uint32_t q = css_skip_ws(ts, k + 1, e);
                    if (q >= e || (ts->t[q].type != CT_IDENT && ts->t[q].type != CT_STRING)) {
                        return false;
                    }
                    s.kind = SS_LANG;
                    s.value = ts->t[q].s;
                    s.value_len = ts->t[q].len;
                    *spec = spec_add(*spec, 1u << 10);
                } else if (css_ieq(n->s, n->len, "dir")) {
                    uint32_t q = css_skip_ws(ts, k + 1, e);
                    if (q >= e || !(css_is_ident(&ts->t[q], "ltr") || css_is_ident(&ts->t[q], "rtl"))) {
                        return false;
                    }
                    s.kind = SS_DIR;
                    s.a = css_is_ident(&ts->t[q], "rtl") ? 1 : 0;
                    *spec = spec_add(*spec, 1u << 10);
                } else if (css_ieq(n->s, n->len, "heading")) {
                    s.kind = SS_HEADING;
                    for (uint32_t q = k + 1; q < e; q++) {
                        if (ts->t[q].type == CT_NUMBER && ts->t[q].num >= 1 && ts->t[q].num <= 30) {
                            s.a |= 1 << (int) ts->t[q].num;
                        }
                    }
                    *spec = spec_add(*spec, 1u << 10);
                } else if (css_ieq(n->s, n->len, "host") || css_ieq(n->s, n->len, "host-context")
                           || css_ieq(n->s, n->len, "state") || css_ieq(n->s, n->len, "active-view-transition-type")) {
                    s.kind = SS_PSEUDO;
                    s.pc = PC_NEVER;
                    *spec = spec_add(*spec, 1u << 10);
                } else {
                    return false;
                }
                i = e + 1;
            } else {
                return false;
            }
        } else {
            break;
        }
        if (*pseudo != PE_NONE && s.kind != SS_PSEUDO) {
            return false;  // only user-action pseudo-classes after a pseudo-element
        }
        if (!add_simple(p, &s)) {
            return false;
        }
        any = true;
    }
    if (!any) {
        return false;
    }
    uint32_t n = (p->st->len - mark) / sizeof(css_simple);
    out->n = n;
    out->s = NULL;
    if (n > 0) {
        out->s = (css_simple*) arena_alloc(p->mem, sizeof(css_simple) * n);
        if (out->s == NULL) {
            p->oom = true;
            return false;
        }
        const css_simple* src = (const css_simple*) (p->st->p + mark);
        for (uint32_t k = 0; k < n; k++) {
            out->s[k] = src[k];
        }
    }
    p->st->len = mark;
    *pos = i;
    return true;
}

static bool has_amp(const css_tokens* ts, uint32_t i, uint32_t end) {
    for (uint32_t k = i; k < end; k++) {
        if (css_is_delim(&ts->t[k], '&')) {
            return true;
        }
    }
    return false;
}

// nest: a top-level selector of a nested style rule; one with no & is
// relative to the parent rule's selectors ("& " or "& > " prepended).
static bool parse_complex(sel_parser* p, uint32_t i, uint32_t end, bool relative, bool nest, css_selector* out) {
    const css_tokens* ts = p->ts;
    i = css_skip_ws(ts, i, end);
    end = trim_end(ts, i, end);
    if (i >= end) {
        return false;
    }
    css_compound comps[64];
    uint32_t n = 0;
    uint32_t spec = 0;
    uint8_t pseudo = PE_NONE;
    uint8_t comb = COMB_DESCENDANT;
    out->relative = 0;
    if (nest && !has_amp(ts, i, end)) {
        css_simple* amp = (css_simple*) arena_alloc(p->mem, sizeof(css_simple));
        if (amp == NULL) {
            p->oom = true;
            return false;
        }
        amp->kind = SS_IS;
        amp->sub = (css_selector_list*) p->ctx->parent;
        comps[0].n = 1;
        comps[0].s = amp;
        comps[0].comb = COMB_DESCENDANT;
        spec = list_max_spec(p->ctx->parent);
        n = 1;
        const css_token* t = &ts->t[i];
        if (css_is_delim(t, '>') || css_is_delim(t, '+') || css_is_delim(t, '~')) {
            comb = css_is_delim(t, '>') ? COMB_CHILD : css_is_delim(t, '+') ? COMB_NEXT : COMB_SUBSEQUENT;
            i = css_skip_ws(ts, i + 1, end);
            if (i >= end) {
                return false;
            }
        }
    } else if (relative) {
        const css_token* t = &ts->t[i];
        if (css_is_delim(t, '>') || css_is_delim(t, '+') || css_is_delim(t, '~')) {
            comb = css_is_delim(t, '>') ? COMB_CHILD : css_is_delim(t, '+') ? COMB_NEXT : COMB_SUBSEQUENT;
            i = css_skip_ws(ts, i + 1, end);
        }
        out->relative = (uint8_t) (comb + 1);
    }
    for (;;) {
        if (n == 64) {
            return false;
        }
        uint32_t cs;
        if (pseudo != PE_NONE) {
            return false;  // a pseudo-element must be in the last compound
        }
        if (!parse_compound(p, &i, end, &comps[n], &cs, &pseudo)) {
            return false;
        }
        comps[n].comb = n == 0 ? COMB_DESCENDANT : comb;
        spec = spec_add(spec, cs);
        n++;
        if (i >= end) {
            break;
        }
        // A combinator: whitespace and/or one of > + ~.
        bool ws = ts->t[i].type == CT_WS;
        i = css_skip_ws(ts, i, end);
        const css_token* t = &ts->t[i];
        if (css_is_delim(t, '>') || css_is_delim(t, '+') || css_is_delim(t, '~')) {
            comb = css_is_delim(t, '>') ? COMB_CHILD : css_is_delim(t, '+') ? COMB_NEXT : COMB_SUBSEQUENT;
            i = css_skip_ws(ts, i + 1, end);
        } else if (ws) {
            comb = COMB_DESCENDANT;
        } else {
            return false;
        }
        if (i >= end) {
            return false;
        }
    }
    out->n = n;
    out->c = (css_compound*) arena_alloc(p->mem, sizeof(css_compound) * n);
    if (out->c == NULL) {
        p->oom = true;
        return false;
    }
    for (uint32_t k = 0; k < n; k++) {
        out->c[k] = comps[k];
    }
    out->specificity = spec;
    out->pseudo = pseudo;
    return true;
}

static css_selector_list* parse_list_nest(sel_parser* p, uint32_t i, uint32_t end, bool forgiving, bool relative,
                                          bool nest);

static css_selector_list* parse_list(sel_parser* p, uint32_t i, uint32_t end, bool forgiving, bool relative) {
    return parse_list_nest(p, i, end, forgiving, relative, false);
}

static css_selector_list* parse_list_nest(sel_parser* p, uint32_t i, uint32_t end, bool forgiving, bool relative,
                                          bool nest) {
    const css_tokens* ts = p->ts;
    if (p->depth >= 32) {
        return NULL;
    }
    p->depth++;
    uint32_t mark = p->st->len;
    uint32_t n = 0;
    uint32_t start = i;
    bool bad = false;
    for (uint32_t k = i; k <= end; k = k >= end ? end + 1 : css_next(ts, k) < end ? css_next(ts, k) : end) {
        if (k == end || ts->t[k].type == CT_COMMA) {
            css_selector s;
            bool ok = parse_complex(p, start, k, relative, nest, &s);
            p->st->len = mark + n * (uint32_t) sizeof(css_selector);  // drop what a failed parse left
            if (ok) {
                if (!hbuf_push(p->st, &s, sizeof(s))) {
                    p->oom = true;
                } else {
                    n++;
                }
            } else if (!forgiving) {
                bad = true;
                break;
            }
            start = k + 1;
        }
    }
    css_selector_list* l = NULL;
    if (!bad && !p->oom && (n > 0 || forgiving)) {
        l = (css_selector_list*) arena_alloc(p->mem, sizeof(css_selector_list));
        if (l != NULL) {
            l->n = n;
            l->s = n ? (css_selector*) arena_alloc(p->mem, sizeof(css_selector) * n) : NULL;
            if (n && l->s == NULL) {
                l = NULL;
            } else {
                const css_selector* src = (const css_selector*) (p->st->p + mark);
                for (uint32_t q = 0; q < n; q++) {
                    l->s[q] = src[q];
                }
            }
        }
    }
    p->st->len = mark;
    p->depth--;
    return l;
}

css_selector_list* css_parse_selector_list(arena* mem, const css_tokens* ts, uint32_t i, uint32_t end,
                                           const css_selector_parse_ctx* ctx) {
    sel_parser p = {0};
    p.mem = mem;
    p.ts = ts;
    p.ctx = ctx;
    hbuf own = {0};
    p.st = ctx->scratch != NULL ? ctx->scratch : &own;
    css_selector_list* l = parse_list_nest(&p, i, end, false, false, ctx->parent != NULL);
    hbuf_free(&own);
    return p.oom ? NULL : l;
}

// ---- matching ----

static bool is_element(const dom_node* n) {
    return n != NULL && n->type == DOM_ELEMENT;
}

static const dom_node* parent_element(const dom_node* el) {
    return is_element(el->parent) ? el->parent : NULL;
}

static const dom_node* prev_element(const dom_node* el) {
    for (const dom_node* n = el->prev; n != NULL; n = n->prev) {
        if (n->type == DOM_ELEMENT) {
            return n;
        }
    }
    return NULL;
}

static const dom_node* next_element(const dom_node* el) {
    for (const dom_node* n = el->next; n != NULL; n = n->next) {
        if (n->type == DOM_ELEMENT) {
            return n;
        }
    }
    return NULL;
}

static bool is_html(const dom_node* el, uint16_t tag) {
    return el->ns == DOM_NS_HTML && el->tag == tag;
}

static const dom_attr* attr(const dom_node* el, const char* name) {
    return dom_get_attr(el, name);
}

static bool attr_is(const dom_node* el, const char* name, const char* lower_value) {
    const dom_attr* a = attr(el, name);
    return a != NULL && css_ieq(a->value, a->value_len, lower_value);
}

static bool ws_char(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

static bool includes_word(const char* v, uint32_t vl, const char* w, uint32_t wl, bool ci) {
    if (wl == 0) {
        return false;
    }
    for (uint32_t i = 0; i < wl; i++) {
        if (ws_char(w[i])) {
            return false;
        }
    }
    uint32_t i = 0;
    while (i < vl) {
        while (i < vl && ws_char(v[i])) {
            i++;
        }
        uint32_t s = i;
        while (i < vl && !ws_char(v[i])) {
            i++;
        }
        if (i > s && eq(v + s, i - s, w, wl, ci)) {
            return true;
        }
    }
    return false;
}

bool css_has_class(const dom_node* el, const char* cls, uint32_t len, bool quirks) {
    const dom_attr* a = attr(el, "class");
    return a != NULL && includes_word(a->value, a->value_len, cls, len, quirks);
}

// HTML attributes whose values selectors compare ASCII case-insensitively.
static const char g_ci_attrs[] =
    "accept\0accept-charset\0align\0alink\0axis\0bgcolor\0charset\0checked\0clear\0codetype\0color\0compact\0"
    "declare\0defer\0dir\0direction\0disabled\0enctype\0face\0frame\0hreflang\0http-equiv\0lang\0language\0link\0"
    "media\0method\0multiple\0nohref\0noresize\0noshade\0nowrap\0readonly\0rel\0rev\0rules\0scope\0scrolling\0"
    "selected\0shape\0target\0text\0type\0valign\0valuetype\0vlink\0";

static bool ci_attr(const char* name, uint32_t len) {
    uint32_t i = 0;
    while (i < sizeof(g_ci_attrs) - 1) {
        uint32_t n = slen(g_ci_attrs + i);
        if (eq(name, len, g_ci_attrs + i, n, false)) {
            return true;
        }
        i += n + 1;
    }
    return false;
}

static bool match_attr(const css_simple* s, const dom_node* el) {
    // The attribute by local name (HTML attribute names are lowercase; for
    // foreign elements compare case-insensitively too - close enough).
    for (uint32_t k = 0; k < el->attr_count; k++) {
        const dom_attr* a = &el->attrs[k];
        if (!eq(a->name, a->name_len, s->name, s->name_len, el->ns != DOM_NS_HTML)) {
            continue;
        }
        if (s->op == ATTR_EXISTS) {
            return true;
        }
        bool ci = s->ci == 1 || (s->ci == 0 && el->ns == DOM_NS_HTML && ci_attr(s->name, s->name_len));
        const char* v = a->value;
        uint32_t vl = a->value_len;
        const char* w = s->value;
        uint32_t wl = s->value_len;
        switch (s->op) {
        case ATTR_EQ:
            return eq(v, vl, w, wl, ci);
        case ATTR_INCLUDES:
            return includes_word(v, vl, w, wl, ci);
        case ATTR_DASH:
            return eq(v, vl, w, wl, ci) || (vl > wl && v[wl] == '-' && eq(v, wl, w, wl, ci));
        case ATTR_PREFIX:
            return wl > 0 && vl >= wl && eq(v, wl, w, wl, ci);
        case ATTR_SUFFIX:
            return wl > 0 && vl >= wl && eq(v + vl - wl, wl, w, wl, ci);
        case ATTR_SUBSTR:
            if (wl == 0) {
                return false;
            }
            for (uint32_t q = 0; q + wl <= vl; q++) {
                if (eq(v + q, wl, w, wl, ci)) {
                    return true;
                }
            }
            return false;
        default:
            return false;
        }
    }
    return false;
}

static bool same_type(const dom_node* a, const dom_node* b) {
    return a->ns == b->ns && eq(a->name, a->name_len, b->name, b->name_len, false);
}

static bool match_list(const css_selector_list* l, const dom_node* el, const css_match_ctx* ctx);

// Takes one unit of match work; false once the budget is spent.
static bool spend(const css_match_ctx* ctx) {
    if (ctx->budget == NULL) {
        return true;
    }
    if (*ctx->budget == 0) {
        return false;
    }
    (*ctx->budget)--;
    return true;
}

static bool match_nth(const css_simple* s, const dom_node* el, const css_match_ctx* ctx) {
    if (!is_element(el->parent) && (el->parent == NULL || el->parent->type != DOM_DOCUMENT)
        && el->parent != NULL && el->parent->type != DOM_FRAGMENT) {
        return false;
    }
    bool last = (s->op & 1) != 0;
    bool of_type = (s->op & 2) != 0;
    int64_t index;
    if (s->sub == NULL) {
        index = el->sib[(of_type ? 2 : 0) + (last ? 1 : 0)];  // css_index_siblings()
    } else {
        // "of S": count the siblings S matches (each one budgeted).
        if (!match_list(s->sub, el, ctx)) {
            return false;
        }
        index = 1;
        for (const dom_node* n = last ? next_element(el) : prev_element(el); n != NULL;
             n = last ? next_element(n) : prev_element(n)) {
            if (!spend(ctx)) {
                return false;
            }
            if (match_list(s->sub, n, ctx)) {
                index++;
            }
        }
    }
    int64_t a = s->a;
    int64_t b = s->b;
    if (a == 0) {
        return index == b;
    }
    int64_t diff = index - b;
    return diff % a == 0 && diff / a >= 0;
}

static uint32_t type_hash(const dom_node* el) {
    uint32_t h = 2166136261u ^ el->ns;
    for (uint32_t k = 0; k < el->name_len; k++) {
        h = (h ^ (uint8_t) el->name[k]) * 16777619u;
    }
    return h;
}

typedef struct {
    const dom_node* type;  // the first sibling of this type
    uint32_t count;
} type_slot;

static type_slot* type_find(type_slot* t, uint32_t mask, const dom_node* el) {
    uint32_t h = type_hash(el) & mask;
    while (t[h].type != NULL && !same_type(t[h].type, el)) {
        h = (h + 1) & mask;
    }
    return &t[h];
}

// One parent's element children: two passes, a hash of types sized to them.
static bool index_children(dom_node* parent, hbuf* scratch) {
    uint32_t n = 0;
    for (dom_node* c = parent->first; c != NULL; c = c->next) {
        if (c->type == DOM_ELEMENT) {
            c->sib[0] = ++n;
        }
    }
    if (n == 0) {
        return true;
    }
    uint32_t size = 4;
    while (size < 2 * n) {
        size *= 2;
    }
    scratch->len = 0;
    if (!hbuf_reserve(scratch, size * (uint32_t) sizeof(type_slot))) {
        return false;
    }
    type_slot* t = (type_slot*) scratch->p;
    for (uint32_t k = 0; k < size; k++) {
        t[k] = (type_slot){NULL, 0};
    }
    for (dom_node* c = parent->first; c != NULL; c = c->next) {
        if (c->type == DOM_ELEMENT) {
            type_slot* e = type_find(t, size - 1, c);
            e->type = e->type != NULL ? e->type : c;
            c->sib[2] = ++e->count;
        }
    }
    for (dom_node* c = parent->first; c != NULL; c = c->next) {
        if (c->type == DOM_ELEMENT) {
            c->sib[1] = n - c->sib[0] + 1;
            c->sib[3] = type_find(t, size - 1, c)->count - c->sib[2] + 1;
        }
    }
    return true;
}

bool css_index_siblings(dom_node* root, hbuf* scratch, uint32_t* elements) {
    // Pre-order, without recursion; every node with children is indexed once.
    dom_node* n = root;
    *elements = 0;
    while (n != NULL) {
        *elements += n->type == DOM_ELEMENT;
        if (n->first != NULL) {
            if (!index_children(n, scratch)) {
                return false;
            }
            n = n->first;
            continue;
        }
        while (n != root && n->next == NULL) {
            n = n->parent;
        }
        n = n == root ? NULL : n->next;
    }
    return true;
}

static bool is_form_control(const dom_node* el) {
    return el->ns == DOM_NS_HTML
           && (el->tag == TAG_BUTTON || el->tag == TAG_INPUT || el->tag == TAG_SELECT || el->tag == TAG_TEXTAREA);
}

static bool name_is(const dom_node* el, const char* name) {
    return el->ns == DOM_NS_HTML && eq(el->name, el->name_len, name, slen(name), false);
}

static bool is_disabled(const dom_node* el) {
    if (el->ns != DOM_NS_HTML) {
        return false;
    }
    if (el->tag == TAG_OPTION) {
        if (attr(el, "disabled")) {
            return true;
        }
        const dom_node* p = parent_element(el);
        return p != NULL && is_html(p, TAG_OPTGROUP) && attr(p, "disabled") != NULL;
    }
    if (el->tag == TAG_OPTGROUP) {
        return attr(el, "disabled") != NULL;
    }
    if (!is_form_control(el) && el->tag != TAG_FIELDSET) {
        return false;
    }
    if (attr(el, "disabled")) {
        return true;
    }
    // A disabled fieldset ancestor disables it, unless it's inside that
    // fieldset's first legend.
    const dom_node* child = el;
    for (const dom_node* p = parent_element(el); p != NULL; child = p, p = parent_element(p)) {
        if (is_html(p, TAG_FIELDSET) && attr(p, "disabled")) {
            const dom_node* first_legend = NULL;
            for (const dom_node* c = p->first; c != NULL; c = c->next) {
                if (c->type == DOM_ELEMENT && name_is(c, "legend")) {
                    first_legend = c;
                    break;
                }
            }
            if (child != first_legend) {
                return true;
            }
        }
    }
    return false;
}

static bool can_be_disabled(const dom_node* el) {
    return el->ns == DOM_NS_HTML
           && (is_form_control(el) || el->tag == TAG_FIELDSET || el->tag == TAG_OPTGROUP || el->tag == TAG_OPTION);
}

static bool input_type(const dom_node* el, const char* t) {
    const dom_attr* a = attr(el, "type");
    if (a == NULL) {
        return css_ieq("text", 4, t);
    }
    return css_ieq(a->value, a->value_len, t);
}

static bool option_selected(const dom_node* el) {
    if (attr(el, "selected")) {
        return true;
    }
    // The first option of a single-selection select with none selected.
    const dom_node* sel = NULL;
    for (const dom_node* p = parent_element(el); p != NULL; p = parent_element(p)) {
        if (is_html(p, TAG_SELECT)) {
            sel = p;
            break;
        }
        if (!is_html(p, TAG_OPTGROUP)) {
            return false;
        }
    }
    if (sel == NULL || attr(sel, "multiple")) {
        return false;
    }
    const dom_attr* size = attr(sel, "size");
    if (size != NULL && size->value_len > 0 && !(size->value_len == 1 && size->value[0] == '1')) {
        return false;
    }
    // Walk the select's options in order.
    const dom_node* n = sel->first;
    while (n != NULL) {
        if (n->type == DOM_ELEMENT && is_html(n, TAG_OPTION)) {
            if (attr(n, "selected")) {
                return false;
            }
        }
        if (n->first != NULL && n->type == DOM_ELEMENT && is_html(n, TAG_OPTGROUP)) {
            n = n->first;
            continue;
        }
        while (n != NULL && n->next == NULL && n->parent != sel) {
            n = n->parent;
        }
        n = n != NULL ? n->next : NULL;
    }
    // None selected: the first option.
    n = sel->first;
    while (n != NULL) {
        if (n->type == DOM_ELEMENT && is_html(n, TAG_OPTION)) {
            return n == el;
        }
        if (n->first != NULL && n->type == DOM_ELEMENT && is_html(n, TAG_OPTGROUP)) {
            n = n->first;
            continue;
        }
        while (n != NULL && n->next == NULL && n->parent != sel) {
            n = n->parent;
        }
        n = n != NULL ? n->next : NULL;
    }
    return false;
}

static bool text_input(const dom_node* el) {
    static const char types[] = "text\0search\0url\0tel\0email\0password\0date\0month\0week\0time\0datetime-local\0number\0";
    if (!is_html(el, TAG_INPUT)) {
        return false;
    }
    const dom_attr* a = attr(el, "type");
    if (a == NULL) {
        return true;
    }
    uint32_t i = 0;
    while (i < sizeof(types) - 1) {
        uint32_t n = slen(types + i);
        if (css_ieq(a->value, a->value_len, types + i)) {
            return true;
        }
        i += n + 1;
    }
    // An unknown type is the Text state.
    static const char known[] =
        "hidden\0checkbox\0radio\0file\0submit\0image\0reset\0button\0range\0color\0";
    i = 0;
    while (i < sizeof(known) - 1) {
        uint32_t n = slen(known + i);
        if (css_ieq(a->value, a->value_len, known + i)) {
            return false;
        }
        i += n + 1;
    }
    return true;
}

static bool read_write(const dom_node* el) {
    if (text_input(el) || is_html(el, TAG_TEXTAREA)) {
        return !attr(el, "readonly") && !is_disabled(el);
    }
    for (const dom_node* p = el; p != NULL; p = parent_element(p)) {
        const dom_attr* ce = attr(p, "contenteditable");
        if (ce != NULL) {
            return ce->value_len == 0 || css_ieq(ce->value, ce->value_len, "true")
                   || css_ieq(ce->value, ce->value_len, "plaintext-only");
        }
    }
    return false;
}

static bool empty_value(const dom_node* el) {
    if (is_html(el, TAG_TEXTAREA)) {
        for (const dom_node* c = el->first; c != NULL; c = c->next) {
            if (c->type == DOM_TEXT && c->data_len > 0) {
                return false;
            }
        }
        return true;
    }
    const dom_attr* v = attr(el, "value");
    return v == NULL || v->value_len == 0;
}

static bool lang_matches(const dom_node* el, const char* range, uint32_t rl) {
    for (const dom_node* p = el; p != NULL; p = parent_element(p)) {
        const dom_attr* a = NULL;
        for (uint32_t k = 0; k < p->attr_count; k++) {
            if (eq(p->attrs[k].name, p->attrs[k].name_len, "lang", 4, false)) {
                a = &p->attrs[k];
                if (p->attrs[k].ns == DOM_ATTR_XML) {
                    break;  // xml:lang wins
                }
            }
        }
        if (a != NULL) {
            return eq(a->value, a->value_len, range, rl, true)
                   || (a->value_len > rl && a->value[rl] == '-' && eq(a->value, rl, range, rl, true));
        }
    }
    return false;
}

static bool is_rtl(const dom_node* el) {
    for (const dom_node* p = el; p != NULL; p = parent_element(p)) {
        if (attr_is(p, "dir", "rtl")) {
            return true;
        }
        if (attr_is(p, "dir", "ltr")) {
            return false;
        }
    }
    return false;
}

static bool match_pseudo(const css_simple* s, const dom_node* el, const css_match_ctx* ctx) {
    switch (s->pc) {
    case PC_ROOT:
        return el->parent != NULL && el->parent->type == DOM_DOCUMENT;
    case PC_EMPTY:
        for (const dom_node* c = el->first; c != NULL; c = c->next) {
            if (c->type == DOM_ELEMENT || (c->type == DOM_TEXT && c->data_len > 0)) {
                return false;
            }
        }
        return true;
    case PC_FIRST_CHILD:
        return prev_element(el) == NULL && el->parent != NULL;
    case PC_LAST_CHILD:
        return next_element(el) == NULL && el->parent != NULL;
    case PC_ONLY_CHILD:
        return prev_element(el) == NULL && next_element(el) == NULL && el->parent != NULL;
    case PC_FIRST_OF_TYPE:
    case PC_LAST_OF_TYPE:
    case PC_ONLY_OF_TYPE: {
        bool first = el->sib[2] == 1;  // css_index_siblings()
        bool last = el->sib[3] == 1;
        return s->pc == PC_FIRST_OF_TYPE ? first : s->pc == PC_LAST_OF_TYPE ? last : first && last;
    }
    case PC_LINK:
    case PC_ANY_LINK:
        return (is_html(el, TAG_A) || is_html(el, TAG_AREA)) && attr(el, "href") != NULL;
    case PC_CHECKED:
        if (is_html(el, TAG_INPUT) && (input_type(el, "checkbox") || input_type(el, "radio"))) {
            return attr(el, "checked") != NULL;
        }
        return is_html(el, TAG_OPTION) && option_selected(el);
    case PC_DEFAULT:
        if (is_html(el, TAG_INPUT) && (input_type(el, "checkbox") || input_type(el, "radio"))) {
            return attr(el, "checked") != NULL;
        }
        return is_html(el, TAG_OPTION) && attr(el, "selected") != NULL;
    case PC_DISABLED:
        return can_be_disabled(el) && is_disabled(el);
    case PC_ENABLED:
        return can_be_disabled(el) && !is_disabled(el);
    case PC_REQUIRED:
    case PC_OPTIONAL: {
        bool fc = is_html(el, TAG_INPUT) || is_html(el, TAG_SELECT) || is_html(el, TAG_TEXTAREA);
        bool req = fc && attr(el, "required") != NULL;
        return fc && (s->pc == PC_REQUIRED ? req : !req);
    }
    case PC_READ_WRITE:
        return read_write(el);
    case PC_READ_ONLY:
        return !read_write(el);
    case PC_PLACEHOLDER_SHOWN:
        return (text_input(el) || is_html(el, TAG_TEXTAREA)) && attr(el, "placeholder") != NULL && empty_value(el);
    case PC_INDETERMINATE:
        return name_is(el, "progress") && attr(el, "value") == NULL;
    case PC_DEFINED:
        for (uint32_t k = 0; k < el->name_len; k++) {
            if (el->name[k] == '-') {
                return el->ns != DOM_NS_HTML;
            }
        }
        return true;
    case PC_SCOPE:
        return ctx->scope != NULL ? el == ctx->scope : (el->parent != NULL && el->parent->type == DOM_DOCUMENT);
    case PC_VALID:
    case PC_INVALID: {
        bool fc = is_html(el, TAG_INPUT) || is_html(el, TAG_SELECT) || is_html(el, TAG_TEXTAREA)
                  || is_html(el, TAG_FORM) || is_html(el, TAG_FIELDSET);
        if (!fc) {
            return false;
        }
        bool invalid = false;
        if (is_html(el, TAG_INPUT) || is_html(el, TAG_TEXTAREA)) {
            invalid = attr(el, "required") != NULL && empty_value(el) && !is_disabled(el);
        }
        return s->pc == PC_VALID ? !invalid : invalid;
    }
    case PC_OPEN:
        return (name_is(el, "details") || name_is(el, "dialog")) && attr(el, "open") != NULL;
    case PC_IN_RANGE:
    case PC_OUT_OF_RANGE:
    case PC_VISITED:
    case PC_HOVER:
    case PC_ACTIVE:
    case PC_FOCUS:
    case PC_FOCUS_VISIBLE:
    case PC_FOCUS_WITHIN:
    case PC_TARGET:
    case PC_NEVER:
    default:
        return false;
    }
}

static bool match_complex(const css_selector* sel, int idx, const dom_node* el, const css_match_ctx* ctx);

// :has(): any element in the relative selector's reach matches it.
static bool match_has(const css_selector_list* l, const dom_node* subject, const css_match_ctx* ctx) {
    css_match_ctx c = *ctx;
    c.has_subject = subject;
    for (uint32_t k = 0; k < l->n; k++) {
        const css_selector* s = &l->s[k];
        uint8_t comb = (uint8_t) (s->relative - 1);
        // Candidates: descendants (for ' ' and '>'), or following siblings
        // and their descendants (for '+' and '~').
        const dom_node* root = comb == COMB_DESCENDANT || comb == COMB_CHILD ? subject : subject->parent;
        const dom_node* n = comb == COMB_DESCENDANT || comb == COMB_CHILD ? subject->first : subject->next;
        while (n != NULL) {
            if (!spend(ctx)) {
                return false;
            }
            if (n->type == DOM_ELEMENT && match_complex(s, (int) s->n - 1, n, &c)) {
                return true;
            }
            if (n->first != NULL && (comb == COMB_DESCENDANT || comb == COMB_SUBSEQUENT || comb == COMB_NEXT)) {
                n = n->first;
                continue;
            }
            while (n != NULL && n->next == NULL) {
                n = n->parent;
                if (n == root || n == NULL) {
                    n = NULL;
                    break;
                }
            }
            if (n != NULL) {
                n = n->next;
            }
        }
    }
    return false;
}

static bool match_simple(const css_simple* s, const dom_node* el, const css_match_ctx* ctx) {
    switch (s->kind) {
    case SS_TYPE:
        if ((s->ns == 1 && el->ns != DOM_NS_HTML) || (s->ns == 2 && el->ns != DOM_NS_SVG)
            || (s->ns == 3 && el->ns != DOM_NS_MATHML) || s->ns == 4) {
            return false;
        }
        // In an HTML document every element's name compares ASCII
        // case-insensitively (as Chromium does for SVG/MathML too).
        if (el->ns == DOM_NS_HTML) {
            return eq(el->name, el->name_len, s->value, s->value_len, false);
        }
        return eq(el->name, el->name_len, s->name, s->name_len, true);
    case SS_UNIVERSAL:
        return !((s->ns == 1 && el->ns != DOM_NS_HTML) || (s->ns == 2 && el->ns != DOM_NS_SVG)
                 || (s->ns == 3 && el->ns != DOM_NS_MATHML) || s->ns == 4);
    case SS_ID: {
        const dom_attr* a = attr(el, "id");
        return a != NULL && eq(a->value, a->value_len, s->name, s->name_len, ctx->quirks);
    }
    case SS_CLASS:
        return css_has_class(el, s->name, s->name_len, ctx->quirks);
    case SS_ATTR:
        return match_attr(s, el);
    case SS_PSEUDO:
        return match_pseudo(s, el, ctx);
    case SS_NTH:
        return match_nth(s, el, ctx);
    case SS_NOT:
        return !match_list(s->sub, el, ctx);
    case SS_IS:
        return match_list(s->sub, el, ctx);
    case SS_HAS:
        return match_has(s->sub, el, ctx);
    case SS_LANG:
        return lang_matches(el, s->value, s->value_len);
    case SS_DIR:
        return is_rtl(el) == (s->a == 1);
    case SS_HEADING:
        if (el->ns == DOM_NS_HTML && el->tag >= TAG_H1 && el->tag <= TAG_H6) {
            return (s->a >> (el->tag - TAG_H1 + 1)) & 1;
        }
        return false;
    case SS_ANCHOR:
        return el == ctx->has_subject;
    }
    return false;
}

static bool match_compound(const css_compound* c, const dom_node* el, const css_match_ctx* ctx) {
    for (uint32_t k = 0; k < c->n; k++) {
        if (!match_simple(&c->s[k], el, ctx)) {
            return false;
        }
    }
    return true;
}

// Does the :has() subject stand in relation comb to el (el's left side)?
static bool anchored(uint8_t comb, const dom_node* el, const dom_node* subject) {
    switch (comb) {
    case COMB_CHILD:
        return el->parent == subject;
    case COMB_DESCENDANT:
        for (const dom_node* p = el->parent; p != NULL; p = p->parent) {
            if (p == subject) {
                return true;
            }
        }
        return false;
    case COMB_NEXT:
        return prev_element(el) == subject;
    case COMB_SUBSEQUENT:
        for (const dom_node* p = prev_element(el); p != NULL; p = prev_element(p)) {
            if (p == subject) {
                return true;
            }
        }
        return false;
    }
    return false;
}

// How a complex selector failed (WebKit's pruning): FAIL_SIBLINGS - no
// earlier sibling of this element can match either; FAIL_ALL - no
// ancestor (or their siblings) can. With them, a descendant or subsequent
// combinator gives up instead of retrying every ancestor/sibling for each
// candidate the combinator to its right tries, which is exponential.
enum { M_MATCH, M_FAIL_LOCAL, M_FAIL_SIBLINGS, M_FAIL_ALL };

static int match_from(const css_selector* sel, int idx, const dom_node* el, const css_match_ctx* ctx) {
    if (!spend(ctx)) {
        return M_FAIL_ALL;
    }
    const css_compound* c = &sel->c[idx];
    if (!match_compound(c, el, ctx)) {
        return M_FAIL_LOCAL;
    }
    if (idx == 0) {
        return sel->relative == 0 || anchored((uint8_t) (sel->relative - 1), el, ctx->has_subject) ? M_MATCH
                                                                                                    : M_FAIL_LOCAL;
    }
    switch (c->comb) {
    case COMB_CHILD: {
        const dom_node* p = parent_element(el);
        return p == NULL ? M_FAIL_ALL : match_from(sel, idx - 1, p, ctx);
    }
    case COMB_DESCENDANT:
        for (const dom_node* p = parent_element(el); p != NULL; p = parent_element(p)) {
            int r = match_from(sel, idx - 1, p, ctx);
            if (r == M_MATCH || r == M_FAIL_ALL) {
                return r;
            }
        }
        return M_FAIL_ALL;
    case COMB_NEXT: {
        const dom_node* p = prev_element(el);
        return p == NULL ? M_FAIL_SIBLINGS : match_from(sel, idx - 1, p, ctx);
    }
    case COMB_SUBSEQUENT:
        for (const dom_node* p = prev_element(el); p != NULL; p = prev_element(p)) {
            int r = match_from(sel, idx - 1, p, ctx);
            if (r != M_FAIL_LOCAL) {
                return r;
            }
        }
        return M_FAIL_SIBLINGS;
    }
    return M_FAIL_LOCAL;
}

static bool match_complex(const css_selector* sel, int idx, const dom_node* el, const css_match_ctx* ctx) {
    return match_from(sel, idx, el, ctx) == M_MATCH;
}

static bool match_list(const css_selector_list* l, const dom_node* el, const css_match_ctx* ctx) {
    for (uint32_t k = 0; l != NULL && k < l->n; k++) {
        if (l->s[k].pseudo == PE_NONE && match_complex(&l->s[k], (int) l->s[k].n - 1, el, ctx)) {
            return true;
        }
    }
    return false;
}

bool css_match_selector(const css_selector* s, const dom_node* el, const css_match_ctx* ctx) {
    return match_complex(s, (int) s->n - 1, el, ctx);
}
