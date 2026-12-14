// The grid properties: see grid.h.

#include "grid.h"

static void put_s(hbuf* out, const char* s) {
    uint32_t n = 0;
    while (s[n]) {
        n++;
    }
    hbuf_push(out, s, n);
}

// The component values of [i, end): their start indexes into c (at most
// cap; returns how many there are, cap + 1 if more).
static uint32_t comps(const css_tokens* ts, uint32_t i, uint32_t end, uint32_t* c, uint32_t cap) {
    uint32_t n = 0;
    i = css_skip_ws(ts, i, end);
    while (i < end) {
        if (n == cap) {
            return cap + 1;
        }
        c[n++] = i;
        uint32_t nx = css_next(ts, i);
        i = css_skip_ws(ts, nx > end ? end : nx, end);
    }
    return n;
}

static uint32_t comp_end(const css_tokens* ts, uint32_t c, uint32_t end) {
    uint32_t e = css_next(ts, c);
    return e > end ? end : e;
}

static bool is_slash(const css_tokens* ts, uint32_t c) {
    return css_is_delim(&ts->t[c], '/');
}

// The top-level '/' positions of [i, end), at most cap (returns how many,
// cap + 1 if more).
static uint32_t slashes(const css_tokens* ts, uint32_t i, uint32_t end, uint32_t* at, uint32_t cap) {
    uint32_t n = 0;
    for (i = css_skip_ws(ts, i, end); i < end;) {
        if (is_slash(ts, i)) {
            if (n == cap) {
                return cap + 1;
            }
            at[n++] = i;
        }
        uint32_t nx = css_next(ts, i);
        i = css_skip_ws(ts, nx > end ? end : nx, end);
    }
    return n;
}

static bool empty_range(const css_tokens* ts, uint32_t i, uint32_t end) {
    return css_skip_ws(ts, i, end) >= end;
}

// A <custom-ident> as grid line names take it (not span, auto or a
// CSS-wide keyword).
static bool custom_ident(const css_token* t) {
    static const char bad[8][13] = {"span", "auto", "initial", "inherit", "unset", "default", "revert", "revert-layer"};
    if (t->type != CT_IDENT) {
        return false;
    }
    for (int k = 0; k < 8; k++) {
        if (css_ieq(t->s, t->len, bad[k])) {
            return false;
        }
    }
    return true;
}

// ---- track lists ----

static bool parse_breadth(arena* mem, const css_tokens* ts, uint32_t i, uint32_t end, bool fr_ok, css_value* out) {
    *out = (css_value){0};
    i = css_skip_ws(ts, i, end);
    if (i >= end || !empty_range(ts, css_next(ts, i), end)) {
        return false;
    }
    const css_token* t = &ts->t[i];
    if (t->type == CT_IDENT) {
        uint16_t k = css_keyword_of(t, KW_LIST(K_AUTO, K_MIN_CONTENT, K_MAX_CONTENT));
        if (k == K_INVALID) {
            return false;
        }
        out->type = CV_KW;
        out->kw = k;
        return true;
    }
    if (t->type == CT_DIMENSION && css_ieq(t->u, t->ulen, "fr")) {
        if (!fr_ok || t->num < 0) {
            return false;
        }
        out->type = CV_NUM;
        out->num = (float) t->num;
        return true;
    }
    return css_parse_length(mem, ts, i, end, CSS_LP_LENGTH | CSS_LP_PERCENT | CSS_LP_UNITLESS_ZERO, out);
}

static bool is_len(const css_value* v) {
    return v->type == CV_LEN || v->type == CV_CALC;
}

// <fixed-size>: a length-percentage in min or max (and no fr in min).
static bool fixed_track(const css_gtrack* t) {
    return t->form != CSS_GT_FIT && (is_len(&t->min) || is_len(&t->max));
}

// The function's arguments split at its top-level commas: [s[k], e[k]).
static uint32_t fn_args(const css_tokens* ts, uint32_t f, uint32_t* s, uint32_t* e, uint32_t cap) {
    uint32_t close = ts->t[f].end, n = 0, start = f + 1;
    for (uint32_t i = f + 1;;) {
        if (i >= close || ts->t[i].type == CT_COMMA) {
            if (n == cap) {
                return cap + 1;
            }
            s[n] = start;
            e[n++] = i < close ? i : close;
            if (i >= close) {
                return n;
            }
            start = ++i;
            continue;
        }
        i = css_next(ts, i);
    }
}

static bool parse_track(arena* mem, const css_tokens* ts, uint32_t c, uint32_t end, css_gtrack* out) {
    *out = (css_gtrack){0};
    const css_token* t = &ts->t[c];
    uint32_t s[3], e[3];
    if (t->type == CT_FUNCTION && css_ieq(t->s, t->len, "minmax")) {
        if (fn_args(ts, c, s, e, 2) != 2 || !parse_breadth(mem, ts, s[0], e[0], false, &out->min)
            || !parse_breadth(mem, ts, s[1], e[1], true, &out->max)) {
            return false;
        }
        out->form = CSS_GT_MINMAX;
        return true;
    }
    if (t->type == CT_FUNCTION && css_ieq(t->s, t->len, "fit-content")) {
        if (fn_args(ts, c, s, e, 1) != 1
            || !css_parse_length(mem, ts, css_skip_ws(ts, s[0], e[0]), e[0],
                                 CSS_LP_LENGTH | CSS_LP_PERCENT | CSS_LP_UNITLESS_ZERO, &out->max)) {
            return false;
        }
        out->min.type = CV_KW;
        out->min.kw = K_AUTO;
        out->form = CSS_GT_FIT;
        return true;
    }
    if (!parse_breadth(mem, ts, c, comp_end(ts, c, end), true, &out->max)) {
        return false;
    }
    out->min = out->max;
    if (out->max.type == CV_NUM) {
        out->min = (css_value){0};
        out->min.type = CV_KW;
        out->min.kw = K_AUTO;
    }
    out->form = CSS_GT_ONE;
    return true;
}

static bool parse_names(arena* mem, const css_tokens* ts, uint32_t lb, css_gitem* out) {
    uint32_t close = ts->t[lb].end, n = 0;
    for (uint32_t i = lb + 1; i < close; i++) {
        if (ts->t[i].type == CT_WS) {
            continue;
        }
        if (!custom_ident(&ts->t[i])) {
            return false;
        }
        n++;
    }
    css_gname* names = n ? (css_gname*) arena_alloc(mem, sizeof(css_gname) * n) : NULL;
    if (n && names == NULL) {
        return false;
    }
    n = 0;
    for (uint32_t i = lb + 1; i < close; i++) {
        if (ts->t[i].type != CT_WS) {
            names[n++] = (css_gname){ts->t[i].s, ts->t[i].len};
        }
    }
    *out = (css_gitem){0};
    out->kind = CSS_GI_NAMES;
    out->n = n;
    out->names = names;
    return true;
}

enum { TL_TEMPLATE, TL_EXPLICIT, TL_AUTO };

typedef struct {
    css_gitem* items;
    uint32_t n, cap;
    bool names_last;   // the last item was line names (two in a row are invalid)
    bool tracks;       // a track (or repeat) seen
    bool auto_rep;     // an auto repeat seen
    bool all_fixed;    // every track so far is a <fixed-size>
} tlist;

static css_gitem* tl_add(tlist* l) {
    return l->n < l->cap ? &l->items[l->n++] : NULL;
}

// One component c of a track list (a names block, a track, a repeat()).
static bool tl_comp(arena* mem, const css_tokens* ts, uint32_t c, uint32_t end, int mode, bool in_repeat, tlist* l) {
    const css_token* t = &ts->t[c];
    css_gitem* it;
    if (t->type == CT_LBRACKET) {
        if (mode == TL_AUTO || l->names_last || (it = tl_add(l)) == NULL || !parse_names(mem, ts, c, it)) {
            return false;
        }
        l->names_last = true;
        return true;
    }
    l->names_last = false;
    if (t->type == CT_FUNCTION && css_ieq(t->s, t->len, "repeat")) {
        if (mode != TL_TEMPLATE || in_repeat) {
            return false;
        }
        uint32_t s[2], e[2];
        if (fn_args(ts, c, s, e, 2) != 2 || (it = tl_add(l)) == NULL) {
            return false;
        }
        uint32_t head = l->n - 1;
        *it = (css_gitem){0};
        it->kind = CSS_GI_REPEAT;
        uint32_t k = css_skip_ws(ts, s[0], e[0]);
        if (k >= e[0] || !empty_range(ts, k + 1, e[0])) {
            return false;
        }
        const css_token* ct = &ts->t[k];
        if (ct->type == CT_NUMBER && (ct->flags & CTF_INTEGER) && ct->num >= 1) {
            it->rep = CSS_GR_COUNT;
            it->count = ct->num > CSS_GRID_MAX_LINES ? CSS_GRID_MAX_LINES : (uint32_t) ct->num;
        } else if (css_is_ident(ct, "auto-fill") || css_is_ident(ct, "auto-fit")) {
            if (l->auto_rep) {
                return false;
            }
            l->auto_rep = true;
            it->rep = css_is_ident(ct, "auto-fill") ? CSS_GR_FILL : CSS_GR_FIT;
        } else {
            return false;
        }
        bool fixed_only = it->rep != CSS_GR_COUNT;
        bool body_tracks = false;
        for (uint32_t b = css_skip_ws(ts, s[1], e[1]); b < e[1];) {
            if (ts->t[b].type != CT_LBRACKET) {
                body_tracks = true;
            }
            if (!tl_comp(mem, ts, b, e[1], mode, true, l)) {
                return false;
            }
            if (fixed_only && l->items[l->n - 1].kind == CSS_GI_TRACK && !fixed_track(&l->items[l->n - 1].t)) {
                return false;
            }
            uint32_t nx = css_next(ts, b);
            b = css_skip_ws(ts, nx > e[1] ? e[1] : nx, e[1]);
        }
        if (!body_tracks) {
            return false;
        }
        // Blink loses the line names after an auto repeat's last track when
        // none come before its first one (repeat(auto-fill, 10px [a]) is
        // repeat(auto-fill, 10px)): so do we, for the same lines.
        if (it->rep != CSS_GR_COUNT && l->items[head + 1].kind != CSS_GI_NAMES
            && l->items[l->n - 1].kind == CSS_GI_NAMES) {
            l->n--;
        }
        l->items[head].n = l->n - head - 1;
        l->names_last = false;
        l->tracks = true;
        return true;
    }
    if ((it = tl_add(l)) == NULL) {
        return false;
    }
    *it = (css_gitem){0};
    it->kind = CSS_GI_TRACK;
    if (!parse_track(mem, ts, c, end, &it->t)) {
        return false;
    }
    if (!fixed_track(&it->t)) {
        l->all_fixed = false;
    }
    l->tracks = true;
    return true;
}

static bool parse_list(arena* mem, const css_tokens* ts, uint32_t i, uint32_t end, int mode, css_value* out) {
    tlist l = {0};
    l.all_fixed = true;
    l.cap = end - i + 1;  // every item takes a token at least
    l.items = (css_gitem*) arena_alloc(mem, sizeof(css_gitem) * l.cap);
    if (l.items == NULL) {
        return false;
    }
    for (i = css_skip_ws(ts, i, end); i < end;) {
        if (!tl_comp(mem, ts, i, end, mode, false, &l)) {
            return false;
        }
        uint32_t nx = css_next(ts, i);
        i = css_skip_ws(ts, nx > end ? end : nx, end);
    }
    // With an auto repeat, every other track must be a <fixed-size> too.
    if (!l.tracks || (l.auto_rep && !l.all_fixed)) {
        return false;
    }
    *out = (css_value){0};
    out->type = CV_GRID_TRACKS;
    out->u.p = l.items;
    out->n = l.n;
    return true;
}

// subgrid <line-name-list>?: names blocks and repeat(<integer> | auto-fill,
// <line-names>+), one auto-fill at most.
static bool parse_subgrid(arena* mem, const css_tokens* ts, uint32_t i, uint32_t end, css_value* out) {
    uint32_t cap = end - i + 1;
    css_gitem* items = (css_gitem*) arena_alloc(mem, sizeof(css_gitem) * cap);
    if (items == NULL) {
        return false;
    }
    uint32_t n = 0;
    bool fill = false;
    for (i = css_skip_ws(ts, i, end); i < end;) {
        const css_token* t = &ts->t[i];
        if (t->type == CT_LBRACKET) {
            if (n >= cap || !parse_names(mem, ts, i, &items[n++])) {
                return false;
            }
        } else if (t->type == CT_FUNCTION && css_ieq(t->s, t->len, "repeat")) {
            uint32_t a[2], e[2];
            if (fn_args(ts, i, a, e, 2) != 2 || n >= cap) {
                return false;
            }
            uint32_t head = n++;
            items[head] = (css_gitem){0};
            items[head].kind = CSS_GI_REPEAT;
            uint32_t k = css_skip_ws(ts, a[0], e[0]);
            if (k >= e[0] || !empty_range(ts, k + 1, e[0])) {
                return false;
            }
            const css_token* ct = &ts->t[k];
            if (ct->type == CT_NUMBER && (ct->flags & CTF_INTEGER) && ct->num >= 1) {
                items[head].count = ct->num > CSS_GRID_MAX_LINES ? CSS_GRID_MAX_LINES : (uint32_t) ct->num;
            } else if (css_is_ident(ct, "auto-fill") && !fill) {
                fill = true;
                items[head].rep = CSS_GR_FILL;
            } else {
                return false;
            }
            for (uint32_t b = css_skip_ws(ts, a[1], e[1]); b < e[1];) {
                if (ts->t[b].type != CT_LBRACKET || n >= cap || !parse_names(mem, ts, b, &items[n++])) {
                    return false;
                }
                uint32_t nx = css_next(ts, b);
                b = css_skip_ws(ts, nx > e[1] ? e[1] : nx, e[1]);
            }
            if (n == head + 1) {
                return false;
            }
            items[head].n = n - head - 1;
        } else {
            return false;
        }
        uint32_t nx = css_next(ts, i);
        i = css_skip_ws(ts, nx > end ? end : nx, end);
    }
    *out = (css_value){0};
    out->type = CV_GRID_TRACKS;
    out->unit = 1;
    out->u.p = items;
    out->n = n;
    return true;
}

bool css_parse_grid_tracks(arena* mem, const css_tokens* ts, uint32_t i, uint32_t end, css_value* out) {
    uint32_t c[2];
    uint32_t nc = comps(ts, i, end, c, 1);
    if (nc == 1 && css_is_ident(&ts->t[c[0]], "none")) {
        *out = (css_value){0};
        out->type = CV_KW;
        out->kw = K_NONE;
        return true;
    }
    if (nc >= 1 && css_is_ident(&ts->t[c[0]], "subgrid")) {
        return parse_subgrid(mem, ts, css_next(ts, c[0]), end, out);
    }
    return parse_list(mem, ts, i, end, TL_TEMPLATE, out);
}

bool css_parse_grid_auto_tracks(arena* mem, const css_tokens* ts, uint32_t i, uint32_t end, css_value* out) {
    return parse_list(mem, ts, i, end, TL_AUTO, out);
}

// ---- grid-template-areas ----

static bool name_cp(uint8_t c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-'
           || c >= 0x80;
}

static bool is_ws(uint8_t c) {
    return c == ' ' || c == '\t' || c == '\n';
}

// The cells of one string (NULL cells: n = 0); count only when cells is NULL.
static bool row_cells(const css_token* t, css_gname* cells, uint32_t* count) {
    uint32_t n = 0;
    for (uint32_t k = 0; k < t->len;) {
        uint8_t c = (uint8_t) t->s[k];
        if (is_ws(c)) {
            k++;
            continue;
        }
        uint32_t s = k;
        if (c == '.') {
            while (k < t->len && t->s[k] == '.') {
                k++;
            }
            if (cells) {
                cells[n] = (css_gname){t->s + s, 0};
            }
        } else if (name_cp(c)) {
            while (k < t->len && name_cp((uint8_t) t->s[k])) {
                k++;
            }
            if (cells) {
                cells[n] = (css_gname){t->s + s, k - s};
            }
        } else {
            return false;  // a trash token
        }
        n++;
    }
    *count = n;
    return true;
}

static uint32_t name_hash(const css_gname* g) {
    return css_hash_bytes(g->s, g->n);
}

static bool name_eq(const css_gname* a, const css_gname* b) {
    return a->n == b->n && __builtin_memcmp(a->s, b->s, a->n) == 0;
}

// Builds the areas of rows strings (tokens at str[0..rows)).
static bool build_areas(arena* mem, const css_tokens* ts, const uint32_t* str, uint32_t rows, css_value* out) {
    uint32_t cols = 0;
    if (!row_cells(&ts->t[str[0]], NULL, &cols) || cols == 0) {
        return false;
    }
    uint64_t total = (uint64_t) rows * cols;
    if (total > 0x3FFFFFFF) {
        return false;
    }
    css_gname* cells = (css_gname*) arena_alloc(mem, sizeof(css_gname) * total);
    if (cells == NULL) {
        return false;
    }
    for (uint32_t r = 0; r < rows; r++) {
        uint32_t n;
        if (!row_cells(&ts->t[str[r]], NULL, &n) || n != cols) {
            return false;
        }
        row_cells(&ts->t[str[r]], cells + (uint64_t) r * cols, &n);
    }
    // Areas by name through an open-addressed table of area indexes.
    uint32_t slots = 16;
    while (slots < total * 2) {
        slots *= 2;
    }
    uint32_t* table = (uint32_t*) arena_alloc(mem, sizeof(uint32_t) * slots);
    css_garea* areas = (css_garea*) arena_alloc(mem, sizeof(css_garea) * total);
    uint32_t* seen = (uint32_t*) arena_alloc(mem, sizeof(uint32_t) * total);  // cells per area
    if (table == NULL || areas == NULL || seen == NULL) {
        return false;
    }
    uint32_t na = 0;
    for (uint32_t r = 0; r < rows; r++) {
        for (uint32_t c = 0; c < cols; c++) {
            const css_gname* g = &cells[(uint64_t) r * cols + c];
            if (g->n == 0) {
                continue;
            }
            uint32_t h = name_hash(g) & (slots - 1);
            while (table[h] && !name_eq(&areas[table[h] - 1].name, g)) {
                h = (h + 1) & (slots - 1);
            }
            if (table[h] == 0) {
                areas[na] = (css_garea){*g, r, r + 1, c, c + 1};
                seen[na] = 0;
                table[h] = ++na;
            }
            css_garea* a = &areas[table[h] - 1];
            a->r1 = r + 1 > a->r1 ? r + 1 : a->r1;
            a->c0 = c < a->c0 ? c : a->c0;
            a->c1 = c + 1 > a->c1 ? c + 1 : a->c1;
            seen[table[h] - 1]++;
        }
    }
    // Rectangles: as many cells as the bounding box, and every one of them
    // named so (the count alone could be met by a cell outside it - no, every
    // cell of the name lies inside its own bounding box).
    for (uint32_t k = 0; k < na; k++) {
        const css_garea* a = &areas[k];
        if ((uint64_t) (a->r1 - a->r0) * (a->c1 - a->c0) != seen[k]) {
            return false;
        }
    }
    css_gareas* g = (css_gareas*) arena_alloc(mem, sizeof(css_gareas));
    if (g == NULL) {
        return false;
    }
    *g = (css_gareas){rows, cols, na, cells, areas};
    *out = (css_value){0};
    out->type = CV_GRID_AREAS;
    out->u.p = g;
    return true;
}

bool css_parse_grid_areas(arena* mem, const css_tokens* ts, uint32_t i, uint32_t end, css_value* out) {
    uint32_t n = 0;
    for (uint32_t k = css_skip_ws(ts, i, end); k < end; k = css_skip_ws(ts, css_next(ts, k), end)) {
        n++;
    }
    uint32_t* c = n ? (uint32_t*) arena_alloc(mem, sizeof(uint32_t) * n) : NULL;
    if (n == 0 || c == NULL) {
        return false;
    }
    comps(ts, i, end, c, n);
    if (n == 1 && css_is_ident(&ts->t[c[0]], "none")) {
        *out = (css_value){0};
        out->type = CV_KW;
        out->kw = K_NONE;
        return true;
    }
    for (uint32_t k = 0; k < n; k++) {
        if (ts->t[c[k]].type != CT_STRING) {
            return false;
        }
    }
    return build_areas(mem, ts, c, n, out);
}

// ---- grid-auto-flow, grid lines ----

bool css_parse_grid_flow(const css_tokens* ts, uint32_t i, uint32_t end, css_value* out) {
    uint32_t c[3];
    uint32_t n = comps(ts, i, end, c, 2);
    if (n == 0 || n > 2) {
        return false;
    }
    uint16_t axis = 0;
    bool dense = false;
    for (uint32_t k = 0; k < n; k++) {
        const css_token* t = &ts->t[c[k]];
        if (css_is_ident(t, "dense") && !dense) {
            dense = true;
        } else if ((css_is_ident(t, "row") || css_is_ident(t, "column")) && !axis) {
            axis = css_is_ident(t, "row") ? K_ROW : K_COLUMN;
        } else {
            return false;
        }
    }
    *out = (css_value){0};
    out->type = CV_KW;
    out->kw = axis ? axis : K_ROW;
    out->n = dense;
    return true;
}

static bool line_parts(const css_tokens* ts, const uint32_t* c, uint32_t n, css_value* out) {
    bool span = false;
    double num = 0;
    const css_token* name = NULL;
    for (uint32_t k = 0; k < n; k++) {
        const css_token* t = &ts->t[c[k]];
        if (css_is_ident(t, "span") && !span) {
            span = true;
        } else if (t->type == CT_NUMBER && (t->flags & CTF_INTEGER) && num == 0 && t->num != 0) {
            num = t->num;
        } else if (custom_ident(t) && name == NULL) {
            name = t;
        } else {
            return false;
        }
    }
    if ((num == 0 && name == NULL) || (span && num < 0)) {
        return false;
    }
    // span: "span && [integer || name]" - span may not sit between them.
    if (span && n == 3 && !css_is_ident(&ts->t[c[0]], "span") && !css_is_ident(&ts->t[c[2]], "span")) {
        return false;
    }
    *out = (css_value){0};
    out->type = CV_GRID_LINE;
    out->num = (float) (num > CSS_GRID_MAX_LINES ? CSS_GRID_MAX_LINES : num < -CSS_GRID_MAX_LINES ? -CSS_GRID_MAX_LINES : num);
    out->unit = span;
    if (name) {
        out->u.p = name->s;
        out->n = name->len;
    }
    return true;
}

bool css_parse_grid_line(const css_tokens* ts, uint32_t i, uint32_t end, css_value* out) {
    uint32_t c[4];
    uint32_t n = comps(ts, i, end, c, 3);
    if (n == 0 || n > 3) {
        return false;
    }
    if (n == 1 && css_is_ident(&ts->t[c[0]], "auto")) {
        *out = (css_value){0};
        out->type = CV_KW;
        out->kw = K_AUTO;
        return true;
    }
    return line_parts(ts, c, n, out);
}

static bool lone_ident(const css_value* v) {
    return v->type == CV_GRID_LINE && v->n && v->num == 0 && !v->unit;
}

static css_value auto_line(void) {
    css_value v = {0};
    v.type = CV_KW;
    v.kw = K_AUTO;
    return v;
}

// Up to n '/'-separated grid lines into v[0..n): the ones left out copy a
// lone custom ident of the one they pair with (from), else auto.
static bool line_list(const css_tokens* ts, uint32_t i, uint32_t end, css_value* v, uint32_t n, const int* from) {
    uint32_t at[4];
    uint32_t ns = slashes(ts, i, end, at, n - 1);
    if (ns > n - 1) {
        return false;
    }
    uint32_t s = i;
    for (uint32_t k = 0; k <= ns; k++) {
        uint32_t e = k < ns ? at[k] : end;
        if (!css_parse_grid_line(ts, s, e, &v[k])) {
            return false;
        }
        s = k < ns ? at[k] + 1 : end;
    }
    for (uint32_t k = ns + 1; k < n; k++) {
        v[k] = lone_ident(&v[from[k]]) ? v[from[k]] : auto_line();
    }
    return true;
}

bool css_parse_grid_line_pair(const css_tokens* ts, uint32_t i, uint32_t end, css_value* v) {
    static const int from[2] = {0, 0};
    return line_list(ts, i, end, v, 2, from);
}

bool css_parse_grid_area(const css_tokens* ts, uint32_t i, uint32_t end, css_value* v) {
    // row-start, column-start, row-end, column-end
    static const int from[4] = {0, 0, 0, 1};
    return line_list(ts, i, end, v, 4, from);
}

// ---- grid-template, grid ----

static css_value none_value(void) {
    css_value v = {0};
    v.type = CV_KW;
    v.kw = K_NONE;
    return v;
}

static void auto_track(css_gitem* a) {
    *a = (css_gitem){0};
    a->kind = CSS_GI_TRACK;
    a->t.min.type = a->t.max.type = CV_KW;
    a->t.min.kw = a->t.max.kw = K_AUTO;
}

// [ <line-names>? <string> <track-size>? <line-names>? ]+ - the rows'
// track list into rows (a row without a size is auto; a row's trailing
// names and the next one's leading names are one line), the strings into
// areas.
static bool template_areas(arena* mem, const css_tokens* ts, uint32_t i, uint32_t end, css_value* rows,
                           css_value* areas) {
    uint32_t cap = 2 * (end - i) + 2;
    css_gitem* items = (css_gitem*) arena_alloc(mem, sizeof(css_gitem) * cap);
    uint32_t* str = (uint32_t*) arena_alloc(mem, sizeof(uint32_t) * (end - i + 1));
    if (items == NULL || str == NULL) {
        return false;
    }
    uint32_t n = 0, ns = 0, names_run = 0;  // line names blocks since the last string or track
    bool sized = true;                      // the last string has its track
    for (uint32_t c = css_skip_ws(ts, i, end); c < end;) {
        const css_token* t = &ts->t[c];
        if (t->type == CT_LBRACKET) {
            if (!sized) {
                auto_track(&items[n++]);
                sized = true;
            }
            css_gitem g;
            if (!parse_names(mem, ts, c, &g)) {
                return false;
            }
            if (names_run == 0) {
                items[n++] = g;
            } else if (names_run == 1 && ns > 0) {
                css_gitem* p = &items[n - 1];
                css_gname* m = (css_gname*) arena_alloc(mem, sizeof(css_gname) * (p->n + g.n + 1));
                if (m == NULL) {
                    return false;
                }
                for (uint32_t k = 0; k < p->n; k++) {
                    m[k] = p->names[k];
                }
                for (uint32_t k = 0; k < g.n; k++) {
                    m[p->n + k] = g.names[k];
                }
                p->names = m;
                p->n += g.n;
            } else {
                return false;
            }
            names_run++;
        } else if (t->type == CT_STRING) {
            if (!sized) {
                auto_track(&items[n++]);
            }
            str[ns++] = c;
            sized = false;
            names_run = 0;
        } else {
            if (sized) {
                return false;  // a size without its string
            }
            css_gitem* a = &items[n++];
            *a = (css_gitem){0};
            a->kind = CSS_GI_TRACK;
            if (!parse_track(mem, ts, c, end, &a->t)) {
                return false;
            }
            sized = true;
            names_run = 0;
        }
        uint32_t nx = css_next(ts, c);
        c = css_skip_ws(ts, nx > end ? end : nx, end);
    }
    if (!sized) {
        auto_track(&items[n++]);
    }
    if (ns == 0) {
        return false;
    }
    *rows = (css_value){0};
    rows->type = CV_GRID_TRACKS;
    rows->u.p = items;
    rows->n = n;
    return build_areas(mem, ts, str, ns, areas);
}

static bool has_string(const css_tokens* ts, uint32_t i, uint32_t end) {
    for (i = css_skip_ws(ts, i, end); i < end; i = css_skip_ws(ts, css_next(ts, i), end)) {
        if (ts->t[i].type == CT_STRING) {
            return true;
        }
    }
    return false;
}

bool css_parse_grid_template(arena* mem, const css_tokens* ts, uint32_t i, uint32_t end, css_value* v) {
    uint32_t c[2];
    if (comps(ts, i, end, c, 1) == 1 && css_is_ident(&ts->t[c[0]], "none")) {
        v[0] = v[1] = v[2] = none_value();
        return true;
    }
    uint32_t at[2];
    uint32_t ns = slashes(ts, i, end, at, 1);
    if (ns > 1) {
        return false;
    }
    if (has_string(ts, i, ns ? at[0] : end)) {
        if (!template_areas(mem, ts, i, ns ? at[0] : end, &v[0], &v[2])) {
            return false;
        }
        if (ns == 0) {
            v[1] = none_value();
            return true;
        }
        return parse_list(mem, ts, at[0] + 1, end, TL_EXPLICIT, &v[1]);
    }
    if (ns != 1 || !css_parse_grid_tracks(mem, ts, i, at[0], &v[0]) || !css_parse_grid_tracks(mem, ts, at[0] + 1, end, &v[1])) {
        return false;
    }
    v[2] = none_value();
    return true;
}

static css_value auto_tracks(arena* mem) {
    css_value v = {0};
    css_gitem* it = (css_gitem*) arena_alloc(mem, sizeof(css_gitem));
    if (it == NULL) {
        return v;
    }
    it->kind = CSS_GI_TRACK;
    it->t.min.type = it->t.max.type = CV_KW;
    it->t.min.kw = it->t.max.kw = K_AUTO;
    v.type = CV_GRID_TRACKS;
    v.u.p = it;
    v.n = 1;
    return v;
}

// [ auto-flow && dense? ] <auto-track-list>? in [i, end): flow, then the
// tracks (auto when left out). False when there is no auto-flow.
static bool auto_flow_part(arena* mem, const css_tokens* ts, uint32_t i, uint32_t end, bool* dense, css_value* tracks) {
    bool flow = false;
    *dense = false;
    uint32_t c = css_skip_ws(ts, i, end);
    for (int k = 0; k < 2 && c < end; k++) {
        if (css_is_ident(&ts->t[c], "auto-flow") && !flow) {
            flow = true;
        } else if (css_is_ident(&ts->t[c], "dense") && !*dense) {
            *dense = true;
        } else {
            break;
        }
        c = css_skip_ws(ts, css_next(ts, c), end);
    }
    if (!flow) {
        return false;
    }
    if (c >= end) {
        *tracks = auto_tracks(mem);
        return tracks->type == CV_GRID_TRACKS;
    }
    return parse_list(mem, ts, c, end, TL_AUTO, tracks);
}

bool css_parse_grid(arena* mem, const css_tokens* ts, uint32_t i, uint32_t end, css_value* v) {
    // rows, columns, areas, auto-rows, auto-columns, auto-flow
    v[3] = v[4] = auto_tracks(mem);
    if (v[3].type != CV_GRID_TRACKS) {
        return false;
    }
    v[5] = (css_value){0};
    v[5].type = CV_KW;
    v[5].kw = K_ROW;
    if (css_parse_grid_template(mem, ts, i, end, v)) {
        return true;
    }
    uint32_t at[2];
    if (slashes(ts, i, end, at, 1) != 1) {
        return false;
    }
    bool dense;
    v[2] = none_value();
    if (auto_flow_part(mem, ts, i, at[0], &dense, &v[3])) {
        v[0] = none_value();
        v[5].n = dense;
        return css_parse_grid_tracks(mem, ts, at[0] + 1, end, &v[1]);
    }
    if (auto_flow_part(mem, ts, at[0] + 1, end, &dense, &v[4])) {
        v[1] = none_value();
        v[5].kw = K_COLUMN;
        v[5].n = dense;
        return css_parse_grid_tracks(mem, ts, i, at[0], &v[0]);
    }
    return false;
}

// ---- computed values ----

static bool compute_breadth(arena* mem, css_value* v, const css_len_ctx* ctx) {
    if (!is_len(v) || (v->type == CV_LEN && v->unit == U_PX)) {
        return true;
    }
    css_value o;
    if (!css_compute_length(mem, v, ctx, &o)) {
        return false;
    }
    if (o.type == CV_LEN && o.num < 0 && o.pct == 0) {
        o.num = 0;  // a math function out of range clamps
    }
    *v = o;
    return true;
}

bool css_compute_grid_tracks(arena* mem, const css_value* in, const css_len_ctx* ctx, css_value* out) {
    *out = *in;
    if (in->type != CV_GRID_TRACKS) {
        return true;
    }
    const css_gitem* src = (const css_gitem*) in->u.p;
    bool same = true;
    for (uint32_t k = 0; k < in->n && same; k++) {
        if (src[k].kind == CSS_GI_TRACK) {
            const css_value* b[2] = {&src[k].t.min, &src[k].t.max};
            for (int j = 0; j < 2; j++) {
                same = same && (!is_len(b[j]) || (b[j]->type == CV_LEN && b[j]->unit == U_PX));
            }
        }
    }
    if (same) {
        return true;  // nothing to compute: keep the pointer (styles stay shareable)
    }
    css_gitem* dst = (css_gitem*) arena_alloc(mem, sizeof(css_gitem) * in->n);
    if (dst == NULL) {
        return false;
    }
    for (uint32_t k = 0; k < in->n; k++) {
        dst[k] = src[k];
        if (dst[k].kind == CSS_GI_TRACK
            && (!compute_breadth(mem, &dst[k].t.min, ctx) || !compute_breadth(mem, &dst[k].t.max, ctx))) {
            return false;
        }
    }
    out->u.p = dst;
    return true;
}

// ---- serialization ----

static void put_len(hbuf* out, const css_value* v) {
    if (v->type == CV_CALC) {
        put_s(out, "calc(?)");
        return;
    }
    if (v->pct != 0 && v->num != 0) {
        put_s(out, "calc(");
        css_fmt_number(out, v->pct);
        put_s(out, v->num < 0 ? "% - " : "% + ");
        css_fmt_number(out, v->num < 0 ? -v->num : v->num);
        put_s(out, "px)");
    } else if (v->pct != 0) {
        css_fmt_number(out, v->pct);
        hbuf_putc(out, '%');
    } else {
        css_fmt_number(out, v->num);
        put_s(out, "px");
    }
}

static void put_breadth(hbuf* out, const css_value* v) {
    if (v->type == CV_KW) {
        put_s(out, g_css_keywords[v->kw]);
    } else if (v->type == CV_NUM) {
        css_fmt_number(out, v->num);
        put_s(out, "fr");
    } else {
        put_len(out, v);
    }
}

static void put_track(hbuf* out, const css_gtrack* t) {
    if (t->form == CSS_GT_MINMAX) {
        put_s(out, "minmax(");
        put_breadth(out, &t->min);
        put_s(out, ", ");
        put_breadth(out, &t->max);
        hbuf_putc(out, ')');
    } else if (t->form == CSS_GT_FIT) {
        put_s(out, "fit-content(");
        put_len(out, &t->max);
        hbuf_putc(out, ')');
    } else {
        put_breadth(out, &t->max);
    }
}

static void put_names(hbuf* out, const css_gitem* it) {
    hbuf_putc(out, '[');
    for (uint32_t k = 0; k < it->n; k++) {
        if (k) {
            hbuf_putc(out, ' ');
        }
        hbuf_push(out, it->names[k].s, it->names[k].n);
    }
    hbuf_putc(out, ']');
}

static void put_items(hbuf* out, const css_gitem* it, uint32_t n, bool subgrid) {
    bool first = true;
    for (uint32_t k = 0; k < n; k++) {
        if (it[k].kind == CSS_GI_NAMES && it[k].n == 0 && !subgrid) {
            continue;  // [] serializes to nothing (a subgrid's line-name list keeps it)
        }
        if (!first) {
            hbuf_putc(out, ' ');
        }
        first = false;
        if (it[k].kind == CSS_GI_NAMES) {
            put_names(out, &it[k]);
        } else if (it[k].kind == CSS_GI_TRACK) {
            put_track(out, &it[k].t);
        } else {
            put_s(out, "repeat(");
            if (it[k].rep == CSS_GR_COUNT) {
                css_fmt_number(out, it[k].count);
            } else {
                put_s(out, it[k].rep == CSS_GR_FILL ? "auto-fill" : "auto-fit");
            }
            put_s(out, ", ");
            put_items(out, &it[k + 1], it[k].n, subgrid);
            hbuf_putc(out, ')');
            k += it[k].n;
        }
    }
}

void css_put_grid_tracks(hbuf* out, const css_value* v) {
    if (v->type != CV_GRID_TRACKS) {
        put_s(out, "none");
        return;
    }
    if (v->unit) {
        put_s(out, v->n ? "subgrid " : "subgrid");
    }
    put_items(out, (const css_gitem*) v->u.p, v->n, v->unit != 0);
}

void css_put_grid_areas(hbuf* out, const css_value* v) {
    if (v->type != CV_GRID_AREAS) {
        put_s(out, "none");
        return;
    }
    const css_gareas* g = (const css_gareas*) v->u.p;
    for (uint32_t r = 0; r < g->rows; r++) {
        put_s(out, r ? " \"" : "\"");
        for (uint32_t c = 0; c < g->cols; c++) {
            const css_gname* n = &g->cells[(uint64_t) r * g->cols + c];
            if (c) {
                hbuf_putc(out, ' ');
            }
            if (n->n) {
                hbuf_push(out, n->s, n->n);
            } else {
                hbuf_putc(out, '.');
            }
        }
        hbuf_putc(out, '"');
    }
}

void css_put_grid_flow(hbuf* out, const css_value* v) {
    if (v->kw == K_COLUMN) {
        put_s(out, v->n ? "column dense" : "column");
    } else {
        put_s(out, v->n ? "dense" : "row");
    }
}

void css_put_grid_line(hbuf* out, const css_value* v) {
    if (v->type != CV_GRID_LINE) {
        put_s(out, "auto");
        return;
    }
    bool sp = false;
    if (v->unit) {
        put_s(out, "span");
        sp = true;
    }
    if (v->num != 0) {
        if (sp) {
            hbuf_putc(out, ' ');
        }
        css_fmt_number(out, v->num);
        sp = true;
    }
    if (v->n) {
        if (sp) {
            hbuf_putc(out, ' ');
        }
        hbuf_push(out, v->u.p, v->n);
    }
}
