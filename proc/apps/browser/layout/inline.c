// Inline layout (CSS 2 9.4.2, 10.8; CSS Text 3): white-space processing,
// line breaking, the line boxes' heights and baselines, text-align and
// text-indent. Every piece of content on a line becomes an lfrag.
//
// The content of a block's inline formatting context is flattened into
// items (text, an inline box's start and end, an atomic inline, a forced
// break). The line breaker walks them greedily, remembering the last
// break opportunity: after spaces, after a hyphen before a letter, around
// atomic inlines and ideographs, anywhere for word-break: break-all, and
// - when a word alone is too wide - inside it for overflow-wrap.
// Widths are measured in 1/65536 px; a text fragment's width is that,
// rounded up to a LayoutUnit (Blink's SnappedWidth).

#include "lbox.h"

// IT_OOF: an out-of-flow box - nothing on the line, only its static
// position. IT_FLOAT: a float, placed when the line reaches it.
enum { IT_TEXT, IT_OPEN, IT_CLOSE, IT_ATOMIC, IT_BR, IT_OOF, IT_FLOAT };

typedef struct {
    uint8_t kind;
    uint8_t ws;       // the white-space keyword governing this item
    uint8_t state;    // IT_FLOAT: 0 not yet placed, 1 placed, 2 placed after the current line
    lbox* box;
    lfont font;       // text: its font; open/close: the box's
    lu edge;          // open: start edge (margin + border + padding); close: end edge; atomic: margin-box width
} litem;

typedef struct {
    uint32_t i, o;  // item, byte offset in a text item
} lpos;

typedef struct {
    lpos start, end;
    int64_t width;  // content width without trailing spaces, 1/65536 px
    bool forced;    // ended by a forced break (or the end of the content)
} lline;

static bool pos_less(lpos a, lpos b) {
    return a.i < b.i || (a.i == b.i && a.o < b.o);
}

static bool wraps(uint16_t ws) {
    return ws != K_NOWRAP && ws != K_PRE;
}

static bool collapses(uint16_t ws) {
    return ws == K_NORMAL || ws == K_NOWRAP || ws == K_PRE_LINE;
}

// ---- white space (CSS Text 3 4.1) and text-transform ----

static uint32_t case_map(uint32_t c, bool upper) {
    if (upper) {
        if ((c >= 'a' && c <= 'z') || (c >= 0xE0 && c <= 0xFE && c != 0xF7) || (c >= 0x430 && c <= 0x44F)) {
            return c - 32;
        }
        if (c >= 0x450 && c <= 0x45F) {
            return c - 80;
        }
        if (c >= 0x100 && c <= 0x17F && (c & 1) && c != 0x131 && c != 0x138 && c != 0x149 && c != 0x17F) {
            return c - 1;
        }
        if (c == 0xFF) {
            return 0x178;
        }
    } else {
        if ((c >= 'A' && c <= 'Z') || (c >= 0xC0 && c <= 0xDE && c != 0xD7) || (c >= 0x410 && c <= 0x42F)) {
            return c + 32;
        }
        if (c >= 0x400 && c <= 0x40F) {
            return c + 80;
        }
        if (c >= 0x100 && c <= 0x17F && !(c & 1) && c != 0x130 && c != 0x138 && c != 0x178) {
            return c + 1;
        }
    }
    return c;
}

static bool is_letter(uint32_t c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= 0xC0 && c <= 0x24F && c != 0xD7 && c != 0xF7)
           || (c >= 0x370 && c <= 0x52F);
}

static bool is_digit(uint32_t c) {
    return c >= '0' && c <= '9';
}

static void put_utf8(char* out, uint32_t* n, uint32_t c) {
    if (c < 0x80) {
        out[(*n)++] = (char) c;
    } else if (c < 0x800) {
        out[(*n)++] = (char) (0xC0 | (c >> 6));
        out[(*n)++] = (char) (0x80 | (c & 0x3F));
    } else if (c < 0x10000) {
        out[(*n)++] = (char) (0xE0 | (c >> 12));
        out[(*n)++] = (char) (0x80 | ((c >> 6) & 0x3F));
        out[(*n)++] = (char) (0x80 | (c & 0x3F));
    } else {
        out[(*n)++] = (char) (0xF0 | (c >> 18));
        out[(*n)++] = (char) (0x80 | ((c >> 12) & 0x3F));
        out[(*n)++] = (char) (0x80 | ((c >> 6) & 0x3F));
        out[(*n)++] = (char) (0x80 | (c & 0x3F));
    }
}

typedef struct {
    bool space;         // the last character out was a collapsible space (or a line start)
    lbox* space_box;    // where that space is (pre-line removes it before a newline)
    uint32_t prev;      // the last character out (capitalize)
} ws_state;

static void collapse_text(lctx* l, lbox* t, ws_state* s) {
    uint16_t ws = lkw(t, P_WHITE_SPACE);
    uint16_t tt = lkw(t, P_TEXT_TRANSFORM);
    const char* in = t->node ? t->node->data : t->text;
    uint32_t len = t->node ? t->node->data_len : t->len;
    // Case mapping never makes a sequence longer than 4 bytes from 1.
    char* out = (char*) lctx_alloc(l, (uint64_t) len * 4 + 1);
    if (out == NULL) {
        t->len = 0;
        return;
    }
    uint32_t n = 0;
    uint32_t i = 0;
    while (i < len) {
        uint32_t c = lfont_utf8(in, len, &i);
        bool white = c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
        if (collapses(ws) && white) {
            if (c == '\n' && ws == K_PRE_LINE) {
                if (s->space && s->space_box == t && n > 0 && out[n - 1] == ' ') {
                    n--;
                } else if (s->space && s->space_box && s->space_box != t && s->space_box->len > 0) {
                    s->space_box->len--;
                }
                out[n++] = '\n';
                s->space = true;
                s->space_box = NULL;
                s->prev = '\n';
                continue;
            }
            if (!s->space) {
                out[n++] = ' ';
                s->space = true;
                s->space_box = t;
                s->prev = ' ';
            }
            continue;
        }
        if (c == '\r' && !collapses(ws)) {
            continue;
        }
        if (tt == K_UPPERCASE) {
            c = case_map(c, true);
        } else if (tt == K_LOWERCASE) {
            c = case_map(c, false);
        } else if (tt == K_CAPITALIZE && is_letter(c) && !is_letter(s->prev) && !is_digit(s->prev)
                   && s->prev != '\'') {
            c = case_map(c, true);
        }
        put_utf8(out, &n, c);
        s->space = false;
        s->space_box = NULL;
        s->prev = c;
        if (c == '\n') {
            s->prev = ' ';
        }
    }
    out[n] = 0;
    t->text = out;
    t->len = n;
}

static void collapse_walk(lctx* l, lbox* b, ws_state* s) {
    for (lbox* c = b->first; c; c = c->next) {
        if (c->kind == LB_TEXT) {
            collapse_text(l, c, s);
        } else if (c->kind == LB_INLINE) {
            collapse_walk(l, c, s);
        } else if (lout(c)) {
            continue;  // opaque to white-space processing
        } else if (c->kind == LB_BR) {
            s->space = true;
            s->space_box = NULL;
            s->prev = ' ';
        } else {
            s->space = false;
            s->space_box = NULL;
            s->prev = 'x';
        }
    }
}

void lcollapse_white_space(lctx* l, lbox* b) {
    ws_state s = {true, NULL, ' '};
    collapse_walk(l, b, &s);
}

// ---- items ----

static litem* items_at(lctx* l, uint32_t base) {
    return (litem*) (l->items.p + base);
}

static bool push_item(lctx* l, uint8_t kind, lbox* b, const layout_fonts* fonts) {
    litem it = {0};
    it.kind = kind;
    it.box = b;
    it.ws = b->kind == LB_TEXT || b->kind == LB_INLINE ? lkw(b, P_WHITE_SPACE)
            : b->parent                                ? lkw(b->parent, P_WHITE_SPACE)
                                                       : K_NORMAL;
    if (kind == IT_TEXT || kind == IT_OPEN || kind == IT_CLOSE || kind == IT_BR) {
        lfont_get(fonts, b, &it.font);
    }
    if (kind == IT_OPEN) {
        it.edge = b->m[3] + b->b[3] + b->p[3];
    } else if (kind == IT_CLOSE) {
        it.edge = b->p[1] + b->b[1] + b->m[1];
    } else if (kind == IT_ATOMIC || kind == IT_FLOAT) {
        it.edge = b->m[3] + b->w + b->m[1];
    }
    if (!hbuf_push(&l->items, &it, sizeof it)) {
        l->oom = true;
        return false;
    }
    return true;
}

// mode: 0 layout (atomics laid out for width cw and percentage heights
// against cb_h, -1: indefinite), 1 min-content, 2 max-content
static void itemize(lctx* l, lbox* b, lu cw, lu cb_h, int mode) {
    const layout_fonts* fonts = l->t->fonts;
    for (lbox* c = b->first; c && !l->oom; c = c->next) {
        switch (c->kind) {
        case LB_TEXT:
            push_item(l, IT_TEXT, c, fonts);
            break;
        case LB_BR:
            push_item(l, IT_BR, c, fonts);
            break;
        case LB_INLINE:
            ledges(c, mode ? 0 : cw, NULL, NULL);
            push_item(l, IT_OPEN, c, fonts);
            itemize(l, c, cw, cb_h, mode);
            push_item(l, IT_CLOSE, c, fonts);
            break;
        default:
            if (loof(c)) {
                if (mode == 0) {
                    push_item(l, IT_OOF, c, fonts);
                }
                break;
            }
            if (lfloating(c) && mode == 0) {
                llayout_atomic(l, c, cw, cb_h);
                push_item(l, IT_FLOAT, c, fonts);
                break;
            }
            if (mode == 0) {
                llayout_atomic(l, c, cw, cb_h);
                push_item(l, IT_ATOMIC, c, fonts);
            } else {
                lu mn, mx;
                lcontribution(l, c, &mn, &mx);
                ledges(c, 0, NULL, NULL);
                // max-content: floats go beside the line, not on it
                push_item(l, lfloating(c) && mode == 2 ? IT_FLOAT : IT_ATOMIC, c, fonts);
                ((litem*) (l->items.p + l->items.len - sizeof(litem)))->edge = mode == 1 ? mn : mx;
            }
            break;
        }
    }
}

// ---- line breaking ----

static bool ideograph(uint32_t c) {
    return (c >= 0x2E80 && c <= 0x9FFF) || (c >= 0xAC00 && c <= 0xD7AF) || (c >= 0xF900 && c <= 0xFAFF)
           || (c >= 0x20000 && c <= 0x3FFFF);
}

typedef struct {
    lctx* l;
    litem* it;
    uint32_t n;
    lu avail;      // the line width (LU), or < 0: unlimited
    lu indent;     // the first line's text-indent
    bool min_mode; // min-content: overflow-wrap: anywhere breaks words
    bool intrinsic;
    // Layout with floats: the block, where its border box is in the
    // formatting context, the line's top there and the content box's
    // edges; lleft: the line's left edge (floats placed on it move it);
    // band_h: how far down the line's room is taken (its strut, or its
    // height once laid out - see linline_layout).
    lbox* blk;
    lu bx, by, line_top, strut, band_h, xl, xr, lleft;
    bool deferred;  // a float on this line went below it: so do later ones
} breaker;

static lfrag* new_frag(lctx* l, lbox* block, lbox* box, uint8_t edges);

// Floats between start and end that went below the line get another try.
static void retry_floats(breaker* bk, lpos start, lpos end) {
    for (uint32_t k = start.i; k < end.i && k < bk->n; k++) {
        if (bk->it[k].kind == IT_FLOAT && bk->it[k].state == 2) {
            bk->it[k].state = 0;
        }
    }
}

// Places the float of item w no higher than y and gives it a fragment.
static void place_float(breaker* bk, litem* w, lu y) {
    lbox* b = w->box;
    lu ox, oy;
    lfloat_place(bk->l, b, w->edge, b->m[0] + b->h + b->m[2], y, bk->xl, bk->xr, &ox, &oy);
    lfrag* f = new_frag(bk->l, bk->blk, b, LFRAG_START | LFRAG_END);
    if (f) {
        f->x = ox - bk->bx + b->m[3];
        f->y = oy - bk->by + b->m[0];
        f->w = b->w;
        f->h = b->h;
        f->baseline = f->y;
    }
    w->state = 1;
}

static bool overflows(const breaker* bk, int64_t content_hu, bool first) {
    if (bk->avail < 0) {
        return false;
    }
    lu limit = bk->avail - (first ? bk->indent : 0);
    return lu_from_hu_ceil(content_hu) > limit;
}

// Skips the end edges (and nothing else) at p: they stay on the line that
// breaks there.
static lpos after_closes(const breaker* bk, lpos p) {
    while (p.i < bk->n && bk->it[p.i].kind == IT_CLOSE && p.o == 0) {
        p.i++;
    }
    return p;
}

// One line from `start`; returns its end.
static lline break_line(breaker* bk, lpos start, bool first) {
    lline ln = {start, start, 0, true};
    int64_t x = 0;
    int64_t trail = 0;
    bool content = false;     // something other than spaces and edges is on the line
    bool have_opp = false;
    lpos opp = start;
    int64_t opp_x = 0;
    uint32_t prev = ' ', prev2 = ' ';
    lpos p = start;
    while (p.i < bk->n) {
        const litem* it = &bk->it[p.i];
        if (it->kind == IT_OPEN || it->kind == IT_CLOSE) {
            x += (int64_t) it->edge << 10;
            if (it->edge != 0) {
                trail = 0;
            }
            p.i++;
            p.o = 0;
            continue;
        }
        if (it->kind == IT_OOF) {
            p.i++;
            p.o = 0;
            continue;
        }
        if (it->kind == IT_FLOAT) {
            // On this line if it fits beside what's there (or nothing is),
            // which narrows the line; else after it.
            litem* w = &bk->it[p.i];
            if (w->state == 0 && !bk->intrinsic) {
                lu room = bk->avail - (first ? bk->indent : 0) - lu_from_hu_ceil(x - trail);
                if (!bk->deferred && (w->edge <= room || !content)) {
                    place_float(bk, w, bk->line_top);
                    lu a, z;
                    lfloat_band(bk->l, bk->line_top, bk->band_h, bk->xl, bk->xr, &a, &z);
                    bk->avail = z - a;
                    bk->lleft = a;
                } else {
                    w->state = 2;
                    bk->deferred = true;
                }
            }
            p.i++;
            p.o = 0;
            continue;
        }
        if (it->kind == IT_BR) {
            ln.end = (lpos){p.i + 1, 0};
            ln.width = x - trail;
            ln.forced = true;
            return ln;
        }
        if (it->kind == IT_ATOMIC) {
            bool wrap = wraps(it->ws);
            if (wrap && content) {
                opp = p;
                opp_x = x - trail;
                have_opp = true;
            }
            int64_t w = (int64_t) it->edge << 10;
            if (content && have_opp && overflows(bk, x + w, first) && pos_less(start, opp)) {
                ln.end = after_closes(bk, opp);
                ln.width = opp_x;
                ln.forced = false;
                return ln;
            }
            x += w;
            trail = 0;
            content = true;
            prev2 = prev;
            prev = 0xFFFC;
            p.i++;
            p.o = 0;
            if (wrap) {
                opp = p;
                opp_x = x;
                have_opp = true;
            }
            continue;
        }
        // text
        const lbox* t = it->box;
        if (p.o >= t->len) {
            p.i++;
            p.o = 0;
            continue;
        }
        uint32_t o = p.o;
        uint32_t c = lfont_utf8(t->text, t->len, &o);
        uint16_t ws = it->ws;
        bool wrap = wraps(ws);
        if (c == '\n' && ws != K_NORMAL && ws != K_NOWRAP) {
            ln.end = (lpos){p.i, o};
            ln.width = x - trail;
            ln.forced = true;
            return ln;
        }
        if (c == ' ' || (c == '\t' && !collapses(ws))) {
            int64_t w;
            if (c == '\t') {
                int64_t stop = lfont_advance(&it->font, ' ') * 8;
                w = stop > 0 ? stop - (x % stop) : 0;
            } else {
                w = lfont_advance(&it->font, ' ');
            }
            x += w;
            trail += w;
            prev2 = prev;
            prev = c;
            p.o = o;
            if (wrap) {
                opp = p;
                opp_x = x - trail;
                have_opp = true;
            }
            continue;
        }
        // A break opportunity before this character?
        uint16_t wb = lkw(t, P_WORD_BREAK);
        if (wrap && content && prev != ' ' && prev != '\t'
            && ((prev == '-' && !is_digit(c) && (is_letter(prev2) || is_digit(prev2))) || prev == 0x2010
                || prev == 0x200B || ideograph(c) || ideograph(prev) || (wb == K_BREAK_ALL && is_letter(c))
                || prev == 0xFFFC)) {
            opp = p;
            opp_x = x - trail;
            have_opp = true;
        }
        int64_t w = lfont_advance(&it->font, c);
        if (content && overflows(bk, x + w, first)) {
            if (have_opp && pos_less(start, opp)) {
                ln.end = after_closes(bk, opp);
                ln.width = opp_x;
                ln.forced = false;
                return ln;
            }
            uint16_t ow = lkw(t, P_OVERFLOW_WRAP);
            bool emergency = ow == K_ANYWHERE || ((ow == K_BREAK_WORD || wb == K_BREAK_WORD) && !bk->intrinsic);
            if (wrap && emergency && trail == 0) {
                ln.end = p;
                ln.width = x;
                ln.forced = false;
                return ln;
            }
        }
        x += w;
        trail = 0;
        content = true;
        prev2 = prev;
        prev = c;
        p.o = o;
        // In min-content, overflow-wrap: anywhere may break after any character.
        if (bk->min_mode && wrap && lkw(t, P_OVERFLOW_WRAP) == K_ANYWHERE) {
            opp = p;
            opp_x = x;
            have_opp = true;
        }
    }
    ln.end = p;
    ln.width = x - trail;
    ln.forced = true;
    return ln;
}

static bool break_all(lctx* l, breaker* bk, uint32_t* count) {
    lpos p = {0, 0};
    bool first = true;
    *count = 0;
    while (p.i < bk->n) {
        lline ln = break_line(bk, p, first);
        if (!pos_less(p, ln.end)) {
            ln.end = (lpos){p.i + 1, 0};  // never stall
        }
        if (!hbuf_push(&l->lines, &ln, sizeof ln)) {
            l->oom = true;
            return false;
        }
        (*count)++;
        p = ln.end;
        first = false;
    }
    return true;
}

// ---- intrinsic widths ----

static lu text_indent(const lbox* b, lu cw) {
    return llen(&b->st->v[P_TEXT_INDENT], b->st, cw, NULL);
}

void linline_intrinsic(lctx* l, lbox* b, lu* min, lu* max) {
    *min = 0;
    *max = 0;
    for (int mode = 1; mode <= 2; mode++) {
        uint32_t ibase = l->items.len;
        uint32_t lbase = l->lines.len;
        itemize(l, b, 0, -1, mode);
        breaker bk = {.l = l,
                      .it = items_at(l, ibase),
                      .n = (l->items.len - ibase) / (uint32_t) sizeof(litem),
                      .avail = mode == 1 ? 0 : -1,
                      .indent = text_indent(b, 0),
                      .min_mode = mode == 1,
                      .intrinsic = true};
        uint32_t count = 0;
        lu widest = 0;
        if (!l->oom && break_all(l, &bk, &count)) {
            lline* lines = (lline*) (l->lines.p + lbase);
            // Floats add to the lines they're on and the ones after, until
            // one clears them (Blink's max-content).
            lu floats = 0;
            for (uint32_t k = 0; k < count; k++) {
                for (uint32_t i = lines[k].start.i; i < lines[k].end.i && i < bk.n; i++) {
                    if (bk.it[i].kind == IT_FLOAT) {
                        uint16_t clr = lkw(bk.it[i].box, P_CLEAR);
                        if (clr == K_LEFT || clr == K_RIGHT || clr == K_BOTH) {
                            widest = lmax(widest, floats);
                            floats = 0;
                        }
                        floats += bk.it[i].edge;
                    }
                }
                lu w = lu_from_hu_ceil(lines[k].width) + (k == 0 ? bk.indent : 0) + floats;
                widest = lmax(widest, w);
            }
        }
        if (mode == 1) {
            *min = widest;
        } else {
            *max = widest;
        }
        l->items.len = ibase;
        l->lines.len = lbase;
    }
}

// ---- layout ----

// An inline box open on the current line.
typedef struct {
    lbox* box;
    lfrag* frag;
    lfont font;
    lu shift;     // its baseline below the root's (negative: above)
    lu a, d;      // ascent and descent with half-leading (the line-height's extent)
    bool text;    // has text on this line (quirks mode)
} lopen;

#define MAX_OPEN 256

static lfrag* new_frag(lctx* l, lbox* block, lbox* box, uint8_t edges) {
    lfrag* f = (lfrag*) lctx_alloc(l, sizeof(lfrag));
    if (f == NULL) {
        return NULL;
    }
    f->box = box;
    f->edges = edges;
    if (block->frags_last) {
        block->frags_last->next = f;
    } else {
        block->frags = f;
    }
    block->frags_last = f;
    return f;
}

static void box_metrics(const lfont* f, const css_style* st, lu* a, lu* d) {
    lu lh = lfont_line_height(f, st);
    lu lead = lh - (f->ascent + f->descent);
    lu half = lead / 2;
    half = half >= 0 ? half & ~(LU_ONE - 1) : -((-half + LU_ONE - 1) & ~(LU_ONE - 1));  // floor to whole px
    *a = f->ascent + half;
    *d = lh - *a;
}

// The baseline shift vertical-align gives a box (positive: down), relative
// to its parent's baseline.
static lu valign_shift(const lbox* b, const lfont* f, lu a, lu d, const lfont* pf) {
    const css_value* v = &b->st->v[P_VERTICAL_ALIGN];
    if (v->type == CV_LEN || v->type == CV_CALC) {
        lu lh = lfont_line_height(f, b->st);
        return -llen(v, b->st, lh, NULL);
    }
    switch (v->kw) {
    case K_SUB:
        return lu_from_px(pf->size / 5.0f + 1.0f);
    case K_SUPER:
        return -lu_from_px(pf->size / 3.0f + 1.0f);
    case K_TEXT_TOP:
        return a - pf->ascent;
    case K_TEXT_BOTTOM:
        return pf->descent - d;
    case K_MIDDLE:
        return -pf->x_height / 2 - (d - a) / 2;
    default:
        return 0;
    }
}

static bool edge_nonzero(const lbox* b) {
    return b->m[1] + b->b[1] + b->p[1] != 0 || b->m[3] + b->b[3] + b->p[3] != 0;
}

// Lays out one line: fragments, then vertical positions. Returns the line's height.
static lu emit_line(lctx* l, lbox* blk, const breaker* bk, const lline* ln, lopen* open, uint32_t* nopen,
                    const lfont* root_font, lu root_a, lu root_d, lu line_y, lu left, lu avail, bool first,
                    bool last_line, lu* baseline_out) {
    litem* it = bk->it;
    lfrag* first_frag = NULL;
    // Where the line's content really ends: trailing spaces don't count.
    lpos cend = ln->start;
    {
        lpos p = ln->start;
        while (pos_less(p, ln->end) && p.i < bk->n) {
            const litem* x = &it[p.i];
            if (x->kind == IT_TEXT) {
                uint32_t stop = p.i == ln->end.i ? ln->end.o : x->box->len;
                uint32_t o = p.o;
                while (o < stop) {
                    uint32_t q = o;
                    uint32_t c = lfont_utf8(x->box->text, x->box->len, &q);
                    if (c != ' ' && c != '\n' && !(c == '\t' && collapses(x->ws))) {
                        cend = (lpos){p.i, q};
                    }
                    o = q;
                }
            } else if (x->kind != IT_OPEN && x->kind != IT_CLOSE && x->kind != IT_OOF && x->kind != IT_FLOAT) {
                cend = (lpos){p.i + 1, 0};
            }
            p.i++;
            p.o = 0;
        }
    }
    // Text-align and justification.
    uint16_t ta = lkw(blk, P_TEXT_ALIGN);
    lu width = lu_from_hu_ceil(ln->width);
    lu room = avail - width - (first ? bk->indent : 0);
    int64_t expand = 0;
    if (ta == K_JUSTIFY && !ln->forced && !last_line && room > 0) {
        uint32_t spaces = 0;
        lpos p = ln->start;
        while (pos_less(p, cend) && p.i < bk->n) {
            const litem* x = &it[p.i];
            if (x->kind == IT_TEXT) {
                uint32_t stop = p.i == cend.i ? cend.o : x->box->len;
                for (uint32_t o = p.o; o < stop; o++) {
                    spaces += x->box->text[o] == ' ';
                }
            }
            p.i++;
            p.o = 0;
        }
        if (spaces) {
            expand = ((int64_t) room << 10) / spaces;
        }
    }
    lu x = left + (first ? bk->indent : 0);
    if (expand == 0 && room > 0) {
        if (ta == K_RIGHT || ta == K_WEBKIT_RIGHT || ta == K_END) {
            x += room;
        } else if (ta == K_CENTER || ta == K_WEBKIT_CENTER) {
            x += room / 2;
        }
    }
    // Boxes continuing from the previous line get a fragment here too.
    for (uint32_t k = 0; k < *nopen; k++) {
        open[k].frag = new_frag(l, blk, open[k].box, 0);
        if (open[k].frag) {
            open[k].frag->x = x;
            if (!first_frag) {
                first_frag = open[k].frag;
            }
        }
        open[k].text = false;
    }
    bool line_content = false;
    bool root_text = false;
    lpos p = ln->start;
    while (pos_less(p, ln->end) && p.i < bk->n && !l->oom) {
        litem* t = &it[p.i];
        switch (t->kind) {
        case IT_OPEN: {
            if (*nopen < MAX_OPEN) {
                lopen* o = &open[(*nopen)++];
                o->box = t->box;
                o->font = t->font;
                o->text = false;
                box_metrics(&t->font, t->box->st, &o->a, &o->d);
                const lopen* par = *nopen > 1 ? &open[*nopen - 2] : NULL;
                o->shift = (par ? par->shift : 0)
                           + valign_shift(t->box, &t->font, o->a, o->d, par ? &par->font : root_font);
                o->frag = new_frag(l, blk, t->box, LFRAG_START);
                if (o->frag) {
                    o->frag->x = x + t->box->m[3];
                    if (!first_frag) {
                        first_frag = o->frag;
                    }
                }
            }
            line_content |= edge_nonzero(t->box);
            x += t->edge;
            break;
        }
        case IT_CLOSE: {
            x += t->box->p[1] + t->box->b[1];
            if (*nopen > 0 && open[*nopen - 1].box == t->box) {
                lopen* o = &open[--(*nopen)];
                if (o->frag) {
                    o->frag->w = x - o->frag->x;
                    o->frag->edges |= LFRAG_END;
                }
                // Keep its metrics for the vertical pass: stash in the frag.
                if (o->frag) {
                    o->frag->baseline = o->shift;
                    o->frag->start = (uint32_t) o->a;
                    o->frag->len = (uint32_t) o->d;
                    o->frag->expand = o->text || edge_nonzero(o->box);
                }
            }
            line_content |= edge_nonzero(t->box);
            x += t->box->m[1];
            break;
        }
        case IT_ATOMIC: {
            lfrag* f = new_frag(l, blk, t->box, LFRAG_START | LFRAG_END);
            if (f) {
                f->x = x + t->box->m[3];
                f->w = t->box->w;
                if (!first_frag) {
                    first_frag = f;
                }
            }
            x += t->edge;
            line_content = true;
            break;
        }
        case IT_OOF: {
            // Where it would have been; expand: content came before it.
            lfrag* f = new_frag(l, blk, t->box, 0);
            if (f) {
                f->x = x;
                f->w = 0;
                f->expand = line_content;
                if (!first_frag) {
                    first_frag = f;
                }
            }
            break;
        }
        case IT_FLOAT:
            break;  // its fragment came when it was placed
        case IT_BR: {
            lfrag* f = new_frag(l, blk, t->box, 0);
            if (f) {
                f->x = x;
                f->w = 0;
                if (!first_frag) {
                    first_frag = f;
                }
            }
            line_content = true;
            break;
        }
        case IT_TEXT: {
            uint32_t stop = p.i == ln->end.i ? ln->end.o : t->box->len;
            uint32_t vis = stop;  // without the line's trailing spaces
            if (cend.i < p.i || (cend.i == p.i && cend.o <= p.o)) {
                vis = p.o;
            } else if (cend.i == p.i && cend.o < stop) {
                vis = cend.o;
            }
            uint32_t from = p.o;
            // Preserved white space at the line's end hangs in a fragment
            // of its own; so is each preserved tab and newline (zero wide),
            // as in Blink. Collapsible trailing spaces are dropped.
            bool keep = !collapses(t->ws);
            uint32_t o = from;
            while (o < stop) {
                uint32_t seg = o;
                uint32_t q = o;
                uint32_t c = lfont_utf8(t->box->text, t->box->len, &q);
                int64_t hu = 0;
                bool trailing = o >= vis;
                if (c == '\n' || (c == '\t' && keep)) {
                    o = q;
                    if (c == '\n' && !keep && t->ws != K_PRE_LINE) {
                        continue;
                    }
                    if (c == '\t') {
                        int64_t stop_w = lfont_advance(&t->font, ' ') * 8;
                        int64_t pos = (int64_t) (x - left) * 1024;
                        hu = stop_w > 0 ? stop_w - (pos % stop_w) : 0;
                    }
                } else {
                    uint32_t limit = trailing ? stop : vis;
                    while (o < limit) {
                        q = o;
                        c = lfont_utf8(t->box->text, t->box->len, &q);
                        if (c == '\n' || (c == '\t' && keep)) {
                            break;
                        }
                        hu += lfont_advance(&t->font, c);
                        if (c == ' ') {
                            hu += expand;
                        }
                        o = q;
                    }
                    if (trailing && !keep) {
                        continue;
                    }
                    c = 'x';
                }
                lfrag* f = new_frag(l, blk, t->box, 0);
                if (f) {
                    f->x = x;
                    f->w = lu_from_hu_ceil(hu);
                    f->start = seg;
                    f->len = o - seg;
                    f->expand = expand;
                    if (!first_frag) {
                        first_frag = f;
                    }
                    if (!trailing || c == '\t') {
                        x += f->w;
                    }
                }
                line_content = true;
                if (*nopen > 0) {
                    open[*nopen - 1].text = true;
                } else {
                    root_text = true;
                }
            }
            break;
        }
        }
        if (t->kind == IT_TEXT && p.i == ln->end.i) {
            break;
        }
        p.i++;
        p.o = 0;
    }
    // Boxes still open end their fragment at the line's end.
    for (uint32_t k = 0; k < *nopen; k++) {
        if (open[k].frag) {
            open[k].frag->w = x - open[k].frag->x;
            open[k].frag->baseline = open[k].shift;
            open[k].frag->start = (uint32_t) open[k].a;
            open[k].frag->len = (uint32_t) open[k].d;
            open[k].frag->expand = open[k].text || edge_nonzero(open[k].box);
        }
    }
    if (first_frag == NULL) {
        *baseline_out = LU_NONE;
        return 0;
    }
    // Vertical: every box's extent around the root baseline.
    bool quirks = l->t->quirks;
    lu top = 0, bottom = 0;
    bool any = false;
    if (line_content && (!quirks || root_text)) {
        top = -root_a;
        bottom = root_d;
        any = true;
    }
    for (lfrag* f = first_frag; f; f = f->next) {
        lbox* b = f->box;
        lu ft, fb;
        if (b->kind == LB_INLINE) {
            if (!line_content || (quirks && !f->expand)) {
                continue;
            }
            uint16_t va = lkw(b, P_VERTICAL_ALIGN);
            if (va == K_TOP || va == K_BOTTOM) {
                continue;
            }
            ft = f->baseline - (lu) f->start;
            fb = f->baseline + (lu) f->len;
        } else if ((latomic(b) || b->kind == LB_REPLACED) && !loof(b)) {
            uint16_t va = lkw(b, P_VERTICAL_ALIGN);
            if (va == K_TOP || va == K_BOTTOM) {
                continue;
            }
            lu mh = b->m[0] + b->h + b->m[2];
            lu asc = mh;  // no baseline: the bottom margin edge
            if (b->kind == LB_TABLE && b->base_first != LU_NONE) {
                asc = b->m[0] + b->base_first;
            } else if ((b->kind == LB_BLOCK || b->kind == LB_MARKER) && b->base_last != LU_NONE
                       && !(b->flags & LBF_CLIP)) {
                asc = b->m[0] + b->base_last;
            }
            const lbox* par = b->parent;
            lu pshift = 0;
            // The parent's shift: the innermost open box holding b.
            for (lfrag* g = first_frag; g; g = g->next) {
                if (g->box == par && par->kind == LB_INLINE) {
                    pshift = g->baseline;
                }
            }
            lfont af;
            lfont_get(l->t->fonts, par, &af);
            lu shift = pshift + valign_shift(b, &af, asc, mh - asc, &af);
            f->baseline = shift;
            f->start = (uint32_t) asc;
            ft = shift - asc;
            fb = shift + mh - asc;
        } else {
            continue;
        }
        if (!any) {
            top = ft;
            bottom = fb;
            any = true;
        } else {
            top = lmin(top, ft);
            bottom = lmax(bottom, fb);
        }
    }
    if (!line_content) {
        top = 0;
        bottom = 0;
    }
    lu height = bottom - top;
    // vertical-align: top / bottom boxes.
    for (lfrag* f = first_frag; f && line_content; f = f->next) {
        lbox* b = f->box;
        if ((b->kind != LB_INLINE && !latomic(b) && b->kind != LB_REPLACED) || loof(b)) {
            continue;
        }
        uint16_t va = lkw(b, P_VERTICAL_ALIGN);
        if (va != K_TOP && va != K_BOTTOM) {
            continue;
        }
        lu h = b->kind == LB_INLINE ? (lu) f->start + (lu) f->len : b->m[0] + b->h + b->m[2];
        height = lmax(height, h);
    }
    lu baseline = line_y - top;
    for (lfrag* f = first_frag; f && line_content; f = f->next) {
        lbox* b = f->box;
        if ((b->kind != LB_INLINE && !latomic(b) && b->kind != LB_REPLACED) || loof(b)) {
            continue;
        }
        uint16_t va = lkw(b, P_VERTICAL_ALIGN);
        lu a = b->kind == LB_INLINE ? (lu) f->start : (lu) f->start;
        lu h = b->kind == LB_INLINE ? (lu) f->start + (lu) f->len : b->m[0] + b->h + b->m[2];
        if (va == K_TOP) {
            f->baseline = line_y + a - baseline;
        } else if (va == K_BOTTOM) {
            f->baseline = line_y + height - (h - a) - baseline;
        }
    }
    // Final positions: shifts become absolute baselines.
    for (lfrag* f = first_frag; f; f = f->next) {
        lbox* b = f->box;
        if (b->kind == LB_INLINE) {
            lfont bf;
            lfont_get(l->t->fonts, b, &bf);
            f->baseline = baseline + (line_content ? f->baseline : 0);
            f->y = f->baseline - bf.ascent - b->p[0] - b->b[0];
            f->h = bf.ascent + bf.descent + b->p[0] + b->p[2] + b->b[0] + b->b[2];
            if (!line_content) {
                f->y = line_y;  // an empty line: Blink gives its boxes no height
                f->h = 0;
            }
            f->start = 0;
            f->len = 0;
            f->expand = 0;
        } else if (b->kind == LB_TEXT || b->kind == LB_BR) {
            // Text sits on its parent inline box's baseline.
            lu shift = 0;
            if (b->parent && b->parent->kind == LB_INLINE) {
                for (lfrag* g = first_frag; g != f; g = g->next) {
                    if (g->box == b->parent) {
                        shift = g->baseline - baseline;
                    }
                }
            }
            lfont tf;
            lfont_get(l->t->fonts, b->kind == LB_BR && b->parent ? b->parent : b, &tf);
            f->baseline = baseline + shift;
            f->y = f->baseline - tf.ascent;
            f->h = tf.ascent + tf.descent;
        } else if (loof(b)) {
            // An inline-level one at the line's top where it was; a block-
            // level one starts the next line when content came before it.
            bool next_line = !b->st->orig_inline && f->expand;
            f->y = next_line ? line_y + height : line_y;
            if (!b->st->orig_inline) {
                f->x = left;
            }
            f->h = 0;
            f->baseline = f->y;
            f->expand = 0;
        } else {
            lu asc = (lu) f->start;
            f->baseline = baseline + (line_content ? f->baseline : 0);
            f->y = f->baseline - asc + b->m[0];
            f->h = b->h;
            f->start = 0;
        }
    }
    *baseline_out = baseline;
    return height;
}

lu linline_layout(lctx* l, lbox* b, lu width, lu cb_h) {
    // Where b's border box is in its formatting context (the caller set
    // it; laying out floats and inline-blocks below changes l->cur).
    lu bx = l->cur_x, by = l->cur_y;
    uint32_t ibase = l->items.len;
    b->frags = NULL;
    b->frags_last = NULL;
    b->flags &= (uint32_t) ~(LBF_HAS_LINES | LBF_POS_INSIDE | LBF_FLOAT_INSIDE);
    itemize(l, b, width, cb_h, 0);
    if (l->oom) {
        return 0;
    }
    breaker bk = {.l = l,
                  .n = (l->items.len - ibase) / (uint32_t) sizeof(litem),
                  .avail = width,
                  .indent = text_indent(b, width)};
    bk.it = items_at(l, ibase);
    for (uint32_t k = 0; k < bk.n; k++) {
        if ((bk.it[k].box->flags & (LBF_POSITIONED | LBF_OPACITY | LBF_EFFECTS)) && bk.it[k].kind != IT_CLOSE) {
            b->flags |= LBF_POS_INSIDE;  // painted apart: paint_lines has to look
        }
        if (bk.it[k].kind == IT_FLOAT) {
            b->flags |= LBF_FLOAT_INSIDE;  // painted apart too
        }
    }
    lfont rf;
    lfont_get(l->t->fonts, b, &rf);
    lu ra, rd;
    box_metrics(&rf, b->st, &ra, &rd);
    if (l->open == NULL) {
        l->open = lctx_alloc(l, sizeof(lopen) * MAX_OPEN * 2);  // + a copy to undo a line
        if (l->open == NULL) {
            return 0;
        }
    }
    lopen* open = (lopen*) l->open;
    uint32_t nopen = 0;
    lu top_edge = b->b[0] + b->p[0];
    lu left = b->b[3] + b->p[3];
    lu y = 0;
    bk.blk = b;
    bk.bx = bx;
    bk.by = by;
    bk.xl = bx + left;
    bk.xr = bx + left + width;
    bk.strut = ra + rd;
    bool floats = (b->flags & LBF_FLOAT_INSIDE) || lfloats_any(l);
    lpos p = {0, 0};
    bool first = true;
    while (p.i < bk.n && !l->oom) {
        // The line's room: beside the floats at its top, down past them
        // when its content doesn't fit there. A line taller than its strut
        // that reaches a narrower room lower down is laid out again in that
        // room, at the same top (Blink's next layout opportunity).
        lline ln;
        lu line_left = left;
        lu h, baseline;
        bk.band_h = bk.strut;
        for (uint32_t tries = 0;; tries++) {
            bk.line_top = by + top_edge + y;
            bk.avail = width;
            bk.lleft = bk.xl;
            bk.deferred = false;
            if (floats) {
                lu a, z;
                lfloat_band(l, bk.line_top, bk.band_h, bk.xl, bk.xr, &a, &z);
                bk.avail = lmax(z - a, 0);
                bk.lleft = a;
            }
            ln = break_line(&bk, p, first);
            if (!pos_less(p, ln.end)) {
                ln.end = (lpos){p.i + 1, 0};  // never stall
            }
            line_left = bk.lleft - bx;
            bool fits = !floats || bk.avail >= width || tries >= 64
                        || lu_from_hu_ceil(ln.width) + (first ? bk.indent : 0) <= bk.avail;
            lu next = fits ? LU_NONE : lfloat_next_bottom(l, bk.line_top);
            if (next != LU_NONE && next > bk.line_top) {
                retry_floats(&bk, p, ln.end);
                y = next - by - top_edge;
                bk.band_h = bk.strut;
                continue;
            }
            lfrag* frags0 = b->frags;
            lfrag* last0 = b->frags_last;
            uint32_t nopen0 = nopen;
            if (floats) {
                for (uint32_t k = 0; k < nopen; k++) {
                    open[MAX_OPEN + k] = open[k];
                }
            }
            h = emit_line(l, b, &bk, &ln, open, &nopen, &rf, ra, rd, top_edge + y, line_left, bk.avail, first,
                          ln.end.i >= bk.n, &baseline);
            if (!floats || tries >= 64 || h <= bk.band_h || l->oom) {
                break;
            }
            lu a, z;
            lfloat_band(l, bk.line_top, h, bk.xl, bk.xr, &a, &z);
            if (a <= bk.lleft && z >= bk.lleft + bk.avail) {
                break;
            }
            // Undo the line (floats placed on it stay where they are).
            b->frags = frags0;
            b->frags_last = last0;
            if (last0) {
                last0->next = NULL;
            }
            nopen = nopen0;
            for (uint32_t k = 0; k < nopen; k++) {
                open[k] = open[MAX_OPEN + k];
            }
            retry_floats(&bk, p, ln.end);
            bk.band_h = h;
        }
        // Floats that didn't fit on the line go below it.
        if (bk.deferred) {
            for (uint32_t k = p.i; k < ln.end.i && k < bk.n; k++) {
                if (bk.it[k].kind == IT_FLOAT && bk.it[k].state == 2) {
                    place_float(&bk, &bk.it[k], by + top_edge + y + h);
                }
            }
        }
        p = ln.end;
        first = false;
        if (baseline != LU_NONE && h > 0) {
            if (b->base_first == LU_NONE) {
                b->base_first = baseline;
            }
            b->base_last = baseline;
            b->flags |= LBF_HAS_LINES;
        } else if (baseline != LU_NONE && h == 0 && b->base_first == LU_NONE) {
            // An empty line still has a baseline (an inline-block's).
        }
        y += h;
    }
    l->items.len = ibase;
    return y;
}
