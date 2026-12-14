// The box tree: one box per rendered element and text node (CSS 2 9.2),
// plus the anonymous boxes the formatting model needs - block boxes
// around inline runs that sit next to blocks, and the missing parts of
// tables (CSS 2 17.2.1).

#include "lbox.h"

void* lctx_alloc(lctx* l, uint64_t size) {
    void* p = arena_alloc(&l->t->mem, size);
    if (p == NULL) {
        l->oom = true;
    }
    return p;
}

// The images of an element box's background layers.
static void bg_images(lctx* l, lbox* b) {
    const css_value* v = &b->st->v[P_BACKGROUND_IMAGE];
    if (l->t->image == NULL || v->type != CV_LIST) {
        return;
    }
    const css_value* it = (const css_value*) v->u.p;
    bool any = false;
    for (uint32_t k = 0; k < v->n; k++) {
        any = any || (it[k].type == CV_URL && it[k].n > 0);
    }
    if (!any) {
        return;
    }
    const layout_image** a = (const layout_image**) lctx_alloc(l, sizeof(*a) * v->n);
    if (a == NULL) {
        return;
    }
    for (uint32_t k = 0; k < v->n; k++) {
        a[k] = it[k].type == CV_URL && it[k].n > 0
                   ? l->t->image(l->t->image_ctx, NULL, (const char*) it[k].u.p, it[k].n)
                   : NULL;
        if (a[k] && (a[k]->w == 0 || a[k]->h == 0 || a[k]->px == NULL)) {
            a[k] = NULL;
        }
    }
    b->bg = a;
    b->nbg = v->n;
}

lbox* lbox_new(lctx* l, uint8_t kind, dom_node* node, const css_style* st) {
    lbox* b = (lbox*) lctx_alloc(l, sizeof(lbox));
    if (b == NULL) {
        return NULL;
    }
    b->kind = kind;
    b->node = node;
    b->st = st;
    b->base_first = LU_NONE;
    b->base_last = LU_NONE;
    b->span = 1;
    b->rspan = 1;
    l->t->boxes++;
    if (node != NULL && st != NULL) {
        bg_images(l, b);
    }
    return b;
}

static void append(lbox* parent, lbox* b) {
    b->parent = parent;
    b->next = NULL;
    if (parent->last) {
        parent->last->next = b;
    } else {
        parent->first = b;
    }
    parent->last = b;
}

bool lis_auto(const css_value* v) {
    return v->type == CV_KW || v->type == CV_NONE;
}

lu llen(const css_value* v, const css_style* st, lu basis, bool* is_auto) {
    if (is_auto) {
        *is_auto = false;
    }
    if (v->type == CV_LEN) {
        lu r = lu_from_px(v->num);
        if (v->pct != 0 && basis > 0) {
            r += lu_from_px((float) basis / 64.0f * v->pct / 100.0f);
        }
        return r;
    }
    if (v->type == CV_CALC) {
        float fs = st->v[P_FONT_SIZE].num;
        css_len_ctx ctx = {fs, fs, fs * 1.2f, fs * 1.2f, 0, 0};
        int kind = 0;
        double d = css_calc_eval((const css_calc*) v->u.p, &ctx, basis > 0 ? (double) basis / 64.0 : 0.0, &kind);
        return lu_from_px((float) d);
    }
    if (is_auto) {
        *is_auto = true;
    }
    return 0;
}

void ledges(lbox* b, lu cb_w, bool* auto_ml, bool* auto_mr) {
    bool aml = false, amr = false;
    for (int s = 0; s < 4; s++) {
        b->m[s] = 0;
        b->b[s] = 0;
        b->p[s] = 0;
    }
    if (!(b->flags & LBF_ANON)) {
        const css_style* st = b->st;
        for (int s = 0; s < 4; s++) {
            uint16_t style = st->v[P_BORDER_TOP_STYLE + s].kw;
            if (style != K_NONE && style != K_HIDDEN) {
                b->b[s] = lu_from_px(st->v[P_BORDER_TOP_WIDTH + s].num);
            }
            lu pad = llen(&st->v[P_PADDING_TOP + s], st, cb_w, NULL);
            b->p[s] = pad > 0 ? pad : 0;
        }
        bool no_margins = b->kind == LB_TROW || b->kind == LB_TGROUP || b->kind == LB_TCELL;
        if (!no_margins) {
            for (int s = 0; s < 4; s++) {
                bool a = false;
                b->m[s] = llen(&st->v[P_MARGIN_TOP + s], st, cb_w, &a);
                if (s == 3) {
                    aml = a;
                } else if (s == 1) {
                    amr = a;
                }
            }
        }
    }
    if (auto_ml) {
        *auto_ml = aml;
    }
    if (auto_mr) {
        *auto_mr = amr;
    }
}

// ---- building ----

// With only 400 and 700 to choose from, CSS Fonts 4's matching gives
// bold above 500; italic and oblique both take the oblique face.
static uint8_t style_bits(const css_style* st) {
    uint8_t bits = st->v[P_FONT_WEIGHT].num > 500 ? LF_BOLD : 0;
    uint16_t style = st->v[P_FONT_STYLE].kw;
    return (uint8_t) (bits | (style == K_ITALIC || style == K_OBLIQUE ? LF_OBLIQUE : 0));
}

static uint8_t family_of(const css_style* st) {
    const css_value* fam = &st->v[P_FONT_FAMILY];
    if (fam->type != CV_LIST || fam->n == 0) {
        return LF_SANS;
    }
    const css_value* v = (const css_value*) fam->u.p;
    if (v->type == CV_KW) {
        return v->kw == K_MONOSPACE || v->kw == K_UI_MONOSPACE ? LF_MONO : LF_SANS;
    }
    if (v->type == CV_STR) {
        const char* s = (const char*) v->u.p;
        static const char words[3][8] = {"mono", "courier", "consola"};
        for (int w = 0; w < 3; w++) {
            for (uint32_t i = 0; i < v->n; i++) {
                uint32_t k = 0;
                while (words[w][k] && i + k < v->n) {
                    char c = s[i + k];
                    if (c >= 'A' && c <= 'Z') {
                        c = (char) (c + 32);
                    }
                    if (c != words[w][k]) {
                        break;
                    }
                    k++;
                }
                if (words[w][k] == 0) {
                    return LF_MONO;
                }
            }
        }
    }
    return LF_SANS;
}

static uint8_t face_of(const css_style* st) {
    return (uint8_t) (family_of(st) | style_bits(st));
}

static bool name_is(const dom_node* n, const char* s) {
    uint32_t i = 0;
    while (s[i] && i < n->name_len && n->name[i] == s[i]) {
        i++;
    }
    return s[i] == 0 && i == n->name_len;
}

static bool replaced(const dom_node* n) {
    if (n->ns == DOM_NS_SVG) {
        return n->tag == TAG_SVG;
    }
    if (n->ns != DOM_NS_HTML) {
        return false;
    }
    return n->tag == TAG_IMG || n->tag == TAG_IFRAME || n->tag == TAG_EMBED || n->tag == TAG_INPUT
           || n->tag == TAG_TEXTAREA || n->tag == TAG_SELECT || name_is(n, "canvas") || name_is(n, "video");
}

static bool whitespace_only(const dom_node* t) {
    for (uint32_t i = 0; i < t->data_len; i++) {
        char c = t->data[i];
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r' && c != '\f') {
            return false;
        }
    }
    return true;
}

static int32_t attr_int(const dom_node* n, const char* name, int32_t def) {
    const dom_attr* a = dom_get_attr(n, name);
    if (a == NULL) {
        return def;
    }
    uint32_t i = 0;
    while (i < a->value_len && (a->value[i] == ' ' || a->value[i] == '\t' || a->value[i] == '\n')) {
        i++;
    }
    bool neg = false;
    if (i < a->value_len && (a->value[i] == '-' || a->value[i] == '+')) {
        neg = a->value[i] == '-';
        i++;
    }
    if (i >= a->value_len || a->value[i] < '0' || a->value[i] > '9') {
        return def;
    }
    int64_t v = 0;
    while (i < a->value_len && a->value[i] >= '0' && a->value[i] <= '9' && v < 2000000000) {
        v = v * 10 + (a->value[i] - '0');
        i++;
    }
    return (int32_t) (neg ? -v : v);
}

static bool is_table_kind(uint8_t k) {
    return k == LB_TGROUP || k == LB_TROW || k == LB_TCELL || k == LB_TCAPTION;
}

static bool is_table_part(const lbox* b) {
    return b->kind == LB_TGROUP || b->kind == LB_TROW || b->kind == LB_TCELL;
}

static bool ws_text(const lbox* b) {
    return b->kind == LB_TEXT && b->node != NULL && whitespace_only(b->node);
}

// Moves every run of children for which `in_run` holds into a new
// anonymous box of `kind` (flags) in their place. drop_ws: whitespace-only
// text between runs is dropped (tables).
static void wrap_runs(lctx* l, lbox* parent, bool (*in_run)(const lbox*), uint8_t kind, uint32_t flags,
                      bool drop_ws, void (*fix)(lctx*, lbox*)) {
    lbox* c = parent->first;
    parent->first = NULL;
    parent->last = NULL;
    lbox* run = NULL;
    while (c) {
        lbox* next = c->next;
        if (drop_ws && ws_text(c)) {
            if (c->node) {
                c->node->box = NULL;
            }
        } else if (in_run(c)) {
            if (run == NULL) {
                run = lbox_new(l, kind, NULL, parent->st);
                if (run == NULL) {
                    return;
                }
                run->flags = flags;
                run->face = parent->face;
                append(parent, run);
            }
            append(run, c);
        } else {
            if (run && fix) {
                fix(l, run);
            }
            run = NULL;
            append(parent, c);
        }
        c = next;
    }
    if (run && fix) {
        fix(l, run);
    }
}

static bool not_cell(const lbox* b) {
    return b->kind != LB_TCELL;
}
static bool not_row(const lbox* b) {
    return b->kind != LB_TROW;
}
static bool not_group_or_caption(const lbox* b) {
    return b->kind != LB_TGROUP && b->kind != LB_TCAPTION;
}

static void fix_container(lctx* l, lbox* b);

static void fix_row(lctx* l, lbox* row) {
    wrap_runs(l, row, not_cell, LB_TCELL, LBF_ANON | LBF_BFC, true, fix_container);
}

static void fix_group(lctx* l, lbox* g) {
    wrap_runs(l, g, not_row, LB_TROW, LBF_ANON, true, fix_row);
}

static void fix_table(lctx* l, lbox* t) {
    wrap_runs(l, t, not_group_or_caption, LB_TGROUP, LBF_ANON, true, fix_group);
}

static bool table_part_run(const lbox* b) {
    return is_table_part(b);
}

static bool inline_run(const lbox* b) {
    return !lblock_level(b);
}

// A block container's children: stray table parts get an anonymous table,
// inline runs next to blocks an anonymous block; all-inline children make
// it an inline formatting context. A flex container's inline runs are
// always wrapped: each is an anonymous flex item.
static void fix_container(lctx* l, lbox* b) {
    bool parts = false;
    bool flex = (b->flags & (LBF_FLEX | LBF_GRID)) != 0;
    bool blocks = flex;
    for (lbox* c = b->first; c; c = c->next) {
        parts |= is_table_part(c);
    }
    if (parts) {
        wrap_runs(l, b, table_part_run, LB_TABLE, LBF_ANON, false, fix_table);
    }
    for (lbox* c = b->first; c; c = c->next) {
        blocks |= lblock_level(c);
    }
    if (!blocks) {
        if (b->first) {
            b->flags |= LBF_INLINE_CHILDREN;
            lcollapse_white_space(l, b);
        }
        return;
    }
    wrap_runs(l, b, inline_run, LB_BLOCK, LBF_ANON | LBF_INLINE_CHILDREN | (flex ? LBF_BFC : 0), false, NULL);
    // Inline runs that are only collapsible white space make no boxes; out-
    // of-flow boxes in such a run stay children of b themselves (Blink
    // wraps a run only when it holds something inline).
    lbox* prev = NULL;
    for (lbox* c = b->first; c;) {
        lbox* next = c->next;
        if ((c->flags & LBF_ANON) && (c->flags & LBF_INLINE_CHILDREN)) {
            lcollapse_white_space(l, c);
            bool empty = true;
            for (lbox* k = c->first; k && empty; k = k->next) {
                empty = (k->kind == LB_TEXT && k->len == 0) || lout(k);
            }
            if (empty) {
                // Splice the out-of-flow children in c's place.
                lbox* at = prev;
                for (lbox* k = c->first; k;) {
                    lbox* kn = k->next;
                    if (lout(k)) {
                        k->parent = b;
                        if (at) {
                            at->next = k;
                        } else {
                            b->first = k;
                        }
                        at = k;
                    } else if (k->node) {
                        k->node->box = NULL;
                    }
                    k = kn;
                }
                if (at) {
                    at->next = next;
                } else {
                    b->first = next;
                }
                if (b->last == c) {
                    b->last = at;
                }
                prev = at;
                c = next;
                continue;
            }
        }
        prev = c;
        c = next;
    }
}

static void build_children(lctx* l, lbox* parent, dom_node* el, uint32_t depth);

static void build_node(lctx* l, lbox* parent, dom_node* n, uint32_t depth) {
    if (n->type == DOM_TEXT) {
        lbox* t = lbox_new(l, LB_TEXT, n, parent->st);
        if (t == NULL) {
            return;
        }
        t->face = parent->face;
        t->text = n->data;
        t->len = n->data_len;
        n->box = t;
        append(parent, t);
        return;
    }
    if (n->type != DOM_ELEMENT || n->style == NULL || depth >= LAYOUT_MAX_DEPTH) {
        return;
    }
    const css_style* st = (const css_style*) n->style;
    uint16_t d = st->v[P_DISPLAY].kw;
    if (d == K_NONE) {
        return;
    }
    if (d == K_CONTENTS) {
        build_children(l, parent, n, depth + 1);
        return;
    }
    uint8_t kind;
    uint32_t flags = 0;
    switch (d) {
    case K_INLINE:
    case K_RUBY:
    case K_RUBY_TEXT:
    case K_MATH:
        kind = LB_INLINE;
        break;
    case K_INLINE_BLOCK:
        kind = LB_BLOCK;
        flags = LBF_INLINE_LEVEL | LBF_BFC;
        break;
    case K_INLINE_GRID:
        kind = LB_BLOCK;
        flags = LBF_INLINE_LEVEL | LBF_BFC | LBF_GRID;
        break;
    case K_INLINE_GRID_LANES:
        kind = LB_BLOCK;
        flags = LBF_INLINE_LEVEL | LBF_BFC | LBF_GRID | LBF_LANES;
        break;
    case K_INLINE_FLEX:
        kind = LB_BLOCK;
        flags = LBF_INLINE_LEVEL | LBF_BFC | LBF_FLEX;
        break;
    case K_TABLE:
        kind = LB_TABLE;
        flags = LBF_BFC;
        break;
    case K_INLINE_TABLE:
        kind = LB_TABLE;
        flags = LBF_INLINE_LEVEL | LBF_BFC;
        break;
    case K_TABLE_ROW_GROUP:
    case K_TABLE_HEADER_GROUP:
    case K_TABLE_FOOTER_GROUP:
        kind = LB_TGROUP;
        break;
    case K_TABLE_ROW:
        kind = LB_TROW;
        break;
    case K_TABLE_CELL:
        kind = LB_TCELL;
        flags = LBF_BFC;
        break;
    case K_TABLE_CAPTION:
        kind = LB_TCAPTION;
        flags = LBF_BFC;
        break;
    case K_TABLE_COLUMN:
    case K_TABLE_COLUMN_GROUP:
        return;
    case K_LIST_ITEM:
        kind = LB_BLOCK;
        flags = LBF_LIST_ITEM;
        break;
    case K_FLOW_ROOT:
        kind = LB_BLOCK;
        flags = LBF_BFC;
        break;
    case K_GRID:
        kind = LB_BLOCK;
        flags = LBF_BFC | LBF_GRID;
        break;
    case K_GRID_LANES:
        kind = LB_BLOCK;
        flags = LBF_BFC | LBF_GRID | LBF_LANES;
        break;
    case K_FLEX:
        kind = LB_BLOCK;
        flags = LBF_BFC | LBF_FLEX;
        break;
    default:
        kind = LB_BLOCK;
        break;
    }
    if (n->ns == DOM_NS_HTML && n->tag == TAG_BR
        && (kind == LB_INLINE || (kind == LB_BLOCK && st->item && st->orig_inline))) {
        // A <br> stays a line break in a flex or grid container too (Blink's
        // LayoutBR): part of the anonymous item around its inline run.
        kind = LB_BR;
        flags = 0;
    } else if (replaced(n)) {
        kind = LB_REPLACED;
        flags = (d == K_INLINE || d == K_INLINE_BLOCK || d == K_INLINE_FLEX || d == K_INLINE_GRID
                 || d == K_INLINE_GRID_LANES || d == K_INLINE_TABLE)
                    ? LBF_INLINE_LEVEL
                    : 0;
    }
    if (kind == LB_TCAPTION && (parent->kind != LB_TABLE || (parent->flags & LBF_ANON))) {
        kind = LB_BLOCK;
    }
    if (kind == LB_BLOCK && st->item) {
        flags |= LBF_BFC;  // a flex item: a formatting context of its own
    }
    if (kind == LB_BLOCK || kind == LB_TCELL || kind == LB_TCAPTION) {
        if (st->v[P_OVERFLOW_X].kw != K_VISIBLE || st->v[P_OVERFLOW_Y].kw != K_VISIBLE) {
            flags |= LBF_BFC | LBF_CLIP;
        }
    }
    // Positioning (table parts ignore it, as Blink does for rows and cells
    // here: only boxes that can hold it).
    uint16_t pos = st->v[P_POSITION].kw;
    int32_t z = 0;
    if (pos != K_STATIC && !is_table_kind(kind)) {
        flags |= LBF_POSITIONED;
        if (pos == K_ABSOLUTE || pos == K_FIXED) {
            flags |= LBF_OOF | LBF_BFC;
        }
        const css_value* zi = &st->v[P_Z_INDEX];
        if (zi->type != CV_KW) {
            flags |= LBF_STACK;
            z = zi->num > 2.0e9f ? 2000000000 : zi->num < -2.0e9f ? -2000000000 : (int32_t) zi->num;
        }
    } else if (st->item && st->v[P_Z_INDEX].type != CV_KW) {
        // A flex item's z-index applies without position (Flexbox 4.3).
        const css_value* zi = &st->v[P_Z_INDEX];
        flags |= LBF_ZITEM | LBF_STACK;
        z = zi->num > 2.0e9f ? 2000000000 : zi->num < -2.0e9f ? -2000000000 : (int32_t) zi->num;
    }
    // A float (not when absolutely positioned - the cascade dropped it -
    // nor as a flex or grid item).
    if (!(flags & LBF_OOF) && st->v[P_FLOAT].kw != K_NONE && !st->item && !is_table_kind(kind)) {
        flags |= LBF_FLOAT | LBF_BFC;
        flags &= ~(uint32_t) LBF_INLINE_LEVEL;
    }
    // Opacity below 1: a stacking context painted as one group, as if
    // positioned with z-index 0 (CSS Color 4) - table rows, sections and
    // cells too.
    if (kind != LB_BR && st->v[P_OPACITY].num < 1.0f) {
        flags |= LBF_OPACITY | LBF_STACK;
    }
    // A transform (not on inline boxes) or a filter: a stacking context and
    // the containing block of absolute and fixed descendants (CSS
    // Transforms 1, Filter Effects 1).
    if (kind != LB_BR && kind != LB_INLINE && st->v[P_TRANSFORM].type == CV_TRANSFORM) {
        flags |= LBF_TRANSFORM | LBF_STACK;
    }
    if (kind != LB_BR && st->v[P_FILTER].type == CV_FILTER) {
        flags |= LBF_FILTER | LBF_STACK;
    }
    lbox* b = lbox_new(l, kind, n, st);
    if (b == NULL) {
        return;
    }
    b->flags = flags;
    b->z = z;
    b->face = face_of(st);
    if (kind == LB_TCELL) {
        int32_t span = attr_int(n, "colspan", 1);
        int32_t rspan = attr_int(n, "rowspan", 1);
        b->span = span < 1 ? 1 : span > 1000 ? 1000 : (uint32_t) span;
        b->rspan = rspan < 0 ? 1 : rspan > 65534 ? 65534 : (uint32_t) rspan;  // 0: to the end of the group
    }
    if (kind == LB_REPLACED && n->ns == DOM_NS_HTML && n->tag == TAG_IMG && l->t->image) {
        b->img = l->t->image(l->t->image_ctx, n, NULL, 0);
        if (b->img && (b->img->w == 0 || b->img->h == 0 || b->img->px == NULL)) {
            b->img = NULL;
        }
    }
    n->box = b;
    append(parent, b);
    if (flags & LBF_OOF) {
        // Its containing block, if a grid, keeps its grid for it.
        uint32_t holds = st->v[P_POSITION].kw == K_FIXED ? LBF_EFFECTS : LBF_POSITIONED | LBF_EFFECTS;
        lbox* a = parent;
        while (a && !(a->flags & holds)) {
            a = a->parent;
        }
        if (a && (a->flags & LBF_GRID)) {
            a->flags |= LBF_GRID_CB;
        }
    }
    if ((flags & LBF_LIST_ITEM) && st->v[P_LIST_STYLE_POSITION].kw == K_INSIDE
        && !(st->v[P_LIST_STYLE_TYPE].type == CV_KW && st->v[P_LIST_STYLE_TYPE].kw == K_NONE)) {
        lbox* m = lbox_new(l, LB_MARKER, NULL, st);
        if (m) {
            m->flags = LBF_ANON | LBF_INLINE_LEVEL;
            m->face = b->face;
            append(b, m);
        }
    }
    if (kind != LB_REPLACED && kind != LB_BR) {
        build_children(l, b, n, depth + 1);
    }
}

static void build_children(lctx* l, lbox* parent, dom_node* el, uint32_t depth) {
    // List item numbers (HTML's ol/li: start, reversed, value).
    int32_t ordinal = 1;
    int32_t step = 1;
    if (el->type == DOM_ELEMENT && el->ns == DOM_NS_HTML && el->tag == TAG_OL) {
        if (dom_get_attr(el, "reversed") != NULL) {
            step = -1;
            int32_t items = 0;
            for (dom_node* c = el->first; c; c = c->next) {
                const css_style* cs = (const css_style*) c->style;
                items += c->type == DOM_ELEMENT && cs && cs->v[P_DISPLAY].kw == K_LIST_ITEM;
            }
            ordinal = items;
        }
        ordinal = attr_int(el, "start", ordinal);
    }
    lbox* before = parent->last;
    for (dom_node* c = el->first; c; c = c->next) {
        build_node(l, parent, c, depth);
        if (l->oom) {
            return;
        }
        lbox* b = parent->last;
        if (b && b != before && b->node == c && (b->flags & LBF_LIST_ITEM)) {
            ordinal = c->ns == DOM_NS_HTML && c->tag == TAG_LI ? attr_int(c, "value", ordinal) : ordinal;
            b->ordinal = ordinal;
            ordinal += step;
        }
        before = parent->last;
    }
    if (parent->node != el) {
        return;  // display: contents - the parent box is fixed up by its own element
    }
    // An inline box holding a block-level box becomes a block itself
    // (a simplification of CSS 2's block-in-inline split).
    if (parent->kind == LB_INLINE) {
        for (lbox* c = parent->first; c; c = c->next) {
            if (lblock_level(c)) {
                parent->kind = LB_BLOCK;
                break;
            }
        }
    }
    switch (parent->kind) {
    case LB_BLOCK:
    case LB_TCELL:
    case LB_TCAPTION:
        fix_container(l, parent);
        break;
    case LB_TABLE:
        fix_table(l, parent);
        break;
    case LB_TGROUP:
        fix_group(l, parent);
        break;
    case LB_TROW:
        fix_row(l, parent);
        break;
    case LB_INLINE: {
        bool parts = false;
        for (lbox* c = parent->first; c; c = c->next) {
            parts |= is_table_part(c);
        }
        if (parts) {
            wrap_runs(l, parent, table_part_run, LB_TABLE, LBF_ANON | LBF_INLINE_LEVEL, false, fix_table);
        }
        break;
    }
    default:
        break;
    }
}

bool lbuild(lctx* l, dom_document* doc) {
    // The initial containing block: an anonymous block the viewport's size.
    dom_node* html = NULL;
    for (dom_node* c = doc->root->first; c; c = c->next) {
        if (c->type == DOM_ELEMENT) {
            html = c;
            break;
        }
    }
    const css_style* st = html ? (const css_style*) html->style : NULL;
    if (st == NULL) {
        l->t->root = NULL;
        return true;
    }
    lbox* icb = lbox_new(l, LB_BLOCK, NULL, st);
    if (icb == NULL) {
        return false;
    }
    icb->flags = LBF_ANON | LBF_BFC;
    l->t->root = icb;
    build_node(l, icb, html, 0);
    if (icb->first) {
        icb->first->flags |= LBF_ROOT | LBF_BFC | LBF_STACK;
        icb->first->flags &= (uint32_t) ~LBF_FLOAT;  // the root doesn't float
        if (!lblock_level(icb->first)) {
            icb->first->flags &= (uint32_t) ~LBF_INLINE_LEVEL;  // the root is always block-level
            if (icb->first->kind == LB_INLINE) {
                icb->first->kind = LB_BLOCK;
                fix_container(l, icb->first);
            }
        }
    }
    return !l->oom;
}
