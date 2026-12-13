// The cascade and computed styles (cascade.h).

#include "cascade.h"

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

static uint8_t lower(uint8_t c) {
    return c >= 'A' && c <= 'Z' ? (uint8_t) (c + 32) : c;
}

static uint32_t hash_lower(const char* s, uint32_t len) {
    uint32_t h = 2166136261u;
    for (uint32_t k = 0; k < len; k++) {
        h = (h ^ lower((uint8_t) s[k])) * 16777619u;
    }
    return h;
}

static bool is_ws(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

static const dom_attr* attr(const dom_node* el, const char* name) {
    return dom_get_attr(el, name);
}

static bool is_html(const dom_node* el, uint16_t tag) {
    return el->ns == DOM_NS_HTML && el->tag == tag;
}

static bool name_is(const dom_node* el, const char* name) {
    return el->ns == DOM_NS_HTML && bytes_eq(el->name, el->name_len, name, slen(name));
}

// ---- the rule index ----

#define IDX_SLOTS 1024
enum { B_ID = 0, B_CLASS = IDX_SLOTS, B_TAG = 2 * IDX_SLOTS, B_UNIVERSAL = 3 * IDX_SLOTS, B_COUNT };

// An entry's anc: hashes (anc_hash) of ids, classes and tags the selector
// needs on ancestors of the element, 0 for none. An element whose
// ancestor filter lacks one of them cannot match (Chromium's bloom filter:
// without it, x div div walks every ancestor of every div to find no x).
#define ANC_HASHES 4

typedef struct {
    uint32_t rule;
    uint32_t sel;
    uint32_t anc[ANC_HASHES];
} idx_entry;

struct css_index {
    uint32_t start[B_COUNT + 1];
    idx_entry* e;
    uint32_t n;
};

static uint32_t bucket_of(const css_selector* s) {
    if (s->n == 0) {
        return B_UNIVERSAL;
    }
    const css_compound* c = &s->c[s->n - 1];
    uint32_t cls = UINT32_MAX;
    uint32_t tag = UINT32_MAX;
    for (uint32_t k = 0; k < c->n; k++) {
        const css_simple* x = &c->s[k];
        if (x->kind == SS_ID) {
            return B_ID + hash_lower(x->name, x->name_len) % IDX_SLOTS;
        }
        if (x->kind == SS_CLASS && cls == UINT32_MAX) {
            cls = B_CLASS + hash_lower(x->name, x->name_len) % IDX_SLOTS;
        }
        if (x->kind == SS_TYPE && tag == UINT32_MAX) {
            tag = B_TAG + hash_lower(x->name, x->name_len) % IDX_SLOTS;
        }
    }
    return cls != UINT32_MAX ? cls : tag != UINT32_MAX ? tag : B_UNIVERSAL;
}

enum { ANC_TAG = 1, ANC_ID = 2, ANC_CLASS = 3 };

static uint32_t anc_hash(int kind, const char* name, uint32_t len) {
    // Lowercased (ids and classes too): a quirks-mode match is
    // case-insensitive, and a filter may only err towards "maybe".
    uint32_t h = (hash_lower(name, len) ^ (uint32_t) kind) * 2654435761u;
    return h != 0 ? h : 1;
}

// The ancestor hashes of s: compounds reached from the subject through
// descendant/child combinators only (one past a sibling combinator is a
// sibling of an ancestor - until the next descendant/child one).
static void ancestor_hashes(const css_selector* s, uint32_t* out) {
    uint32_t n = 0;
    for (int j = (int) s->n - 2; j >= 0 && n < ANC_HASHES; j--) {
        uint8_t comb = s->c[j + 1].comb;  // between compounds j and j + 1
        if (comb != COMB_DESCENDANT && comb != COMB_CHILD) {
            continue;
        }
        const css_compound* c = &s->c[j];
        for (uint32_t k = 0; k < c->n && n < ANC_HASHES; k++) {
            const css_simple* x = &c->s[k];
            if (x->kind == SS_ID) {
                out[n++] = anc_hash(ANC_ID, x->name, x->name_len);
            } else if (x->kind == SS_CLASS) {
                out[n++] = anc_hash(ANC_CLASS, x->name, x->name_len);
            } else if (x->kind == SS_TYPE) {
                out[n++] = anc_hash(ANC_TAG, x->name, x->name_len);
            }
        }
    }
    while (n < ANC_HASHES) {
        out[n++] = 0;
    }
}

void css_index_free(css_engine* e) {
    e->index = NULL;  // everything is in the engine's arena
}

bool css_index_build(css_engine* e) {
    struct css_index* ix = (struct css_index*) arena_alloc(&e->mem, sizeof(struct css_index));
    if (ix == NULL) {
        return false;
    }
    const css_rule* rules = (const css_rule*) e->rules.p;
    uint32_t nr = e->rules.len / sizeof(css_rule);
    // Counting sort of every (rule, selector) by bucket.
    for (uint32_t r = 0; r < nr; r++) {
        for (uint32_t s = 0; s < rules[r].sel->n; s++) {
            ix->start[bucket_of(&rules[r].sel->s[s]) + 1]++;
            ix->n++;
        }
    }
    for (uint32_t b = 0; b < B_COUNT; b++) {
        ix->start[b + 1] += ix->start[b];
    }
    ix->e = (idx_entry*) arena_alloc(&e->mem, sizeof(idx_entry) * (ix->n ? ix->n : 1));
    uint32_t* fill = (uint32_t*) arena_alloc(&e->mem, sizeof(uint32_t) * B_COUNT);
    if (ix->e == NULL || fill == NULL) {
        return false;
    }
    for (uint32_t b = 0; b < B_COUNT; b++) {
        fill[b] = ix->start[b];
    }
    for (uint32_t r = 0; r < nr; r++) {
        for (uint32_t s = 0; s < rules[r].sel->n; s++) {
            uint32_t b = bucket_of(&rules[r].sel->s[s]);
            idx_entry* x = &ix->e[fill[b]++];
            x->rule = r;
            x->sel = s;
            ancestor_hashes(&rules[r].sel->s[s], x->anc);
        }
    }
    e->index = ix;
    return true;
}

// ---- candidates ----

// Cascade levels, lowest first.
enum { L_UA, L_HINTS, L_AUTHOR, L_INLINE, L_AUTHOR_IMP, L_INLINE_IMP, L_UA_IMP };

typedef struct {
    const css_decl* d;
    uint64_t k1;  // level << 46 | layer << 30 | specificity
    uint64_t k2;  // order << 16 | index in the rule
    uint16_t prop;
    uint8_t level;
} cand;

static bool cand_beats(const cand* a, const cand* b) {
    return b == NULL || a->k1 > b->k1 || (a->k1 == b->k1 && a->k2 >= b->k2);
}

static bool push_cands(css_styler* st, const css_decl* d, uint32_t n, uint8_t origin_level, bool author_layered,
                       uint32_t layer_rank, uint32_t spec, uint32_t order) {
    for (uint32_t k = 0; k < n; k++) {
        cand c;
        c.d = &d[k];
        c.prop = d[k].prop;
        bool imp = (d[k].flags & DF_IMPORTANT) != 0;
        uint8_t level = origin_level;
        uint64_t layer = 0;
        if (origin_level == L_UA) {
            level = imp ? L_UA_IMP : L_UA;
        } else if (origin_level == L_AUTHOR) {
            level = imp ? L_AUTHOR_IMP : L_AUTHOR;
            if (author_layered) {
                layer = imp ? 0xFFFF - layer_rank : layer_rank;
            }
        } else if (origin_level == L_INLINE) {
            level = imp ? L_INLINE_IMP : L_INLINE;
        }
        c.level = level;
        c.k1 = ((uint64_t) level << 46) | (layer << 30) | spec;
        c.k2 = ((uint64_t) order << 16) | (k < 0xFFFF ? k : 0xFFFF);
        if (!hbuf_push(&st->cands, &c, sizeof(c))) {
            return false;
        }
    }
    return true;
}

static uint16_t flip_prop(uint16_t p) {
    switch (p) {
    case P_MARGIN_LEFT:
        return P_MARGIN_RIGHT;
    case P_MARGIN_RIGHT:
        return P_MARGIN_LEFT;
    case P_PADDING_LEFT:
        return P_PADDING_RIGHT;
    case P_PADDING_RIGHT:
        return P_PADDING_LEFT;
    case P_BORDER_LEFT_WIDTH:
        return P_BORDER_RIGHT_WIDTH;
    case P_BORDER_RIGHT_WIDTH:
        return P_BORDER_LEFT_WIDTH;
    case P_BORDER_LEFT_STYLE:
        return P_BORDER_RIGHT_STYLE;
    case P_BORDER_RIGHT_STYLE:
        return P_BORDER_LEFT_STYLE;
    case P_BORDER_LEFT_COLOR:
        return P_BORDER_RIGHT_COLOR;
    case P_BORDER_RIGHT_COLOR:
        return P_BORDER_LEFT_COLOR;
    case P_LEFT:
        return P_RIGHT;
    case P_RIGHT:
        return P_LEFT;
    }
    return p;
}

// ---- presentational hints ----

static void put_s(hbuf* b, const char* s) {
    hbuf_push(b, s, slen(s));
}

static void put_u(hbuf* b, uint64_t v) {
    char d[20];
    int n = 0;
    do {
        d[n++] = (char) ('0' + v % 10);
        v /= 10;
    } while (v);
    while (n) {
        hbuf_putc(b, (uint8_t) d[--n]);
    }
}

// HTML's "rules for parsing non-negative integers".
static bool parse_uint(const char* s, uint32_t len, uint32_t* out) {
    uint32_t i = 0;
    while (i < len && is_ws(s[i])) {
        i++;
    }
    if (i < len && s[i] == '+') {
        i++;
    }
    if (i >= len || s[i] < '0' || s[i] > '9') {
        return false;
    }
    uint64_t v = 0;
    while (i < len && s[i] >= '0' && s[i] <= '9') {
        v = v * 10 + (uint64_t) (s[i] - '0');
        if (v > 100000000) {
            v = 100000000;
        }
        i++;
    }
    *out = (uint32_t) v;
    return true;
}

// HTML's "rules for parsing dimension values" written as CSS ("12px",
// "50%", "12.5px"); false if none or zero (with ignore_zero).
static bool put_dimension(hbuf* b, const dom_attr* a, bool ignore_zero) {
    if (a == NULL) {
        return false;
    }
    const char* s = a->value;
    uint32_t len = a->value_len;
    uint32_t i = 0;
    while (i < len && is_ws(s[i])) {
        i++;
    }
    uint32_t start = i;
    while (i < len && s[i] >= '0' && s[i] <= '9') {
        i++;
    }
    if (i == start) {
        return false;
    }
    uint32_t int_end = i;
    uint32_t frac_end = i;
    if (i < len && s[i] == '.' && i + 1 < len && s[i + 1] >= '0' && s[i + 1] <= '9') {
        i++;
        while (i < len && s[i] >= '0' && s[i] <= '9') {
            i++;
        }
        frac_end = i;
    }
    bool zero = true;
    for (uint32_t k = start; k < frac_end; k++) {
        if (s[k] >= '1' && s[k] <= '9') {
            zero = false;
        }
    }
    if (zero && ignore_zero) {
        return false;
    }
    if (int_end - start > 9) {
        return false;
    }
    hbuf_push(b, s + start, frac_end - start);
    put_s(b, i < len && s[i] == '%' ? "%" : "px");
    return true;
}

static void put_color_hint(hbuf* b, const char* prop, const dom_attr* a) {
    uint32_t rgb;
    if (a == NULL || !css_parse_legacy_color(a->value, a->value_len, &rgb)) {
        return;
    }
    static const char hex[] = "0123456789abcdef";
    put_s(b, prop);
    put_s(b, ":#");
    for (int sh = 20; sh >= 0; sh -= 4) {
        hbuf_putc(b, (uint8_t) hex[(rgb >> sh) & 15]);
    }
    put_s(b, ";");
}

static void put_dim_hint(hbuf* b, const char* prop, const dom_attr* a, bool ignore_zero) {
    uint32_t mark = b->len;
    put_s(b, prop);
    hbuf_putc(b, ':');
    if (!put_dimension(b, a, ignore_zero)) {
        b->len = mark;
        return;
    }
    hbuf_putc(b, ';');
}

static void put_px_hint(hbuf* b, const char* prop, uint32_t v) {
    put_s(b, prop);
    hbuf_putc(b, ':');
    put_u(b, v);
    put_s(b, "px;");
}

static bool html_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r';
}

// background="url" (body, table and its parts): background-image, the URL
// with its ASCII whitespace stripped as a CSS string (resolved against the
// document like a style attribute).
static void put_background_hint(hbuf* b, const dom_node* el) {
    const dom_attr* a = attr(el, "background");
    if (a == NULL) {
        return;
    }
    uint32_t s = 0, e = a->value_len;
    while (s < e && html_space(a->value[s])) {
        s++;
    }
    while (e > s && html_space(a->value[e - 1])) {
        e--;
    }
    if (s == e) {
        return;
    }
    static const char hex[] = "0123456789abcdef";
    put_s(b, "background-image:url(\"");
    for (uint32_t k = s; k < e; k++) {
        uint8_t c = (uint8_t) a->value[k];
        if (c < 0x20 || c == 0x7f) {
            hbuf_putc(b, '\\');
            if (c >= 16) {
                hbuf_putc(b, (uint8_t) hex[c >> 4]);
            }
            hbuf_putc(b, (uint8_t) hex[c & 15]);
            hbuf_putc(b, ' ');
        } else {
            if (c == '"' || c == '\\') {
                hbuf_putc(b, '\\');
            }
            hbuf_putc(b, c);
        }
    }
    put_s(b, "\");");
}

static const dom_node* parent_el(const dom_node* el) {
    return el->parent != NULL && el->parent->type == DOM_ELEMENT ? el->parent : NULL;
}

// The table a cell belongs to.
static const dom_node* cell_table(const dom_node* cell) {
    const dom_node* p = parent_el(cell);
    if (p == NULL || !is_html(p, TAG_TR)) {
        return NULL;
    }
    p = parent_el(p);
    if (p != NULL && (is_html(p, TAG_TBODY) || is_html(p, TAG_THEAD) || is_html(p, TAG_TFOOT))) {
        p = parent_el(p);
    }
    return p != NULL && is_html(p, TAG_TABLE) ? p : NULL;
}

// align on div/p/caption/table parts: -webkit-left/right/center, which
// also align block children (as Chromium); headings get the plain values.
static void align_hint(hbuf* b, const dom_node* el, bool webkit) {
    const dom_attr* a = attr(el, "align");
    if (a == NULL) {
        return;
    }
    const char* pre = webkit ? "text-align:-webkit-" : "text-align:";
    if (css_ieq(a->value, a->value_len, "left")) {
        put_s(b, pre);
        put_s(b, "left;");
    } else if (css_ieq(a->value, a->value_len, "right")) {
        put_s(b, pre);
        put_s(b, "right;");
    } else if (css_ieq(a->value, a->value_len, "center") || css_ieq(a->value, a->value_len, "middle")) {
        put_s(b, pre);
        put_s(b, "center;");
    } else if (css_ieq(a->value, a->value_len, "justify")) {
        put_s(b, "text-align:justify;");
    }
}

// The presentational hints the HTML Standard gives in prose (15.3), as a
// declaration list; the ones it gives as CSS are in ua_css.h's g_hints_css.
static void build_hints(hbuf* b, const dom_node* el) {
    if (el->ns != DOM_NS_HTML) {
        return;
    }
    const dom_attr* a;
    uint32_t v;
    switch (el->tag) {
    case TAG_BODY:
        put_color_hint(b, "background-color", attr(el, "bgcolor"));
        put_background_hint(b, el);
        put_color_hint(b, "color", attr(el, "text"));
        if ((a = attr(el, "marginheight")) != NULL || (a = attr(el, "topmargin")) != NULL) {
            put_dim_hint(b, "margin-top", a, false);
        }
        if ((a = attr(el, "marginheight")) != NULL || (a = attr(el, "bottommargin")) != NULL) {
            put_dim_hint(b, "margin-bottom", a, false);
        }
        if ((a = attr(el, "marginwidth")) != NULL || (a = attr(el, "leftmargin")) != NULL) {
            put_dim_hint(b, "margin-left", a, false);
        }
        if ((a = attr(el, "marginwidth")) != NULL || (a = attr(el, "rightmargin")) != NULL) {
            put_dim_hint(b, "margin-right", a, false);
        }
        break;
    case TAG_TABLE:
        put_color_hint(b, "background-color", attr(el, "bgcolor"));
        put_background_hint(b, el);
        put_dim_hint(b, "width", attr(el, "width"), true);
        put_dim_hint(b, "height", attr(el, "height"), false);
        if ((a = attr(el, "cellspacing")) != NULL && parse_uint(a->value, a->value_len, &v)) {
            put_px_hint(b, "border-spacing", v);
        }
        if ((a = attr(el, "border")) != NULL) {
            if (!parse_uint(a->value, a->value_len, &v)) {
                v = 1;
            }
            put_px_hint(b, "border-width", v);
        }
        break;
    case TAG_TD:
    case TAG_TH: {
        put_color_hint(b, "background-color", attr(el, "bgcolor"));
        put_background_hint(b, el);
        put_dim_hint(b, "width", attr(el, "width"), true);
        put_dim_hint(b, "height", attr(el, "height"), true);
        align_hint(b, el, true);
        const dom_node* t = cell_table(el);
        if (t != NULL && (a = attr(t, "cellpadding")) != NULL && parse_uint(a->value, a->value_len, &v)) {
            put_px_hint(b, "padding", v);
        }
        break;
    }
    case TAG_TR:
        put_color_hint(b, "background-color", attr(el, "bgcolor"));
        put_background_hint(b, el);
        put_dim_hint(b, "height", attr(el, "height"), false);
        align_hint(b, el, true);
        break;
    case TAG_THEAD:
    case TAG_TBODY:
    case TAG_TFOOT:
        put_color_hint(b, "background-color", attr(el, "bgcolor"));
        put_background_hint(b, el);
        align_hint(b, el, true);
        break;
    case TAG_COL:
    case TAG_COLGROUP:
        put_dim_hint(b, "width", attr(el, "width"), false);
        break;
    case TAG_DIV:
    case TAG_CAPTION:
    case TAG_P:
        align_hint(b, el, true);
        break;
    case TAG_H1:
    case TAG_H2:
    case TAG_H3:
    case TAG_H4:
    case TAG_H5:
    case TAG_H6:
        align_hint(b, el, false);
        break;
    case TAG_HR:
        put_dim_hint(b, "width", attr(el, "width"), false);
        if ((a = attr(el, "color")) != NULL) {
            put_color_hint(b, "border-color", a);
            put_color_hint(b, "background-color", a);
        } else if (attr(el, "noshade") != NULL) {
            put_s(b, "background-color:gray;");
        }
        break;
    case TAG_IMG:
    case TAG_IFRAME:
    case TAG_EMBED:
    case TAG_OBJECT:

        put_dim_hint(b, "width", attr(el, "width"), false);
        put_dim_hint(b, "height", attr(el, "height"), false);
        if ((a = attr(el, "hspace")) != NULL) {
            put_dim_hint(b, "margin-left", a, false);
            put_dim_hint(b, "margin-right", a, false);
        }
        if ((a = attr(el, "vspace")) != NULL) {
            put_dim_hint(b, "margin-top", a, false);
            put_dim_hint(b, "margin-bottom", a, false);
        }
        if ((a = attr(el, "align")) != NULL
            && (css_ieq(a->value, a->value_len, "left") || css_ieq(a->value, a->value_len, "right"))) {
            put_s(b, "vertical-align:top;");  // with the hint sheet's float, as Chromium does
        }
        if (el->tag == TAG_IMG && (a = attr(el, "border")) != NULL && parse_uint(a->value, a->value_len, &v)) {
            put_px_hint(b, "border-width", v);
            put_s(b, "border-style:solid;");
        }
        break;
    case TAG_FONT:
        put_color_hint(b, "color", attr(el, "color"));
        if ((a = attr(el, "face")) != NULL) {
            put_s(b, "font-family:");
            for (uint32_t k = 0; k < a->value_len; k++) {
                char c = a->value[k];
                if (c != ';' && c != '{' && c != '}' && c != '"' && c != '\'' && c != '\\' && c != '!') {
                    hbuf_putc(b, (uint8_t) c);
                }
            }
            hbuf_putc(b, ';');
        }
        if ((a = attr(el, "size")) != NULL) {
            // Legacy font size: n, +n or -n (relative to 3), clamped to 1..7.
            uint32_t i = 0;
            while (i < a->value_len && is_ws(a->value[i])) {
                i++;
            }
            int mode = 0;
            if (i < a->value_len && (a->value[i] == '+' || a->value[i] == '-')) {
                mode = a->value[i] == '+' ? 1 : -1;
                i++;
            }
            uint32_t n;
            if (parse_uint(a->value + i, a->value_len - i, &n) && !(i < a->value_len && a->value[i] == '+')) {
                int64_t s = mode == 0 ? (int64_t) n : 3 + mode * (int64_t) n;
                s = s < 1 ? 1 : s > 7 ? 7 : s;
                static const char sizes[7][10] = {"x-small", "small", "medium", "large", "x-large", "xx-large",
                                                  "xxx-large"};
                put_s(b, "font-size:");
                put_s(b, sizes[s - 1]);
                hbuf_putc(b, ';');
            }
        }
        break;
    }
}

// ---- custom properties and var() ----

typedef struct {
    const char* name;
    uint32_t len;
    const css_token* t;  // raw (state 1) or resolved (state 3)
    uint32_t n;
    uint8_t state;       // 0 guaranteed-invalid, 1 raw, 2 resolving, 3 resolved
    const cand* best;    // this element's winning declaration of the name
} work_custom;

typedef struct {
    css_styler* st;
    bool work;               // computing the element's properties: own ones in st->customs
    const css_custom* base;  // ... and the rest from here
    const css_custom* map;   // after: the element's properties
    int depth;
} var_ctx;

#define MAX_SUBST_TOKENS 65536
// An element's own entries past this flatten its map (base and own into
// a new base): a chain of elements each adding a name stays linear-ish.
#define MAX_OWN_CUSTOMS 64

static bool subst(var_ctx* vc, const css_token* t, uint32_t n);

static work_custom* works(css_styler* st) {
    return (work_custom*) st->customs.p;
}

// st->customs' name index for up to expect names (st->cidx: slot -> index + 1).
static bool work_index_init(css_styler* st, uint64_t expect) {
    uint64_t size = 16;
    while (size < 2 * expect) {
        size *= 2;
    }
    st->cidx.len = 0;
    if (size > (1u << 28) || !hbuf_reserve(&st->cidx, (uint32_t) size * 4)) {
        return false;
    }
    st->cidx.len = (uint32_t) size * 4;
    uint32_t* slots = HBUF_U32(&st->cidx);
    for (uint32_t k = 0; k < size; k++) {
        slots[k] = 0;
    }
    return true;
}

// The work entry for name: its index, a new (invalid) one if insert, or
// UINT32_MAX (not there, or out of memory).
static uint32_t work_find(css_styler* st, const char* name, uint32_t len, bool insert) {
    uint32_t* slots = HBUF_U32(&st->cidx);
    uint32_t mask = HBUF_U32_LEN(&st->cidx) - 1;
    uint32_t h = css_hash_bytes(name, len) & mask;
    for (; slots[h] != 0; h = (h + 1) & mask) {
        const work_custom* w = &works(st)[slots[h] - 1];
        if (bytes_eq(w->name, w->len, name, len)) {
            return slots[h] - 1;
        }
    }
    if (!insert) {
        return UINT32_MAX;
    }
    work_custom w = {name, len, NULL, 0, 0, NULL};
    if (!hbuf_push(&st->customs, &w, sizeof(w))) {
        return UINT32_MAX;
    }
    slots[h] = st->customs.len / sizeof(work_custom);
    return slots[h] - 1;
}

static const css_custom_entry* own_find(const css_custom* m, const char* name, uint32_t len) {
    if (m == NULL || m->n == 0) {
        return NULL;
    }
    for (uint32_t h = css_hash_bytes(name, len) & m->mask; m->idx[h] != 0; h = (h + 1) & m->mask) {
        const css_custom_entry* e = &m->e[m->idx[h] - 1];
        if (bytes_eq(e->name, e->len, name, len)) {
            return e;
        }
    }
    return NULL;
}

static bool entry_value(const css_custom_entry* x, const css_token** t, uint32_t* n) {
    *t = x->t;
    *n = x->n;
    return x->t != NULL;
}

// A name's value when it isn't among the own entries: see css_custom.
static bool outside_value(const css_engine* e, const css_custom* base, const char* name, uint32_t len,
                          const css_token** t, uint32_t* n) {
    const css_registered* r = css_find_registered(e, name, len);
    if (r == NULL || r->inherits) {
        const css_custom_entry* x = own_find(base, name, len);
        if (x != NULL) {
            return entry_value(x, t, n);
        }
    }
    *t = r != NULL ? r->initial : NULL;
    *n = r != NULL ? r->ninitial : 0;
    return *t != NULL;
}

// The value of a custom property on an element with map m.
static bool custom_value(const css_engine* e, const css_custom* m, const char* name, uint32_t len,
                         const css_token** t, uint32_t* n) {
    const css_custom_entry* x = own_find(m, name, len);
    if (x != NULL) {
        return entry_value(x, t, n);
    }
    return outside_value(e, m != NULL ? m->base : NULL, name, len, t, n);
}

static bool resolve_custom(var_ctx* vc, work_custom* c);

// What var(name) substitutes: the property's resolved tokens, or false
// (guaranteed-invalid).
static bool var_value(var_ctx* vc, const css_token* name, const css_token** t, uint32_t* n) {
    if (vc->work) {
        uint32_t k = work_find(vc->st, name->s, name->len, false);
        if (k == UINT32_MAX) {
            return outside_value(vc->st->e, vc->base, name->s, name->len, t, n);
        }
        if (!resolve_custom(vc, &works(vc->st)[k])) {
            return false;
        }
        *t = works(vc->st)[k].t;
        *n = works(vc->st)[k].n;
        return true;
    }
    return custom_value(vc->st->e, vc->map, name->s, name->len, t, n);
}

static bool is_opener(uint8_t type) {
    return type == CT_FUNCTION || type == CT_LPAREN || type == CT_LBRACKET || type == CT_LBRACE;
}

static bool is_closer(uint8_t type) {
    return type == CT_RPAREN || type == CT_RBRACKET || type == CT_RBRACE;
}

// The index of the closer of the opener at k (n if unclosed).
static uint32_t closer(const css_token* t, uint32_t k, uint32_t n) {
    int depth = 0;
    for (uint32_t i = k; i < n; i++) {
        if (is_opener(t[i].type)) {
            depth++;
        } else if (is_closer(t[i].type) && --depth == 0) {
            return i;
        }
    }
    return n;
}

// Resolves a custom property declared on this element (cycles: invalid).
static bool resolve_custom(var_ctx* vc, work_custom* c) {
    if (c->state == 3 || c->state == 0) {
        return c->state == 3;
    }
    if (c->state == 2 || vc->depth > 64) {
        c->state = 0;  // a cycle
        return false;
    }
    bool refs = false;
    for (uint32_t k = 0; k < c->n && !refs; k++) {
        refs = c->t[k].type == CT_FUNCTION && (css_ieq(c->t[k].s, c->t[k].len, "var")
                                              || css_ieq(c->t[k].s, c->t[k].len, "env"));
    }
    if (!refs) {
        c->state = 3;  // nothing to substitute: the declared tokens, shared
        return true;
    }
    c->state = 2;
    vc->depth++;
    hbuf* tb = &vc->st->toks;
    uint32_t mark = tb->len;
    bool ok = subst(vc, c->t, c->n);
    vc->depth--;
    if (!ok || c->state != 2) {
        tb->len = mark;
        c->state = 0;
        return false;
    }
    uint32_t n = (tb->len - mark) / sizeof(css_token);
    css_token* out = (css_token*) arena_alloc(&vc->st->mem, sizeof(css_token) * (n ? n : 1));
    if (out == NULL) {
        vc->st->out_of_memory = true;
        tb->len = mark;
        c->state = 0;
        return false;
    }
    const css_token* src = (const css_token*) (tb->p + mark);
    for (uint32_t k = 0; k < n; k++) {
        out[k] = src[k];
    }
    tb->len = mark;
    c->t = out;
    c->n = n;
    c->state = 3;
    return true;
}

// Appends t[0..n) to st->toks with every var() replaced.
static bool subst(var_ctx* vc, const css_token* t, uint32_t n) {
    hbuf* tb = &vc->st->toks;
    for (uint32_t k = 0; k < n; k++) {
        bool var = t[k].type == CT_FUNCTION && css_ieq(t[k].s, t[k].len, "var");
        bool env = t[k].type == CT_FUNCTION && css_ieq(t[k].s, t[k].len, "env");
        if (!var && !env) {
            if (!hbuf_push(tb, &t[k], sizeof(css_token))) {
                return false;
            }
            if (tb->len / sizeof(css_token) > MAX_SUBST_TOKENS) {
                return false;
            }
            continue;
        }
        uint32_t e = closer(t, k, n);
        uint32_t a = k + 1;
        while (a < e && t[a].type == CT_WS) {
            a++;
        }
        if (a >= e || t[a].type != CT_IDENT) {
            return false;
        }
        const css_token* name = &t[a];
        a++;
        while (a < e && t[a].type == CT_WS) {
            a++;
        }
        bool fallback = a < e && t[a].type == CT_COMMA;
        if (a < e && !fallback) {
            return false;
        }
        if (var && (name->len < 2 || name->s[0] != '-' || name->s[1] != '-')) {
            return false;
        }
        const css_token* vt;
        uint32_t vn;
        if (var && var_value(vc, name, &vt, &vn)) {
            if (!subst(vc, vt, vn)) {  // resolved: no var() left, just copies
                return false;
            }
        } else if (fallback) {
            if (vc->depth > 64) {
                return false;
            }
            vc->depth++;
            bool ok = subst(vc, t + a + 1, e - a - 1);
            vc->depth--;
            if (!ok) {
                return false;
            }
        } else {
            return false;
        }
        k = e;
    }
    return true;
}

// ---- the cascade for one element ----

typedef struct {
    css_styler* st;
    const css_style* parent;
    const dom_node* el;
    css_compute_ctx cc;
    bool quirks;
} el_ctx;

static const cand* best(const cand* cs, uint32_t n, uint16_t prop, uint64_t below, bool ua_only) {
    const cand* b = NULL;
    for (uint32_t k = 0; k < n; k++) {
        const cand* c = &cs[k];
        if (c->prop != prop || c->k1 >= below || (ua_only && c->level != L_UA && c->level != L_UA_IMP)) {
            continue;
        }
        if (cand_beats(c, b)) {
            b = c;
        }
    }
    return b;
}

// ---- the ancestor filter ----

// A counting filter over the ids, classes and tags of the element being
// styled's ancestors: two probes per hash into ANC_SLOTS counters.
#define ANC_SLOTS 4096

static void anc_count(css_styler* st, uint32_t h, int delta) {
    st->anc[h % ANC_SLOTS] += (uint32_t) delta;
    st->anc[(h >> 12) % ANC_SLOTS] += (uint32_t) delta;
}

static bool anc_maybe(const css_styler* st, uint32_t h) {
    return st->anc[h % ANC_SLOTS] != 0 && st->anc[(h >> 12) % ANC_SLOTS] != 0;
}

// Adds (delta 1) or removes (-1) el's hashes as its subtree is entered/left.
static void anc_update(css_styler* st, const dom_node* el, int delta) {
    anc_count(st, anc_hash(ANC_TAG, el->name, el->name_len), delta);
    const dom_attr* id = attr(el, "id");
    if (id != NULL && id->value_len > 0) {
        anc_count(st, anc_hash(ANC_ID, id->value, id->value_len), delta);
    }
    const dom_attr* cls = attr(el, "class");
    for (uint32_t i = 0; cls != NULL && i < cls->value_len;) {
        while (i < cls->value_len && is_ws(cls->value[i])) {
            i++;
        }
        uint32_t s = i;
        while (i < cls->value_len && !is_ws(cls->value[i])) {
            i++;
        }
        if (i > s) {
            anc_count(st, anc_hash(ANC_CLASS, cls->value + s, i - s), delta);
        }
    }
}

static bool anc_rejects(const css_styler* st, const idx_entry* x) {
    for (uint32_t k = 0; k < ANC_HASHES && x->anc[k] != 0; k++) {
        if (!anc_maybe(st, x->anc[k])) {
            return true;
        }
    }
    return false;
}

static void match_rules(css_engine* e, css_styler* st, const dom_node* el, bool quirks) {
    const struct css_index* ix = e->index;
    const css_rule* rules = (const css_rule*) e->rules.p;
    css_match_ctx mc = {quirks, NULL, NULL, &st->budget};
    uint32_t seen[64];
    uint32_t nseen = 0;
    uint32_t buckets[66];
    uint32_t nb = 0;
    const dom_attr* id = attr(el, "id");
    if (id != NULL && id->value_len > 0) {
        buckets[nb++] = B_ID + hash_lower(id->value, id->value_len) % IDX_SLOTS;
    }
    buckets[nb++] = B_TAG + hash_lower(el->name, el->name_len) % IDX_SLOTS;
    buckets[nb++] = B_UNIVERSAL;
    const dom_attr* cls = attr(el, "class");
    uint32_t ci = 0;
    for (;;) {
        // Every bucket, then the class buckets one at a time.
        while (nb > 0) {
            uint32_t b = buckets[--nb];
            bool dup = false;
            for (uint32_t k = 0; k < nseen && !dup; k++) {
                dup = seen[k] == b;
            }
            if (dup) {
                continue;
            }
            if (nseen < 64) {
                seen[nseen++] = b;
            }
            for (uint32_t k = ix->start[b]; k < ix->start[b + 1]; k++) {
                if (anc_rejects(st, &ix->e[k])) {
                    continue;
                }
                const css_rule* r = &rules[ix->e[k].rule];
                const css_selector* s = &r->sel->s[ix->e[k].sel];
                if (s->pseudo != PE_NONE || !css_match_selector(s, el, &mc)) {
                    continue;
                }
                bool layered = r->layer != 0;
                uint32_t rank = ((const css_layer*) e->layers.p)[r->layer].rank;
                uint8_t lv = r->origin == ORIGIN_UA ? L_UA : r->origin == ORIGIN_HINTS ? L_HINTS : L_AUTHOR;
                if (!push_cands(st, r->d, r->nd, lv, layered || r->origin == ORIGIN_AUTHOR, rank, s->specificity,
                                r->order)) {
                    st->out_of_memory = true;
                }
            }
        }
        if (cls == NULL) {
            break;
        }
        while (ci < cls->value_len && is_ws(cls->value[ci])) {
            ci++;
        }
        if (ci >= cls->value_len) {
            break;
        }
        uint32_t s = ci;
        while (ci < cls->value_len && !is_ws(cls->value[ci])) {
            ci++;
        }
        buckets[nb++] = B_CLASS + hash_lower(cls->value + s, ci - s) % IDX_SLOTS;
    }
}

// Hash-consing compares the values' bytes (every parser and the compute
// step zero a css_value before filling it, so padding is defined too).
static uint32_t style_hash(const css_style* s) {
    uint64_t h = 0x9e3779b97f4a7c15ull;
    for (uint32_t k = 0; k + 8 <= sizeof(s->v); k += 8) {
        uint64_t w;
        __builtin_memcpy(&w, (const uint8_t*) s->v + k, 8);
        h = (h ^ w) * 0xff51afd7ed558ccdull;
        h ^= h >> 29;
    }
    uint32_t mul;
    __builtin_memcpy(&mul, &s->font_mul, 4);
    uint64_t tail = (uint64_t) mul << 32 | (uint32_t) s->font_kw << 16 | (uint32_t) s->monospace << 8 | s->item
                    | (uint32_t) s->orig_inline << 24;
    h = (h ^ tail) * 0xff51afd7ed558ccdull;
    h = (h ^ (uint64_t) (uintptr_t) s->custom) * 0xff51afd7ed558ccdull;
    return (uint32_t) (h ^ (h >> 32));
}

static bool style_eq(const css_style* a, const css_style* b) {
    return a->font_kw == b->font_kw && a->font_mul == b->font_mul && a->monospace == b->monospace
           && a->item == b->item && a->orig_inline == b->orig_inline && a->custom == b->custom && __builtin_memcmp(a->v, b->v, sizeof(a->v)) == 0;
}

// Doubles the buckets once there are more styles than buckets.
static void intern_grow(css_styler* st) {
    uint32_t nb = st->buckets * 2;
    css_style** t = (css_style**) arena_alloc(&st->mem, sizeof(css_style*) * nb);
    if (t == NULL) {
        return;  // longer chains, still correct
    }
    for (uint32_t b = 0; b < st->buckets; b++) {
        for (css_style* x = st->table[b]; x != NULL;) {
            css_style* next = x->next;
            x->next = t[x->hash & (nb - 1)];
            t[x->hash & (nb - 1)] = x;
            x = next;
        }
    }
    st->table = t;
    st->buckets = nb;
}

static const css_style* intern(css_styler* st, const css_style* s) {
    uint32_t h = style_hash(s);
    uint32_t b = h & (st->buckets - 1);
    for (css_style* x = st->table[b]; x != NULL; x = x->next) {
        if (x->hash == h && style_eq(x, s)) {
            return x;
        }
    }
    css_style* n = (css_style*) arena_alloc(&st->mem, sizeof(css_style));
    if (n == NULL) {
        return NULL;
    }
    *n = *s;
    n->hash = h;
    n->next = st->table[b];
    st->table[b] = n;
    if (++st->styles > st->buckets) {
        intern_grow(st);
    }
    return n;
}

static bool tokens_eq(const css_token* a, uint32_t an, const css_token* b, uint32_t bn) {
    return an == bn && (a == b || __builtin_memcmp(a, b, sizeof(css_token) * an) == 0);
}

// An element's custom properties (see css_custom): the parent's map when
// nothing differs, else own entries over a shared base. Linear in the own
// entries (name lookups hashed); the work is charged to the match budget
// (4 units an entry), and once that is spent an element keeps its
// parent's.
static const css_custom* compute_customs(el_ctx* x, const cand* cs, uint32_t n, var_ctx* vc) {
    css_styler* st = x->st;
    css_engine* e = st->e;
    const css_custom* pc = x->parent != NULL ? x->parent->custom : NULL;
    uint32_t ndecl = 0;
    for (uint32_t k = 0; k < n; k++) {
        ndecl += cs[k].prop == P_CUSTOM;
    }
    if (ndecl == 0 && (pc == NULL || !pc->noninh)) {
        return pc;  // the same values (non-inheriting registered ones come from the registration)
    }
    // The parent's own entries carry over (minus non-inheriting ones);
    // its base, or the parent itself when it is flat, is the base.
    const css_custom* base = pc == NULL ? NULL : pc->base != NULL ? pc->base : pc;
    const css_custom* carry = pc != NULL && pc->base != NULL ? pc : NULL;
    bool flatten = (carry != NULL ? carry->n : 0) + ndecl > MAX_OWN_CUSTOMS;
    uint64_t cost = (uint64_t) (carry != NULL ? carry->n : 0) + ndecl + (flatten && base != NULL ? base->n : 0);
    if (st->budget < 4 * cost) {
        st->budget = 0;
        return pc;
    }
    st->budget -= 4 * cost;
    st->customs.len = 0;
    if (!work_index_init(st, cost)) {
        st->out_of_memory = true;
        return pc;
    }
    const css_custom* from[2] = {flatten ? base : NULL, carry};
    for (int f = 0; f < 2; f++) {
        for (uint32_t k = 0; from[f] != NULL && k < from[f]->n; k++) {
            const css_custom_entry* c = &from[f]->e[k];
            const css_registered* r = css_find_registered(e, c->name, c->len);
            if (r != NULL && !r->inherits) {
                continue;
            }
            uint32_t i = work_find(st, c->name, c->len, true);
            if (i == UINT32_MAX) {
                st->out_of_memory = true;
                return pc;
            }
            works(st)[i].t = c->t;
            works(st)[i].n = c->n;
            works(st)[i].state = c->t != NULL ? 3 : 0;
        }
    }
    if (flatten) {
        base = NULL;
    }
    // This element's declarations: the winner per name.
    for (uint32_t k = 0; k < n; k++) {
        if (cs[k].prop != P_CUSTOM) {
            continue;
        }
        uint32_t i = work_find(st, cs[k].d->name, cs[k].d->name_len, true);
        if (i == UINT32_MAX) {
            st->out_of_memory = true;
            return pc;
        }
        if (cand_beats(&cs[k], works(st)[i].best)) {
            works(st)[i].best = &cs[k];
        }
    }
    uint32_t nw = st->customs.len / sizeof(work_custom);
    for (uint32_t i = 0; i < nw; i++) {
        work_custom* w = &works(st)[i];
        if (w->best == NULL) {
            continue;
        }
        const css_decl* d = w->best->d;
        if (d->flags & DF_WIDE) {
            const css_registered* reg = css_find_registered(e, d->name, d->name_len);
            uint16_t kw = d->v.kw;
            bool inh = kw == K_INHERIT || ((kw == K_UNSET || kw == K_REVERT || kw == K_REVERT_LAYER)
                                           && (reg == NULL || reg->inherits));
            const css_token* t;
            uint32_t tn;
            bool ok = inh ? custom_value(e, pc, d->name, d->name_len, &t, &tn)
                          : (t = reg != NULL ? reg->initial : NULL, tn = reg != NULL ? reg->ninitial : 0, t != NULL);
            w->t = ok ? t : NULL;
            w->n = ok ? tn : 0;
            w->state = ok ? 3 : 0;
        } else {
            w->t = (const css_token*) d->v.u.p;
            w->n = d->v.n;
            w->state = 1;
        }
    }
    vc->work = true;
    vc->base = base;
    bool same = !flatten && (pc == NULL || !pc->noninh);
    for (uint32_t i = 0; i < nw; i++) {
        work_custom* w = &works(st)[i];
        if (w->state == 1) {
            resolve_custom(vc, w);
        }
        if (w->state != 3) {
            w->t = NULL;
            w->n = 0;
        }
        // Does the element see what its parent sees for this name?
        const css_token* pt;
        uint32_t pn;
        bool pv = custom_value(e, pc, w->name, w->len, &pt, &pn);
        same = same && (pv ? w->t != NULL && tokens_eq(w->t, w->n, pt, pn) : w->t == NULL);
    }
    vc->work = false;
    if (same) {
        return pc;  // e.g. * { --tw-x: 0 }: one map for the whole page
    }
    uint32_t size = 4;
    while (size < 2 * nw) {
        size *= 2;
    }
    css_custom* out = (css_custom*) arena_alloc(&st->mem, sizeof(css_custom));
    css_custom_entry* ent = (css_custom_entry*) arena_alloc(&st->mem, sizeof(css_custom_entry) * (nw ? nw : 1));
    uint32_t* idx = (uint32_t*) arena_alloc(&st->mem, sizeof(uint32_t) * size);
    if (out == NULL || ent == NULL || idx == NULL) {
        st->out_of_memory = true;
        return pc;
    }
    out->noninh = false;
    for (uint32_t i = 0; i < nw; i++) {
        const work_custom* c = &works(st)[i];
        ent[i] = (css_custom_entry){c->name, c->len, c->t, c->n};
        uint32_t h = css_hash_bytes(c->name, c->len) & (size - 1);
        while (idx[h] != 0) {
            h = (h + 1) & (size - 1);
        }
        idx[h] = i + 1;
        const css_registered* r = css_find_registered(e, c->name, c->len);
        out->noninh = out->noninh || (r != NULL && !r->inherits);
    }
    out->n = nw;
    out->e = ent;
    out->idx = idx;
    out->mask = size - 1;
    out->base = base;
    return out;
}

// A pending-substitution declaration's value: 1 in out, 0 invalid at
// computed-value time, or a CSS-wide keyword the substitution produced
// (K_INHERIT, ...: var(--x, inherit) works like inherit).
static int substitute_decl(el_ctx* x, var_ctx* vc, const css_decl* d, uint16_t prop, css_value* out) {
    css_styler* st = x->st;
    st->toks.len = 0;
    if (!subst(vc, (const css_token*) d->v.u.p, d->v.n)) {
        return 0;
    }
    {
        const css_token* t = (const css_token*) st->toks.p;
        uint32_t nt = st->toks.len / sizeof(css_token);
        const css_token* only = NULL;
        uint32_t count = 0;
        for (uint32_t k = 0; k < nt; k++) {
            if (t[k].type != CT_WS) {
                only = &t[k];
                count++;
            }
        }
        if (count == 1 && only->type == CT_IDENT) {
            static const char wide[5][14] = {"inherit", "initial", "unset", "revert", "revert-layer"};
            static const uint16_t kws[5] = {K_INHERIT, K_INITIAL, K_UNSET, K_REVERT, K_REVERT_LAYER};
            for (int k = 0; k < 5; k++) {
                if (css_ieq(only->s, only->len, wide[k])) {
                    return kws[k];
                }
            }
        }
    }
    css_token eof = {0};
    eof.type = CT_EOF;
    if (!hbuf_push(&st->toks, &eof, sizeof(eof))) {
        return 0;
    }
    css_tokens ts = {(css_token*) st->toks.p, st->toks.len / (uint32_t) sizeof(css_token)};
    if (!css_match_blocks(&ts)) {
        return 0;
    }
    // Values may keep pointers to token strings: those live in an arena,
    // never in this buffer.
    bool ok = d->sh != SH_NONE ? css_parse_substituted_sh(&st->mem, d->name, d->name_len, prop, &ts, x->quirks, out)
                               : css_parse_substituted(&st->mem, prop, SH_NONE, &ts, x->quirks, out);
    if (ok) {
        css_resolve_urls(st->e, &st->mem, st->e->doc_base, prop, out);
    }
    return ok;
}

// content on an element (not a pseudo-element), as Chromium computes it:
// none is normal, attr() is the attribute's value, adjacent strings merge.
static void element_content(css_styler* st, const dom_node* el, css_style* s) {
    css_value* v = &s->v[P_CONTENT];
    if (v->type == CV_KW && v->kw == K_NONE) {
        v->kw = K_NORMAL;
        return;
    }
    if (v->type != CV_LIST) {
        return;
    }
    const css_value* in = (const css_value*) v->u.p;
    bool any = false;
    for (uint32_t k = 0; k < v->n; k++) {
        any = any || in[k].type == CV_ATTR || (k > 0 && in[k].type == CV_STR && in[k - 1].type == CV_STR);
    }
    if (!any) {
        return;
    }
    css_value* out = (css_value*) arena_alloc(&st->mem, sizeof(css_value) * v->n);
    if (out == NULL) {
        return;
    }
    uint32_t n = 0;
    for (uint32_t k = 0; k < v->n; k++) {
        css_value item = in[k];
        if (item.type == CV_ATTR) {
            char name[64];
            uint32_t nl = item.n < 63 ? item.n : 63;
            for (uint32_t q = 0; q < nl; q++) {
                char c = ((const char*) item.u.p)[q];
                name[q] = (char) lower((uint8_t) c);
            }
            name[nl] = 0;
            const dom_attr* a = attr(el, name);
            item.type = CV_STR;
            item.u.p = a != NULL ? a->value : "";
            item.n = a != NULL ? a->value_len : 0;
        }
        if (item.type == CV_STR && n > 0 && out[n - 1].type == CV_STR) {
            uint32_t len = out[n - 1].n + item.n;
            char* m = (char*) arena_alloc(&st->mem, len + 1);
            if (m == NULL) {
                return;
            }
            for (uint32_t q = 0; q < out[n - 1].n; q++) {
                m[q] = ((const char*) out[n - 1].u.p)[q];
            }
            for (uint32_t q = 0; q < item.n; q++) {
                m[out[n - 1].n + q] = ((const char*) item.u.p)[q];
            }
            out[n - 1].u.p = m;
            out[n - 1].n = len;
            continue;
        }
        out[n++] = item;
    }
    v->u.p = out;
    v->n = n;
}

// layout_parent: the nearest ancestor that makes a box (display: contents
// ones skipped) - flex and grid items are blockified against it.
static const css_style* style_element(css_styler* st, const dom_node* el, const css_style* parent,
                                      const css_style* layout_parent, const css_style* root, bool quirks) {
    css_engine* e = st->e;
    st->cands.len = 0;
    st->decls.len = 0;
    match_rules(e, st, el, quirks);
    // Presentational hints and the style attribute.
    st->text.len = 0;
    build_hints(&st->text, el);
    if (st->text.len > 0) {
        uint32_t mark = st->decls.len;
        css_parse_inline_style(e, &st->mem, (const char*) st->text.p, st->text.len, &st->decls, &st->lex);
        uint32_t nd = (st->decls.len - mark) / sizeof(css_decl);
        // Copy out: the cands point at them while decls may still grow.
        css_decl* d = (css_decl*) arena_alloc(&st->mem, sizeof(css_decl) * (nd ? nd : 1));
        if (d != NULL) {
            const css_decl* src = (const css_decl*) (st->decls.p + mark);
            for (uint32_t k = 0; k < nd; k++) {
                d[k] = src[k];
            }
            push_cands(st, d, nd, L_HINTS, false, 0, 0, 0);
        }
        st->decls.len = mark;
    }
    const dom_attr* sa = attr(el, "style");
    if (sa != NULL && sa->value_len > 0) {
        css_parse_inline_style(e, &st->mem, sa->value, sa->value_len, &st->decls, &st->lex);
        uint32_t nd = st->decls.len / sizeof(css_decl);
        css_decl* d = (css_decl*) arena_alloc(&st->mem, sizeof(css_decl) * (nd ? nd : 1));
        if (d != NULL) {
            const css_decl* src = (const css_decl*) st->decls.p;
            for (uint32_t k = 0; k < nd; k++) {
                d[k] = src[k];
            }
            push_cands(st, d, nd, L_INLINE, false, 0, 0, 0);
        }
        st->decls.len = 0;
    }
    cand* cs = (cand*) st->cands.p;
    uint32_t n = st->cands.len / sizeof(cand);

    el_ctx x = {st, parent, el, {0}, quirks};
    // direction first: it decides where logical properties go.
    bool rtl = parent != NULL && parent->v[P_DIRECTION].kw == K_RTL;
    const cand* dw = best(cs, n, P_DIRECTION, UINT64_MAX, false);
    if (dw != NULL && !(dw->d->flags & (DF_WIDE | DF_PENDING))) {
        rtl = dw->d->v.kw == K_RTL;
    } else if (dw != NULL && (dw->d->flags & DF_WIDE) && dw->d->v.kw == K_INITIAL) {
        rtl = false;
    }
    if (rtl) {
        for (uint32_t k = 0; k < n; k++) {
            if (cs[k].d->flags & DF_FLIP) {
                cs[k].prop = flip_prop(cs[k].prop);
            }
        }
    }
    // Winners.
    const cand* win[P_COUNT];
    for (int p = 0; p < P_COUNT; p++) {
        win[p] = NULL;
    }
    for (uint32_t k = 0; k < n; k++) {
        if (cs[k].prop < P_COUNT && cand_beats(&cs[k], win[cs[k].prop])) {
            win[cs[k].prop] = &cs[k];
        }
    }
    var_ctx vc = {st, false, NULL, NULL, 0};
    const css_custom* custom = compute_customs(&x, cs, n, &vc);
    vc.map = custom;  // var() in the element's own properties reads the resolved map
    css_value spec[P_COUNT];
    bool inherited[P_COUNT];
    for (int p = 0; p < P_COUNT; p++) {
        const cand* w = win[p];
        int unset = 0;  // 1: unset, 2: inherit, 3: initial
        css_value v;
        for (int guard = 0; guard < 8; guard++) {
            if (w == NULL) {
                unset = 1;
                break;
            }
            const css_decl* d = w->d;
            uint16_t sub_kw = 0;
            if (d->flags & DF_PENDING) {
                int r = substitute_decl(&x, &vc, d, (uint16_t) p, &v);
                if (r == 0) {
                    unset = 1;
                    break;
                }
                if (r == 1) {
                    break;
                }
                sub_kw = (uint16_t) r;
            }
            if ((d->flags & DF_WIDE) || sub_kw) {
                uint16_t kw = sub_kw ? sub_kw : d->v.kw;
                if (kw == K_REVERT) {
                    if (w->level == L_UA || w->level == L_UA_IMP) {
                        unset = 1;
                        break;
                    }
                    w = best(cs, n, (uint16_t) p, UINT64_MAX, true);
                    continue;
                }
                if (kw == K_REVERT_LAYER) {
                    // Back to the previous layer (or origin).
                    uint64_t floor = w->k1 & ~(((uint64_t) 1 << 30) - 1);
                    w = best(cs, n, (uint16_t) p, floor, false);
                    continue;
                }
                unset = kw == K_INHERIT ? 2 : kw == K_INITIAL ? 3 : 1;
                break;
            }
            v = d->v;
            break;
        }
        if (unset == 1) {
            unset = (g_css_prop_flags[p] & PF_INH) ? 2 : 3;
        }
        inherited[p] = false;
        if (unset == 2 && parent != NULL) {
            spec[p] = parent->v[p];
            inherited[p] = true;
        } else if (unset != 0) {
            spec[p] = *css_initial_value((uint16_t) p);
        } else {
            spec[p] = v;
        }
    }
    css_style s;
    for (uint32_t k = 0; k < sizeof(s); k++) {
        ((uint8_t*) &s)[k] = 0;
    }
    css_compute_ctx cc = {parent,
                          root != NULL ? root->v[P_FONT_SIZE].num : 0,
                          0,
                          e->vw,
                          e->vh,
                          quirks};
    if (root != NULL) {
        const css_value* lh = &root->v[P_LINE_HEIGHT];
        cc.root_line_height = lh->type == CV_KW ? root->v[P_FONT_SIZE].num * 1.2f
                              : lh->type == CV_NUM ? lh->num * root->v[P_FONT_SIZE].num
                              : lh->type == CV_LEN ? lh->num
                                                   : root->v[P_FONT_SIZE].num * 1.2f;
    }
    if (!css_compute_style(&st->mem, spec, inherited, &cc, &s)) {
        st->out_of_memory = true;
        return NULL;
    }
    s.custom = custom;
    element_content(st, el, &s);
    css_blockify(&s, root == NULL, layout_parent);
    return intern(st, &s);
}

bool css_style_document(css_engine* e, dom_document* doc, css_styler* out) {
    *out = (css_styler){0};
    out->e = e;
    out->buckets = 4096;
    out->table = (css_style**) arena_alloc(&out->mem, sizeof(css_style*) * out->buckets);
    out->anc = (uint32_t*) arena_alloc(&out->mem, sizeof(uint32_t) * ANC_SLOTS);
    uint32_t elements;
    if (out->table == NULL || out->anc == NULL || !css_engine_finish(e)
        || !css_index_siblings(doc->root, &out->cands, &elements)) {
        return false;
    }
    out->budget = out->budget_total = CSS_MATCH_BUDGET(elements);
    bool quirks = doc->quirks == DOM_QUIRKS;
    const css_style* root = NULL;
    // Pre-order over the document; an element's parent is styled first.
    dom_node* n = doc->root->first;
    while (n != NULL && !out->out_of_memory) {
        if (n->type == DOM_ELEMENT) {
            const css_style* parent = n->parent != NULL && n->parent->type == DOM_ELEMENT
                                          ? (const css_style*) n->parent->style
                                          : NULL;
            const css_style* lp = parent;
            for (const dom_node* a = n->parent; lp != NULL && lp->v[P_DISPLAY].kw == K_CONTENTS;) {
                a = a->parent;
                lp = a != NULL && a->type == DOM_ELEMENT ? (const css_style*) a->style : NULL;
            }
            const css_style* s = style_element(out, n, parent, lp, parent == NULL ? NULL : root, quirks);
            if (s == NULL) {
                out->out_of_memory = true;
                break;
            }
            n->style = s;
            if (parent == NULL && root == NULL) {
                root = s;
            }
            out->elements++;
        }
        if (n->first != NULL && n->type == DOM_ELEMENT) {
            anc_update(out, n, 1);  // its children's ancestors from here on
            n = n->first;
            continue;
        }
        while (n != NULL && n->next == NULL) {
            n = n->parent;
            if (n == doc->root) {
                n = NULL;
            } else if (n->type == DOM_ELEMENT) {
                anc_update(out, n, -1);  // its subtree is done
            }
        }
        if (n != NULL) {
            n = n->next;
        }
    }
    return !out->out_of_memory;
}

void css_styler_free(css_styler* s) {
    hbuf_free(&s->cands);
    hbuf_free(&s->decls);
    hbuf_free(&s->toks);
    hbuf_free(&s->text);
    hbuf_free(&s->customs);
    hbuf_free(&s->cidx);
    css_lex_scratch_free(&s->lex);
    arena_free(&s->mem);
}

// ---- sheets ----

static bool has_token(const char* s, uint32_t len, const char* word) {
    uint32_t i = 0;
    uint32_t wl = slen(word);
    while (i < len) {
        while (i < len && is_ws(s[i])) {
            i++;
        }
        uint32_t st = i;
        while (i < len && !is_ws(s[i])) {
            i++;
        }
        if (i - st == wl && css_ieq(s + st, wl, word)) {
            return true;
        }
    }
    return false;
}

static bool css_type_ok(const dom_node* el) {
    const dom_attr* t = attr(el, "type");
    return t == NULL || t->value_len == 0 || css_ieq(t->value, t->value_len, "text/css");
}

bool css_collect_sheets(css_engine* e, const dom_document* doc, const char* base) {
    e->doc_base = base;  // the caller keeps it while it styles
    hbuf text = {0};
    bool ok = true;
    const dom_node* n = doc->root->first;
    while (n != NULL && ok) {
        if (n->type == DOM_ELEMENT) {
            const dom_attr* media = attr(n, "media");
            if ((n->ns == DOM_NS_HTML || n->ns == DOM_NS_SVG) && bytes_eq(n->name, n->name_len, "style", 5)
                && css_type_ok(n)) {
                text.len = 0;
                for (const dom_node* c = n->first; c != NULL; c = c->next) {
                    if (c->type == DOM_TEXT) {
                        ok = ok && hbuf_push(&text, c->data, c->data_len);
                    }
                }
                ok = ok && css_add_sheet(e, text.p, text.len, ORIGIN_AUTHOR, base, media ? media->value : NULL,
                                         media ? media->value_len : 0);
            } else if (name_is(n, "link") && e->fetch != NULL && css_type_ok(n)) {
                const dom_attr* rel = attr(n, "rel");
                const dom_attr* href = attr(n, "href");
                if (rel != NULL && href != NULL && href->value_len > 0 && has_token(rel->value, rel->value_len, "stylesheet")
                    && !has_token(rel->value, rel->value_len, "alternate")
                    && (media == NULL || css_media_text_matches(e, media->value, media->value_len))) {
                    hbuf data = {0};
                    hbuf nb = {0};
                    if (e->fetch(e->fetch_ctx, base, href->value, href->value_len, &data, &nb) && hbuf_putc(&nb, 0)) {
                        char* b2 = (char*) arena_alloc(&e->mem, nb.len);
                        if (b2 != NULL) {
                            for (uint32_t k = 0; k < nb.len; k++) {
                                b2[k] = (char) nb.p[k];
                            }
                            ok = css_add_sheet(e, data.p, data.len, ORIGIN_AUTHOR, b2, NULL, 0);
                        }
                    }
                    hbuf_free(&data);
                    hbuf_free(&nb);
                }
            }
        }
        if (n->first != NULL && n->type == DOM_ELEMENT) {
            n = n->first;
            continue;
        }
        while (n != NULL && n->next == NULL) {
            n = n->parent;
            if (n == doc->root) {
                n = NULL;
            }
        }
        if (n != NULL) {
            n = n->next;
        }
    }
    hbuf_free(&text);
    return ok;
}

// ---- the dump ----

bool css_dump_styles(const dom_document* doc, float vw, float vh, hbuf* out, css_dump_flush flush, void* ctx) {
    put_s(out, "viewport ");
    css_fmt_number(out, vw);
    hbuf_putc(out, ' ');
    css_fmt_number(out, vh);
    hbuf_putc(out, '\n');
    uint32_t index = 0;
    const dom_node* n = doc->root->first;
    while (n != NULL) {
        if (n->type == DOM_ELEMENT && n->style != NULL) {
            const css_style* s = (const css_style*) n->style;
            for (int p = 0; p < P_COUNT; p++) {
                if (!(g_css_prop_flags[p] & PF_DUMP)) {
                    continue;
                }
                put_u(out, index);
                hbuf_putc(out, ' ');
                hbuf_push(out, n->name, n->name_len);
                hbuf_putc(out, ' ');
                put_s(out, g_css_prop_names[p]);
                put_s(out, ": ");
                css_serialize(s, (uint16_t) p, out);
                hbuf_putc(out, '\n');
            }
            index++;
            if (flush != NULL && out->len >= 65536 && !out->failed) {
                flush(ctx, out->p, out->len);
                out->len = 0;
            }
        }
        if (n->first != NULL && n->type == DOM_ELEMENT) {
            n = n->first;
            continue;
        }
        while (n != NULL && n->next == NULL) {
            n = n->parent;
            if (n == doc->root) {
                n = NULL;
            }
        }
        if (n != NULL) {
            n = n->next;
        }
    }
    if (flush != NULL && out->len != 0 && !out->failed) {
        flush(ctx, out->p, out->len);
        out->len = 0;
    }
    return !out->failed;
}
