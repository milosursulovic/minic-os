// Style sheets (sheet.h): rules, declarations, at-rules, nesting, layers.

#include "sheet.h"
#include "ua_css.h"

static uint32_t slen(const char* s) {
    uint32_t n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

static bool bytes_eq(const char* a, uint32_t al, const char* b, uint32_t bl) {
    if (al != bl) {
        return false;
    }
    for (uint32_t k = 0; k < al; k++) {
        if (a[k] != b[k]) {
            return false;
        }
    }
    return true;
}

static uint32_t trim_end(const css_tokens* ts, uint32_t i, uint32_t end) {
    while (end > i && ts->t[end - 1].type == CT_WS) {
        end--;
    }
    return end;
}

// The next component value, never past end.
static uint32_t next_in(const css_tokens* ts, uint32_t i, uint32_t end) {
    uint32_t n = css_next(ts, i);
    return n > end ? end : n;
}

// The first top-level token of type in [i, end), or end.
static uint32_t find_top(const css_tokens* ts, uint32_t i, uint32_t end, uint8_t type) {
    while (i < end && ts->t[i].type != type) {
        i = next_in(ts, i, end);
    }
    return i;
}

// A block's closer, never past end (an unclosed block runs to end).
static uint32_t block_end(const css_tokens* ts, uint32_t open, uint32_t end) {
    uint32_t e = ts->t[open].end;
    return e > end ? end : e;
}

// ---- the engine ----

bool css_engine_init(css_engine* e, float vw, float vh, bool quirks) {
    *e = (css_engine){0};
    e->vw = vw;
    e->vh = vh;
    e->quirks = quirks;
    css_layer root = {"", 0, -1, 0};
    return hbuf_push(&e->layers, &root, sizeof(root));
}

void css_index_free(css_engine* e);

void css_engine_free(css_engine* e) {
    css_index_free(e);
    hbuf_free(&e->rules);
    hbuf_free(&e->layers);
    hbuf_free(&e->registered);
    hbuf_free(&e->scratch);
    arena_free(&e->mem);
}

const css_registered* css_find_registered(const css_engine* e, const char* name, uint32_t len) {
    const css_registered* r = (const css_registered*) e->registered.p;
    if (e->reg_idx != NULL) {
        for (uint32_t h = css_hash_bytes(name, len) & e->reg_mask; e->reg_idx[h] != 0; h = (h + 1) & e->reg_mask) {
            const css_registered* x = &r[e->reg_idx[h] - 1];
            if (bytes_eq(x->name, x->len, name, len)) {
                return x;
            }
        }
        return NULL;
    }
    uint32_t n = e->registered.len / sizeof(css_registered);
    for (uint32_t k = n; k-- > 0;) {  // the last registration wins
        if (bytes_eq(r[k].name, r[k].len, name, len)) {
            return &r[k];
        }
    }
    return NULL;
}

// ---- layers ----

#define MAX_LAYERS 1024

static css_layer* layers(css_engine* e) {
    return (css_layer*) e->layers.p;
}

static uint32_t layer_count(const css_engine* e) {
    return e->layers.len / sizeof(css_layer);
}

// The layer called name (one segment) inside parent, created if new.
static uint16_t layer_child(css_engine* e, uint16_t parent, const char* name, uint32_t len) {
    const css_layer* p = &layers(e)[parent];
    uint32_t full_len = p->len + (p->len ? 1 : 0) + len;
    for (uint32_t k = 1; k < layer_count(e); k++) {
        const css_layer* l = &layers(e)[k];
        if (l->parent == parent && l->len == full_len && bytes_eq(l->name + full_len - len, len, name, len)) {
            return (uint16_t) k;
        }
    }
    if (layer_count(e) >= MAX_LAYERS) {
        return parent;
    }
    char* full = (char*) arena_alloc(&e->mem, full_len + 1);
    if (full == NULL) {
        e->out_of_memory = true;
        return parent;
    }
    uint32_t w = 0;
    for (uint32_t k = 0; k < p->len; k++) {
        full[w++] = p->name[k];
    }
    if (p->len) {
        full[w++] = '.';
    }
    for (uint32_t k = 0; k < len; k++) {
        full[w++] = name[k];
    }
    css_layer l = {full, full_len, parent, 0};
    if (!hbuf_push(&e->layers, &l, sizeof(l))) {
        e->out_of_memory = true;
        return parent;
    }
    return (uint16_t) (layer_count(e) - 1);
}

// A <layer-name> (ident ['.' ident]*) at [i, end) under parent. Returns the
// layer, or -1 if the name is invalid.
static int layer_name(css_engine* e, const css_tokens* ts, uint32_t i, uint32_t end, uint16_t parent) {
    i = css_skip_ws(ts, i, end);
    end = trim_end(ts, i, end);
    if (i >= end) {
        return -1;
    }
    uint16_t l = parent;
    for (;;) {
        if (i >= end || ts->t[i].type != CT_IDENT) {
            return -1;
        }
        l = layer_child(e, l, ts->t[i].s, ts->t[i].len);
        i++;
        if (i == end) {
            return l;
        }
        if (!css_is_delim(&ts->t[i], '.')) {
            return -1;
        }
        i++;
    }
}

static uint16_t layer_anonymous(css_engine* e, uint16_t parent) {
    char name[16];
    uint32_t n = 0;
    uint32_t v = ++e->anon_layers;
    name[n++] = '\x01';  // can't collide with an identifier
    char d[10];
    uint32_t dn = 0;
    do {
        d[dn++] = (char) ('0' + v % 10);
        v /= 10;
    } while (v);
    while (dn) {
        name[n++] = d[--dn];
    }
    return layer_child(e, parent, name, n);
}

// Post-order: a layer's sublayers (in the order they were first named)
// before its own rules; the unlayered rules (layer 0) come last.
static uint32_t rank_layers(css_engine* e, uint16_t l, uint32_t next, uint32_t depth) {
    if (depth < 64) {
        for (uint32_t k = 1; k < layer_count(e); k++) {
            if (layers(e)[k].parent == (int32_t) l) {
                next = rank_layers(e, (uint16_t) k, next, depth + 1);
            }
        }
    }
    layers(e)[l].rank = next;
    return next + 1;
}

bool css_index_build(css_engine* e);

// The registrations' name index: a later registration of a name takes
// the earlier one's slot.
static bool index_registered(css_engine* e) {
    const css_registered* r = (const css_registered*) e->registered.p;
    uint32_t n = e->registered.len / sizeof(css_registered);
    if (n == 0) {
        return true;
    }
    uint32_t size = 16;
    while (size < 2 * n) {
        size *= 2;
    }
    uint32_t* idx = (uint32_t*) arena_alloc(&e->mem, sizeof(uint32_t) * size);
    uint32_t* eff = (uint32_t*) arena_alloc(&e->mem, sizeof(uint32_t) * n);
    if (idx == NULL || eff == NULL) {
        return false;
    }
    for (uint32_t k = 0; k < n; k++) {
        uint32_t h = css_hash_bytes(r[k].name, r[k].len) & (size - 1);
        while (idx[h] != 0 && !bytes_eq(r[idx[h] - 1].name, r[idx[h] - 1].len, r[k].name, r[k].len)) {
            h = (h + 1) & (size - 1);
        }
        idx[h] = k + 1;
    }
    e->reg_idx = idx;
    e->reg_mask = size - 1;
    for (uint32_t k = 0; k < n; k++) {
        if (css_find_registered(e, r[k].name, r[k].len) == &r[k]) {
            eff[e->nreg_eff++] = k;
            e->reg_noninherited = e->reg_noninherited || !r[k].inherits;
        }
    }
    e->reg_eff = eff;
    return true;
}

bool css_engine_finish(css_engine* e) {
    if (e->finished) {
        return true;
    }
    rank_layers(e, 0, 1, 0);
    e->finished = true;
    return index_registered(e) && css_index_build(e) && !e->out_of_memory;
}

// ---- media queries ----

enum { TV_F = 0, TV_T = 1, TV_U = 2 };

static int tv_not(int v) {
    return v == TV_U ? TV_U : !v;
}

// A media feature value: a number (lengths in px, resolutions in dppx,
// ratios as a quotient) or an identifier.
typedef struct {
    bool ident;
    const css_token* id;
    double num;
} mf_value;

static bool mf_parse_value(const css_tokens* ts, uint32_t i, uint32_t end, mf_value* out) {
    i = css_skip_ws(ts, i, end);
    end = trim_end(ts, i, end);
    if (i >= end) {
        return false;
    }
    const css_token* t = &ts->t[i];
    out->ident = false;
    if (end == i + 1 && t->type == CT_IDENT) {
        out->ident = true;
        out->id = t;
        return true;
    }
    if (end == i + 1 && t->type == CT_NUMBER) {
        out->num = t->num;
        return true;
    }
    if (end == i + 1 && t->type == CT_DIMENSION) {
        static const char units[][5] = {"px", "em", "rem", "ex", "ch", "in", "cm", "mm", "pt", "pc", "q",
                                        "dppx", "x", "dpi", "dpcm", "vw", "vh"};
        static const double scale[] = {1, 16, 16, 8, 8, 96, 96 / 2.54, 96 / 25.4, 96.0 / 72, 16, 96 / 101.6,
                                       1, 1, 1.0 / 96, 2.54 / 96, 0, 0};
        for (uint32_t k = 0; k < sizeof(scale) / sizeof(scale[0]); k++) {
            if (css_ieq(t->u, t->ulen, units[k])) {
                out->num = t->num * scale[k];
                return true;
            }
        }
        return false;
    }
    // A ratio: <number> / <number>.
    uint32_t a = i;
    uint32_t s = css_skip_ws(ts, a + 1, end);
    uint32_t b = s < end ? css_skip_ws(ts, s + 1, end) : end;
    if (ts->t[a].type == CT_NUMBER && s < end && css_is_delim(&ts->t[s], '/') && b + 1 == end
        && ts->t[b].type == CT_NUMBER && ts->t[b].num != 0) {
        out->num = ts->t[a].num / ts->t[b].num;
        return true;
    }
    return false;
}

// What this browser is, for the discrete features. "" for range features.
static const char* mf_discrete(const char* n, uint32_t len) {
    static const char table[] =
        "hover=hover\0any-hover=hover\0pointer=fine\0any-pointer=fine\0prefers-color-scheme=light\0"
        "prefers-reduced-motion=no-preference\0prefers-contrast=no-preference\0forced-colors=none\0"
        "inverted-colors=none\0scripting=none\0display-mode=browser\0update=fast\0overflow-block=scroll\0"
        "overflow-inline=scroll\0color-gamut=srgb\0dynamic-range=standard\0video-dynamic-range=standard\0"
        "prefers-reduced-transparency=no-preference\0scan=\0";
    uint32_t k = 0;
    while (k < sizeof(table) - 1) {
        const char* entry = table + k;
        uint32_t el = slen(entry);
        uint32_t eq = 0;
        while (entry[eq] != '=') {
            eq++;
        }
        if (eq == len && css_ieq(n, len, "") == false) {
            bool same = true;
            for (uint32_t q = 0; q < len && same; q++) {
                char c = n[q];
                if (c >= 'A' && c <= 'Z') {
                    c = (char) (c + 32);
                }
                same = c == entry[q];
            }
            if (same) {
                return entry + eq + 1;
            }
        }
        k += el + 1;
    }
    return NULL;
}

// A range feature's value here; false if name isn't one.
static bool mf_range(const css_engine* e, const char* n, uint32_t len, double* v) {
    if (css_ieq(n, len, "width") || css_ieq(n, len, "device-width")) {
        *v = e->vw;
    } else if (css_ieq(n, len, "height") || css_ieq(n, len, "device-height")) {
        *v = e->vh;
    } else if (css_ieq(n, len, "aspect-ratio") || css_ieq(n, len, "device-aspect-ratio")) {
        *v = e->vh > 0 ? e->vw / e->vh : 0;
    } else if (css_ieq(n, len, "resolution")) {
        *v = 1;
    } else if (css_ieq(n, len, "color")) {
        *v = 8;
    } else if (css_ieq(n, len, "color-index") || css_ieq(n, len, "monochrome") || css_ieq(n, len, "grid")) {
        *v = 0;
    } else {
        return false;
    }
    return true;
}

static bool cmp_op(const css_tokens* ts, uint32_t* i, uint32_t end, int* op) {
    // op: 1 <, 2 <=, 3 >, 4 >=, 5 =
    *i = css_skip_ws(ts, *i, end);
    if (*i >= end) {
        return false;
    }
    const css_token* t = &ts->t[*i];
    if (css_is_delim(t, '=')) {
        *op = 5;
        (*i)++;
        return true;
    }
    if (!css_is_delim(t, '<') && !css_is_delim(t, '>')) {
        return false;
    }
    bool lt = css_is_delim(t, '<');
    (*i)++;
    if (*i < end && css_is_delim(&ts->t[*i], '=')) {
        (*i)++;
        *op = lt ? 2 : 4;
    } else {
        *op = lt ? 1 : 3;
    }
    return true;
}

static bool cmp_holds(double a, int op, double b) {
    double eps = 1e-6;
    switch (op) {
    case 1:
        return a < b - eps;
    case 2:
        return a <= b + eps;
    case 3:
        return a > b + eps;
    case 4:
        return a >= b - eps;
    default:
        return a > b - eps && a < b + eps;
    }
}

static int flip_op(int op) {
    return op == 1 ? 3 : op == 2 ? 4 : op == 3 ? 1 : op == 4 ? 2 : 5;
}

// The inside of "( ... )" as a media feature.
static int media_feature(const css_engine* e, const css_tokens* ts, uint32_t i, uint32_t end) {
    i = css_skip_ws(ts, i, end);
    end = trim_end(ts, i, end);
    if (i >= end) {
        return TV_U;
    }
    const css_token* t = &ts->t[i];
    if (t->type == CT_IDENT) {
        const char* n = t->s;
        uint32_t len = t->len;
        uint32_t k = css_skip_ws(ts, i + 1, end);
        if (k == end) {
            // Boolean context.
            double v;
            if (mf_range(e, n, len, &v)) {
                return v != 0;
            }
            const char* d = mf_discrete(n, len);
            if (d == NULL) {
                return TV_U;
            }
            return !(d[0] == 0 || bytes_eq(d, slen(d), "none", 4) || bytes_eq(d, slen(d), "no-preference", 13));
        }
        if (ts->t[k].type == CT_COLON) {
            mf_value mv;
            if (!mf_parse_value(ts, k + 1, end, &mv)) {
                return TV_U;
            }
            int prefix = 0;  // 1 min-, 2 max-
            if (len > 4 && css_ieq(n, 4, "min-")) {
                prefix = 1;
            } else if (len > 4 && css_ieq(n, 4, "max-")) {
                prefix = 2;
            }
            double v;
            if (mf_range(e, n + (prefix ? 4 : 0), len - (prefix ? 4 : 0), &v)) {
                if (mv.ident) {
                    return TV_U;
                }
                return cmp_holds(v, prefix == 1 ? 4 : prefix == 2 ? 2 : 5, mv.num);
            }
            if (prefix) {
                return TV_U;
            }
            if (css_ieq(n, len, "orientation")) {
                if (!mv.ident) {
                    return TV_U;
                }
                bool portrait = e->vh >= e->vw;
                return css_ieq(mv.id->s, mv.id->len, portrait ? "portrait" : "landscape");
            }
            const char* d = mf_discrete(n, len);
            if (d == NULL || !mv.ident) {
                return TV_U;
            }
            return css_ieq(mv.id->s, mv.id->len, d);
        }
        // name op value
        int op;
        double v;
        mf_value mv;
        if (!cmp_op(ts, &k, end, &op) || !mf_range(e, n, len, &v) || !mf_parse_value(ts, k, end, &mv) || mv.ident) {
            return TV_U;
        }
        return cmp_holds(v, op, mv.num);
    }
    // value op name [op value]
    uint32_t k = i;
    while (k < end && !(ts->t[k].type == CT_DELIM && (ts->t[k].cp == '<' || ts->t[k].cp == '>' || ts->t[k].cp == '='))) {
        k = next_in(ts, k, end);
    }
    mf_value a;
    if (k >= end || !mf_parse_value(ts, i, k, &a) || a.ident) {
        return TV_U;
    }
    int op1;
    if (!cmp_op(ts, &k, end, &op1)) {
        return TV_U;
    }
    k = css_skip_ws(ts, k, end);
    if (k >= end || ts->t[k].type != CT_IDENT) {
        return TV_U;
    }
    double v;
    if (!mf_range(e, ts->t[k].s, ts->t[k].len, &v)) {
        return TV_U;
    }
    bool r = cmp_holds(v, flip_op(op1), a.num);
    k++;
    if (css_skip_ws(ts, k, end) == end) {
        return r;
    }
    int op2;
    mf_value b;
    if (!cmp_op(ts, &k, end, &op2) || !mf_parse_value(ts, k, end, &b) || b.ident) {
        return TV_U;
    }
    // Both comparisons must point the same way.
    bool up1 = op1 == 1 || op1 == 2;
    bool up2 = op2 == 1 || op2 == 2;
    if (op1 == 5 || op2 == 5 || up1 != up2) {
        return TV_U;
    }
    return r && cmp_holds(v, op2, b.num);
}

typedef int (*in_parens_fn)(const css_engine* e, const css_tokens* ts, uint32_t i, uint32_t end, int depth);

// <condition>: not X | X [and X]* | X [or X]*; X via in_parens.
static int condition(const css_engine* e, const css_tokens* ts, uint32_t i, uint32_t end, in_parens_fn in_parens,
                     bool allow_or, int depth) {
    i = css_skip_ws(ts, i, end);
    end = trim_end(ts, i, end);
    if (i >= end || depth > 32) {
        return TV_U;
    }
    if (css_is_ident(&ts->t[i], "not")) {
        uint32_t k = css_skip_ws(ts, i + 1, end);
        if (k >= end || next_in(ts, k, end) != end) {
            return TV_U;
        }
        return tv_not(in_parens(e, ts, k, end, depth + 1));
    }
    int result = -1;
    int mode = 0;  // 1 and, 2 or
    uint32_t k = i;
    while (k < end) {
        uint32_t ce = next_in(ts, k, end);
        int v = in_parens(e, ts, k, ce, depth + 1);
        if (result < 0) {
            result = v;
        } else if (mode == 1) {
            result = (result == TV_F || v == TV_F) ? TV_F : (result == TV_U || v == TV_U) ? TV_U : TV_T;
        } else {
            result = (result == TV_T || v == TV_T) ? TV_T : (result == TV_U || v == TV_U) ? TV_U : TV_F;
        }
        k = css_skip_ws(ts, ce, end);
        if (k >= end) {
            break;
        }
        int m = css_is_ident(&ts->t[k], "and") ? 1 : css_is_ident(&ts->t[k], "or") ? 2 : 0;
        if (m == 0 || (m == 2 && !allow_or) || (mode != 0 && m != mode)) {
            return TV_U;
        }
        mode = m;
        k = css_skip_ws(ts, k + 1, end);
        if (k >= end) {
            return TV_U;
        }
    }
    return result < 0 ? TV_U : result;
}

static int media_in_parens(const css_engine* e, const css_tokens* ts, uint32_t i, uint32_t end, int depth) {
    if (ts->t[i].type != CT_LPAREN) {
        return TV_U;  // <general-enclosed>
    }
    uint32_t be = block_end(ts, i, end);
    uint32_t k = css_skip_ws(ts, i + 1, be);
    if (k < be && (ts->t[k].type == CT_LPAREN || css_is_ident(&ts->t[k], "not"))) {
        return condition(e, ts, i + 1, be, media_in_parens, true, depth);
    }
    return media_feature(e, ts, i + 1, be);
}

static int media_query(const css_engine* e, const css_tokens* ts, uint32_t i, uint32_t end) {
    i = css_skip_ws(ts, i, end);
    end = trim_end(ts, i, end);
    if (i >= end) {
        return TV_F;
    }
    const css_token* t = &ts->t[i];
    if (t->type == CT_LPAREN || (css_is_ident(t, "not") && css_skip_ws(ts, i + 1, end) < end
                                 && ts->t[css_skip_ws(ts, i + 1, end)].type == CT_LPAREN)) {
        return condition(e, ts, i, end, media_in_parens, true, 0);
    }
    bool neg = false;
    if (css_is_ident(t, "not") || css_is_ident(t, "only")) {
        neg = css_is_ident(t, "not");
        i = css_skip_ws(ts, i + 1, end);
        if (i >= end) {
            return TV_F;
        }
        t = &ts->t[i];
    }
    if (t->type != CT_IDENT || css_is_ident(t, "and") || css_is_ident(t, "or") || css_is_ident(t, "not")
        || css_is_ident(t, "only") || css_is_ident(t, "layer")) {
        return TV_F;
    }
    int r = (css_is_ident(t, "all") || css_is_ident(t, "screen")) ? TV_T : TV_F;
    uint32_t k = css_skip_ws(ts, i + 1, end);
    if (k < end) {
        if (!css_is_ident(&ts->t[k], "and")) {
            return TV_F;
        }
        int c = condition(e, ts, k + 1, end, media_in_parens, false, 0);
        if (c == TV_U) {
            return TV_F;  // an unknown condition makes the query "not all"
        }
        r = r && c;
    }
    return neg ? !r : r;
}

bool css_media_matches(const css_engine* e, const css_tokens* ts, uint32_t i, uint32_t end) {
    i = css_skip_ws(ts, i, end);
    end = trim_end(ts, i, end);
    if (i >= end) {
        return true;  // an empty list is "all"
    }
    uint32_t start = i;
    for (uint32_t k = i; k <= end; k = k >= end ? end + 1 : next_in(ts, k, end)) {
        if (k == end || ts->t[k].type == CT_COMMA) {
            if (media_query(e, ts, start, k) == TV_T) {
                return true;
            }
            start = k + 1;
        }
    }
    return false;
}

bool css_media_text_matches(css_engine* e, const char* text, uint32_t len) {
    css_tokens ts;
    if (!css_tokenize(&e->mem, (const uint8_t*) text, len, &ts, NULL)) {
        return false;
    }
    return css_media_matches(e, &ts, 0, ts.n - 1);
}

// ---- @supports ----

static int supports_in_parens(const css_engine* ce, const css_tokens* ts, uint32_t i, uint32_t end, int depth) {
    css_engine* e = (css_engine*) ce;
    const css_token* t = &ts->t[i];
    if (t->type == CT_FUNCTION && css_ieq(t->s, t->len, "selector")) {
        uint32_t be = block_end(ts, i, end);
        css_selector_parse_ctx sc = {1, NULL, &e->scratch};
        return css_parse_selector_list(&e->mem, ts, i + 1, be, &sc) != NULL;
    }
    if (t->type != CT_LPAREN) {
        return TV_F;
    }
    uint32_t be = block_end(ts, i, end);
    uint32_t k = css_skip_ws(ts, i + 1, be);
    if (k < be && (ts->t[k].type == CT_LPAREN || ts->t[k].type == CT_FUNCTION || css_is_ident(&ts->t[k], "not"))) {
        return condition(ce, ts, i + 1, be, supports_in_parens, true, depth);
    }
    // ( <declaration> )
    if (k >= be || ts->t[k].type != CT_IDENT) {
        return TV_F;
    }
    uint32_t c = css_skip_ws(ts, k + 1, be);
    if (c >= be || ts->t[c].type != CT_COLON) {
        return TV_F;
    }
    uint32_t vend = trim_end(ts, c + 1, be);
    // A trailing !important is allowed.
    if (vend > c + 1 && css_is_ident(&ts->t[vend - 1], "important")) {
        uint32_t b = trim_end(ts, c + 1, vend - 1);
        if (b > c + 1 && css_is_delim(&ts->t[b - 1], '!')) {
            vend = trim_end(ts, c + 1, b - 1);
        }
    }
    uint32_t mark = e->scratch.len;
    bool ok = css_parse_declaration(&e->mem, ts->t[k].s, ts->t[k].len, ts, c + 1, vend, false, 0, &e->scratch);
    e->scratch.len = mark;
    return ok;
}

static bool supports(css_engine* e, const css_tokens* ts, uint32_t i, uint32_t end) {
    return condition(e, ts, i, end, supports_in_parens, true, 0) == TV_T;
}

// ---- url() resolution ----

void css_resolve_urls(const css_engine* e, arena* mem, const char* base, uint16_t prop, css_value* v) {
    if (e->resolve == NULL || prop != P_BACKGROUND_IMAGE || v->type != CV_LIST) {
        return;
    }
    css_value* items = (css_value*) v->u.p;
    for (uint32_t k = 0; k < v->n; k++) {
        if (items[k].type != CV_URL) {
            continue;
        }
        hbuf out = {0};
        char* s = NULL;
        if (e->resolve(e->resolve_ctx, base != NULL ? base : "", (const char*) items[k].u.p, items[k].n, &out)
            && out.len > 0) {
            s = (char*) arena_alloc(mem, out.len);
        }
        if (s != NULL) {
            for (uint32_t j = 0; j < out.len; j++) {
                s[j] = (char) out.p[j];
            }
        }
        items[k].u.p = s;
        items[k].n = s != NULL ? out.len : 0;
        hbuf_free(&out);
    }
}

// The declarations appended to decls from byte offset mark.
static void resolve_decls(const css_engine* e, arena* mem, const char* base, hbuf* decls, uint32_t mark) {
    for (uint32_t k = mark; k + sizeof(css_decl) <= decls->len; k += sizeof(css_decl)) {
        css_decl* d = (css_decl*) (decls->p + k);
        if (!(d->flags & DF_PENDING)) {
            css_resolve_urls(e, mem, base, d->prop, &d->v);
        }
    }
}

// ---- rules ----

typedef struct {
    css_engine* e;
    const css_tokens* ts;
    uint8_t origin;
    uint16_t layer;
    uint8_t default_ns;
    const char* base;
    int depth;        // block nesting
    int import_depth;
    bool rules_seen;  // @import is only valid before any other rule
} sheet_ctx;

static void parse_rule_list(sheet_ctx* c, uint32_t i, uint32_t end, bool top);
static void parse_style_block(sheet_ctx* c, const css_selector_list* sel, uint32_t i, uint32_t end);

static void add_rule(sheet_ctx* c, const css_selector_list* sel, uint32_t mark) {
    css_engine* e = c->e;
    uint32_t n = (e->scratch.len - mark) / sizeof(css_decl);
    if (n == 0) {
        return;
    }
    css_decl* d = (css_decl*) arena_alloc(&e->mem, sizeof(css_decl) * n);
    if (d == NULL) {
        e->out_of_memory = true;
        e->scratch.len = mark;
        return;
    }
    const css_decl* src = (const css_decl*) (e->scratch.p + mark);
    for (uint32_t k = 0; k < n; k++) {
        d[k] = src[k];
    }
    e->scratch.len = mark;
    css_rule r = {sel, d, n, e->order++, c->layer, c->origin};
    if (!hbuf_push(&e->rules, &r, sizeof(r))) {
        e->out_of_memory = true;
    }
}

// One declaration [i, end) (up to its ';'), onto the scratch stack.
static void parse_declaration(sheet_ctx* c, uint32_t i, uint32_t end) {
    const css_tokens* ts = c->ts;
    const css_token* name = &ts->t[i];
    uint32_t colon = css_skip_ws(ts, i + 1, end);
    uint32_t vend = trim_end(ts, colon + 1, end);
    uint8_t flags = 0;
    if (vend > colon + 1 && css_is_ident(&ts->t[vend - 1], "important")) {
        uint32_t b = trim_end(ts, colon + 1, vend - 1);
        if (b > colon + 1 && css_is_delim(&ts->t[b - 1], '!')) {
            flags = DF_IMPORTANT;
            vend = trim_end(ts, colon + 1, b - 1);
        }
    }
    uint32_t mark = c->e->scratch.len;
    css_parse_declaration(&c->e->mem, name->s, name->len, ts, colon + 1, vend, c->e->quirks, flags, &c->e->scratch);
    resolve_decls(c->e, &c->e->mem, c->base, &c->e->scratch, mark);
}

// Is [i, stop) "ident : value" - a declaration rather than a nested rule?
static bool looks_like_declaration(const css_tokens* ts, uint32_t i, uint32_t stop) {
    if (ts->t[i].type != CT_IDENT) {
        return false;
    }
    uint32_t colon = css_skip_ws(ts, i + 1, stop);
    if (colon >= stop || ts->t[colon].type != CT_COLON) {
        return false;
    }
    bool custom = ts->t[i].len >= 2 && ts->t[i].s[0] == '-' && ts->t[i].s[1] == '-';
    if (custom) {
        return true;
    }
    // A {}-block in the value makes it a rule ("a:hover { ... }").
    for (uint32_t k = colon + 1; k < stop; k = next_in(ts, k, stop)) {
        if (ts->t[k].type == CT_LBRACE) {
            return false;
        }
    }
    return true;
}

static void parse_property_rule(sheet_ctx* c, const css_token* name, uint32_t i, uint32_t end) {
    const css_tokens* ts = c->ts;
    if (name->type != CT_IDENT || name->len < 3 || name->s[0] != '-' || name->s[1] != '-') {
        return;
    }
    css_registered r = {name->s, name->len, false, NULL, 0};
    bool have_syntax = false;
    bool universal = false;
    bool have_inherits = false;
    bool have_initial = false;
    while (i < end) {
        i = css_skip_ws(ts, i, end);
        if (i >= end) {
            break;
        }
        uint32_t stop = find_top(ts, i, end, CT_SEMI);
        if (ts->t[i].type == CT_IDENT) {
            uint32_t colon = css_skip_ws(ts, i + 1, stop);
            if (colon < stop && ts->t[colon].type == CT_COLON) {
                uint32_t v = css_skip_ws(ts, colon + 1, stop);
                uint32_t ve = trim_end(ts, v, stop);
                const css_token* d = &ts->t[i];
                if (css_ieq(d->s, d->len, "syntax") && ve == v + 1 && ts->t[v].type == CT_STRING) {
                    have_syntax = true;
                    const char* sx = ts->t[v].s;
                    uint32_t sl = ts->t[v].len;
                    while (sl > 0 && (*sx == ' ' || *sx == '\t' || *sx == '\n')) {
                        sx++;
                        sl--;
                    }
                    while (sl > 0 && (sx[sl - 1] == ' ' || sx[sl - 1] == '\t' || sx[sl - 1] == '\n')) {
                        sl--;
                    }
                    universal = sl == 1 && sx[0] == '*';
                } else if (css_ieq(d->s, d->len, "inherits") && ve == v + 1) {
                    if (css_is_ident(&ts->t[v], "true")) {
                        r.inherits = true;
                        have_inherits = true;
                    } else if (css_is_ident(&ts->t[v], "false")) {
                        have_inherits = true;
                    }
                } else if (css_ieq(d->s, d->len, "initial-value")) {
                    have_initial = true;
                    r.initial = ts->t + v;
                    r.ninitial = ve - v;
                }
            }
        }
        i = stop + 1;
    }
    if (!have_syntax || !have_inherits || (!universal && !have_initial)) {
        return;
    }
    if (!hbuf_push(&c->e->registered, &r, sizeof(r))) {
        c->e->out_of_memory = true;
    }
}

static void parse_import(sheet_ctx* c, uint32_t i, uint32_t end) {
    const css_tokens* ts = c->ts;
    css_engine* e = c->e;
    i = css_skip_ws(ts, i, end);
    if (i >= end || e->fetch == NULL || c->import_depth >= 8 || e->imports >= 64) {
        return;
    }
    const css_token* t = &ts->t[i];
    const char* url;
    uint32_t url_len;
    if (t->type == CT_STRING || t->type == CT_URL) {
        url = t->s;
        url_len = t->len;
        i++;
    } else if (t->type == CT_FUNCTION && css_ieq(t->s, t->len, "url")) {
        uint32_t a = css_skip_ws(ts, i + 1, t->end);
        if (a >= t->end || ts->t[a].type != CT_STRING) {
            return;
        }
        url = ts->t[a].s;
        url_len = ts->t[a].len;
        i = block_end(ts, i, end) + 1;
    } else {
        return;
    }
    int layer = -1;  // -1: unlayered
    i = css_skip_ws(ts, i, end);
    if (i < end && css_is_ident(&ts->t[i], "layer")) {
        layer = layer_anonymous(e, c->layer);
        i++;
    } else if (i < end && ts->t[i].type == CT_FUNCTION && css_ieq(ts->t[i].s, ts->t[i].len, "layer")) {
        uint32_t be = block_end(ts, i, end);
        layer = layer_name(e, ts, i + 1, be, c->layer);
        if (layer < 0) {
            return;
        }
        i = be + 1;
    }
    i = css_skip_ws(ts, i, end);
    if (i < end && ts->t[i].type == CT_FUNCTION && css_ieq(ts->t[i].s, ts->t[i].len, "supports")) {
        uint32_t be = block_end(ts, i, end);
        uint32_t k = css_skip_ws(ts, i + 1, be);
        bool ok;
        if (k < be && ts->t[k].type == CT_IDENT && css_skip_ws(ts, k + 1, be) < be
            && ts->t[css_skip_ws(ts, k + 1, be)].type == CT_COLON) {
            // A bare declaration: as if in parentheses.
            uint32_t mark = e->scratch.len;
            uint32_t colon = css_skip_ws(ts, k + 1, be);
            ok = css_parse_declaration(&e->mem, ts->t[k].s, ts->t[k].len, ts, colon + 1, trim_end(ts, colon + 1, be),
                                       false, 0, &e->scratch);
            e->scratch.len = mark;
        } else {
            ok = supports(e, ts, i + 1, be);
        }
        if (!ok) {
            return;
        }
        i = be + 1;
    }
    if (!css_media_matches(e, ts, i, end)) {
        return;
    }
    e->imports++;
    hbuf data = {0};
    hbuf base = {0};
    if (e->fetch(e->fetch_ctx, c->base, url, url_len, &data, &base) && hbuf_putc(&base, 0)) {
        css_tokens its;
        char* nb = (char*) arena_alloc(&e->mem, base.len);
        if (nb != NULL && css_tokenize(&e->mem, data.p, data.len, &its, NULL)) {
            for (uint32_t k = 0; k < base.len; k++) {
                nb[k] = (char) base.p[k];
            }
            sheet_ctx ic = *c;
            ic.ts = &its;
            ic.base = nb;
            ic.layer = layer >= 0 ? (uint16_t) layer : c->layer;
            ic.import_depth = c->import_depth + 1;
            ic.rules_seen = false;
            ic.default_ns = 0;
            ic.depth = 0;
            parse_rule_list(&ic, 0, its.n - 1, true);
        } else {
            e->out_of_memory = true;
        }
    }
    hbuf_free(&data);
    hbuf_free(&base);
}

// An at-rule at i. parent: the enclosing style rule's selectors (NULL at
// the top level or in a rule list). Returns the index after it.
static uint32_t parse_at_rule(sheet_ctx* c, uint32_t i, uint32_t end, const css_selector_list* parent) {
    const css_tokens* ts = c->ts;
    css_engine* e = c->e;
    const css_token* at = &ts->t[i];
    uint32_t k = i + 1;
    while (k < end && ts->t[k].type != CT_SEMI && ts->t[k].type != CT_LBRACE
           && !(parent != NULL && ts->t[k].type == CT_RBRACE)) {
        k = next_in(ts, k, end);
    }
    uint32_t pre_end = k;
    bool block = k < end && ts->t[k].type == CT_LBRACE;
    uint32_t be = block ? block_end(ts, k, end) : k;
    uint32_t next = k < end ? (block ? be + 1 : k + 1) : end;
    if (next > end) {
        next = end;
    }
    bool statement_ok = !block;
    if (css_ieq(at->s, at->len, "charset")) {
        return next;
    }
    if (css_ieq(at->s, at->len, "import")) {
        if (statement_ok && parent == NULL && c->depth == 0 && !c->rules_seen) {
            parse_import(c, i + 1, pre_end);
        }
        return next;
    }
    if (css_ieq(at->s, at->len, "namespace")) {
        if (statement_ok && parent == NULL && c->depth == 0) {
            uint32_t a = css_skip_ws(ts, i + 1, pre_end);
            uint32_t ae = trim_end(ts, a, pre_end);
            if (ae == a + 1 && (ts->t[a].type == CT_STRING || ts->t[a].type == CT_URL)) {
                c->default_ns = css_ieq(ts->t[a].s, ts->t[a].len, "http://www.w3.org/1999/xhtml") ? 1 : 2;
            }
        }
        return next;
    }
    if (css_ieq(at->s, at->len, "layer")) {
        if (!block) {
            // @layer a, b.c;  - just the order.
            uint32_t s = i + 1;
            for (uint32_t q = i + 1; q <= pre_end; q = q >= pre_end ? pre_end + 1 : next_in(ts, q, pre_end)) {
                if (q == pre_end || ts->t[q].type == CT_COMMA) {
                    layer_name(e, ts, s, q, c->layer);
                    s = q + 1;
                }
            }
            return next;
        }
        c->rules_seen = true;
        int l = css_skip_ws(ts, i + 1, pre_end) >= pre_end ? layer_anonymous(e, c->layer)
                                                              : layer_name(e, ts, i + 1, pre_end, c->layer);
        if (l < 0) {
            return next;
        }
        uint16_t saved = c->layer;
        c->layer = (uint16_t) l;
        if (c->depth >= 64) {
            c->layer = saved;
            return next;
        }
        c->depth++;
        if (parent != NULL) {
            parse_style_block(c, parent, k + 1, be);
        } else {
            parse_rule_list(c, k + 1, be, false);
        }
        c->depth--;
        c->layer = saved;
        return next;
    }
    c->rules_seen = true;
    if (!block) {
        return next;
    }
    bool apply = false;
    if (css_ieq(at->s, at->len, "media")) {
        apply = css_media_matches(e, ts, i + 1, pre_end);
    } else if (css_ieq(at->s, at->len, "supports")) {
        apply = supports(e, ts, i + 1, pre_end);
    } else if (css_ieq(at->s, at->len, "property") && parent == NULL) {
        uint32_t n = css_skip_ws(ts, i + 1, pre_end);
        if (n + 1 == trim_end(ts, n, pre_end)) {
            parse_property_rule(c, &ts->t[n], k + 1, be);
        }
        return next;
    }
    // @container (needs layout), @scope, @starting-style, @font-face,
    // @keyframes, @page, @counter-style...: skipped.
    if (apply && c->depth < 64) {
        c->depth++;
        if (parent != NULL) {
            parse_style_block(c, parent, k + 1, be);
        } else {
            parse_rule_list(c, k + 1, be, false);
        }
        c->depth--;
    }
    return next;
}

// A qualified (style) rule: prelude [i, b), block at b.
static uint32_t parse_style_rule(sheet_ctx* c, uint32_t i, uint32_t b, uint32_t end,
                                 const css_selector_list* parent) {
    const css_tokens* ts = c->ts;
    uint32_t be = block_end(ts, b, end);
    c->rules_seen = true;
    css_selector_parse_ctx sc = {c->default_ns, parent, &c->e->scratch};
    css_selector_list* sel = css_parse_selector_list(&c->e->mem, ts, i, b, &sc);
    if (sel != NULL && c->depth < 64) {
        c->depth++;
        parse_style_block(c, sel, b + 1, be);
        c->depth--;
    }
    return be + 1 > end ? end : be + 1;
}

// A style rule's block: declarations, nested rules and at-rules. The
// declarations before the first nested rule belong to the rule itself;
// each run after one becomes a rule of its own (a nested declarations
// rule), so source order is kept.
static void parse_style_block(sheet_ctx* c, const css_selector_list* sel, uint32_t i, uint32_t end) {
    const css_tokens* ts = c->ts;
    uint32_t mark = c->e->scratch.len;
    while (i < end) {
        i = css_skip_ws(ts, i, end);
        if (i >= end) {
            break;
        }
        const css_token* t = &ts->t[i];
        if (t->type == CT_SEMI) {
            i++;
            continue;
        }
        if (t->type == CT_AT) {
            add_rule(c, sel, mark);
            i = parse_at_rule(c, i, end, sel);
            continue;
        }
        uint32_t stop = find_top(ts, i, end, CT_SEMI);
        if (looks_like_declaration(ts, i, stop)) {
            parse_declaration(c, i, stop);
            i = stop + 1;
            continue;
        }
        // A nested style rule (ends at its block; a ';' first makes it invalid).
        uint32_t b = i;
        while (b < end && ts->t[b].type != CT_LBRACE && ts->t[b].type != CT_SEMI) {
            b = next_in(ts, b, end);
        }
        if (b >= end || ts->t[b].type == CT_SEMI) {
            i = b + 1;
            continue;
        }
        add_rule(c, sel, mark);
        i = parse_style_rule(c, i, b, end, sel);
    }
    add_rule(c, sel, mark);
}

static void parse_rule_list(sheet_ctx* c, uint32_t i, uint32_t end, bool top) {
    const css_tokens* ts = c->ts;
    while (i < end) {
        i = css_skip_ws(ts, i, end);
        if (i >= end) {
            break;
        }
        const css_token* t = &ts->t[i];
        if (top && (t->type == CT_CDO || t->type == CT_CDC)) {
            i++;
            continue;
        }
        if (t->type == CT_AT) {
            i = parse_at_rule(c, i, end, NULL);
            continue;
        }
        uint32_t b = find_top(ts, i, end, CT_LBRACE);
        if (b >= end) {
            break;  // a prelude with no block runs to the end: dropped
        }
        i = parse_style_rule(c, i, b, end, NULL);
    }
}

bool css_add_sheet(css_engine* e, const uint8_t* text, uint32_t len, uint8_t origin, const char* base,
                   const char* media, uint32_t media_len) {
    if (media != NULL && !css_media_text_matches(e, media, media_len)) {
        return true;
    }
    css_tokens ts;
    if (!css_tokenize(&e->mem, text, len, &ts, NULL)) {
        e->out_of_memory = true;
        return false;
    }
    sheet_ctx c = {0};
    c.e = e;
    c.ts = &ts;
    c.origin = origin;
    c.base = base != NULL ? base : "";
    parse_rule_list(&c, 0, ts.n - 1, true);
    return !e->out_of_memory;
}

// What the HTML Standard leaves to the browser (form controls, replaced
// elements, SVG), and the few places it differs from what every browser
// ships, done as Chromium does: pages are written against that.
static const char g_ua_extra_css[] =
    "svg:not(:root), foreignObject { overflow: hidden; }\n"
    "@namespace \"http://www.w3.org/1999/xhtml\";\n"
    "body { margin: 8px; }\n"
    ":link { color: #0000ee; }\n"
    "center, caption { text-align: -webkit-center; }\n"
    "th { text-align: -internal-center; }\n"
    "rt { font-size: 50%; }\n"
    "marquee { white-space: nowrap; }\n"
    "audio:not([controls]) { display: none; }\n"
    "img, iframe, embed, object, video, canvas { overflow: clip; }\n"
    "input, textarea, select, button { display: inline-block; font-size: 13.333333px; font-family: Arial;"
    " border-color: rgb(118, 118, 118); }\n"
    "input { padding: 1px 2px; border-width: 2px; border-style: inset; background-color: Field; cursor: text; }\n"
    "textarea { padding: 2px; border: 1px solid rgb(118, 118, 118); background-color: Field; cursor: text;"
    " font-family: monospace; overflow: auto; overflow-wrap: break-word; white-space: pre-wrap; }\n"
    "select { border: 1px solid rgb(118, 118, 118); background-color: Field; }\n"
    "button { padding: 1px 6px; border: 2px outset rgb(118, 118, 118); background-color: ButtonFace;"
    " text-align: center; cursor: default; }\n";

bool css_add_ua_sheets(css_engine* e) {
    bool ok = css_add_sheet(e, (const uint8_t*) g_ua_css, sizeof(g_ua_css) - 1, ORIGIN_UA, NULL, NULL, 0);
    ok = ok && css_add_sheet(e, (const uint8_t*) g_ua_extra_css, sizeof(g_ua_extra_css) - 1, ORIGIN_UA, NULL, NULL, 0);
    if (ok && e->quirks) {
        ok = css_add_sheet(e, (const uint8_t*) g_ua_quirks_css, sizeof(g_ua_quirks_css) - 1, ORIGIN_UA, NULL, NULL,
                           0);
    }
    return ok && css_add_sheet(e, (const uint8_t*) g_hints_css, sizeof(g_hints_css) - 1, ORIGIN_HINTS, NULL, NULL, 0);
}

bool css_parse_inline_style(css_engine* e, arena* mem, const char* text, uint32_t len, hbuf* out,
                            css_lex_scratch* scratch) {
    css_tokens ts;
    if (!css_tokenize(mem, (const uint8_t*) text, len, &ts, scratch)) {
        return false;
    }
    uint32_t end = ts.n - 1;
    uint32_t i = 0;
    while (i < end) {
        i = css_skip_ws(&ts, i, end);
        if (i >= end) {
            break;
        }
        uint32_t stop = find_top(&ts, i, end, CT_SEMI);
        if (ts.t[i].type == CT_IDENT) {
            uint32_t colon = css_skip_ws(&ts, i + 1, stop);
            if (colon < stop && ts.t[colon].type == CT_COLON) {
                uint32_t vend = trim_end(&ts, colon + 1, stop);
                uint8_t flags = 0;
                if (vend > colon + 1 && css_is_ident(&ts.t[vend - 1], "important")) {
                    uint32_t b = trim_end(&ts, colon + 1, vend - 1);
                    if (b > colon + 1 && css_is_delim(&ts.t[b - 1], '!')) {
                        flags = DF_IMPORTANT;
                        vend = trim_end(&ts, colon + 1, b - 1);
                    }
                }
                uint32_t mark = out->len;
                css_parse_declaration(mem, ts.t[i].s, ts.t[i].len, &ts, colon + 1, vend, e->quirks, flags, out);
                resolve_decls(e, mem, e->doc_base, out, mark);
            }
        }
        i = stop + 1;
    }
    return true;
}
