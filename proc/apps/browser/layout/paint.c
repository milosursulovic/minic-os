// Painting (CSS 2 Appendix E, simplified): the canvas background, then
// each box in tree order - its background and borders, its children, then
// the lines of its inline content (inline boxes' backgrounds and borders,
// text with its decorations, atomic inlines, list markers). Glyphs are
// rasterized by proc/lib/ttf at the box's size and a quarter-pixel phase
// and kept in a cache. Everything is integer or deterministic float math,
// so the host and the browser paint the same pixels.

#include "lbox.h"

typedef struct {
    uint32_t key;     // face | size64 << 1 | phase << 25 (0: empty)
    uint32_t glyph;
    int16_t left, top;
    uint16_t w, h;
    uint8_t* cov;
} gentry;

#define GLYPH_SLOTS 8192

struct layout_painter {
    const layout_fonts* fonts;
    ttf_workspace* ws;
    hbuf acc;
    arena mem;
    gentry* slots;
    uint32_t used;
};

layout_painter* layout_painter_new(const layout_fonts* fonts) {
    layout_painter* p = (layout_painter*) html_pages_alloc(sizeof(layout_painter));
    if (p == NULL) {
        return NULL;
    }
    p->fonts = fonts;
    p->ws = (ttf_workspace*) html_pages_alloc(sizeof(ttf_workspace));
    p->slots = (gentry*) html_pages_alloc(sizeof(gentry) * GLYPH_SLOTS);
    if (p->ws == NULL || p->slots == NULL) {
        layout_painter_free(p);
        return NULL;
    }
    return p;
}

void layout_painter_free(layout_painter* p) {
    if (p == NULL) {
        return;
    }
    if (p->ws) {
        html_pages_free(p->ws, sizeof(ttf_workspace));
    }
    if (p->slots) {
        html_pages_free(p->slots, sizeof(gentry) * GLYPH_SLOTS);
    }
    hbuf_free(&p->acc);
    arena_free(&p->mem);
    html_pages_free(p, sizeof(layout_painter));
}

static const gentry* glyph_get(layout_painter* p, uint8_t face, uint32_t size64, uint32_t glyph, uint32_t phase) {
    uint32_t key = (uint32_t) face | ((size64 & 0xFFFFFF) << 1) | (phase << 25) | 0x80000000u;
    uint32_t h = (key * 2654435761u) ^ (glyph * 40503u);
    for (uint32_t probe = 0; probe < GLYPH_SLOTS; probe++) {
        gentry* e = &p->slots[(h + probe) & (GLYPH_SLOTS - 1)];
        if (e->key == key && e->glyph == glyph) {
            return e;
        }
        if (e->key == 0) {
            if (p->used >= GLYPH_SLOTS * 3 / 4 || p->mem.total > (8u << 20)) {
                // Full: start over.
                for (uint32_t k = 0; k < GLYPH_SLOTS; k++) {
                    p->slots[k].key = 0;
                }
                arena_free(&p->mem);
                p->used = 0;
                e = &p->slots[h & (GLYPH_SLOTS - 1)];
            }
            e->key = key;
            e->glyph = glyph;
            e->w = e->h = 0;
            e->cov = NULL;
            p->used++;
            const ttf_font* f = &p->fonts->face[face];
            ttf_bitmap box;
            if (!p->fonts->ok[face] || !ttf_outline_glyph_fx(f, glyph, size64, (int32_t) phase * 16, p->ws, &box)
                || box.width == 0) {
                return e;
            }
            uint32_t cells = ttf_accumulator_cells(&box);
            if (p->acc.cap < cells * 4) {
                hbuf_free(&p->acc);
                if (!hbuf_reserve(&p->acc, cells * 4)) {
                    return e;
                }
            }
            uint8_t* cov = (uint8_t*) arena_alloc(&p->mem, (uint64_t) box.width * box.height);
            if (cov == NULL) {
                return e;
            }
            ttf_rasterize(p->ws, &box, (int32_t*) p->acc.p, cov);
            e->left = (int16_t) box.left;
            e->top = (int16_t) box.top;
            e->w = (uint16_t) box.width;
            e->h = (uint16_t) box.height;
            e->cov = cov;
            return e;
        }
    }
    return NULL;
}

// ---- the canvas ----

typedef struct {
    uint32_t* px;
    int32_t w, h;    // pixels
    int32_t ox, oy;  // the document position of pixel (0, 0)
    int32_t cx0, cy0, cx1, cy1;  // the clip, document pixels
} canvas;

static int32_t snap(lu v) {
    return (int32_t) ((v + LU_ONE / 2) >> 6);
}

static uint32_t blend(uint32_t dst, uint32_t argb, uint32_t cov) {
    uint32_t a = ((argb >> 24) * cov + 127) / 255;
    if (a == 0) {
        return dst;
    }
    if (a >= 255) {
        return 0xFF000000u | (argb & 0xFFFFFF);
    }
    uint32_t r = (((argb >> 16) & 255) * a + ((dst >> 16) & 255) * (255 - a) + 127) / 255;
    uint32_t g = (((argb >> 8) & 255) * a + ((dst >> 8) & 255) * (255 - a) + 127) / 255;
    uint32_t b = ((argb & 255) * a + (dst & 255) * (255 - a) + 127) / 255;
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

// Coordinates are 64-bit: x + width of a huge box must not wrap.
static void fill_px(canvas* c, int64_t x0, int64_t y0, int64_t x1, int64_t y1, uint32_t argb) {
    if ((argb >> 24) == 0) {
        return;
    }
    x0 = x0 < c->cx0 ? c->cx0 : x0;
    y0 = y0 < c->cy0 ? c->cy0 : y0;
    x1 = x1 > c->cx1 ? c->cx1 : x1;
    y1 = y1 > c->cy1 ? c->cy1 : y1;
    for (int64_t y = y0; y < y1; y++) {
        uint32_t* row = c->px + (y - c->oy) * c->w;
        for (int64_t x = x0; x < x1; x++) {
            row[x - c->ox] = blend(row[x - c->ox], argb, 255);
        }
    }
}

static int64_t snap64(int64_t v) {
    return (v + LU_ONE / 2) >> 6;
}

static void fill_rect(canvas* c, lu x, lu y, lu w, lu h, uint32_t argb) {
    fill_px(c, snap64(x), snap64(y), snap64((int64_t) x + w), snap64((int64_t) y + h), argb);
}

static uint32_t color_of(const css_value* v, const css_style* st) {
    if (v->type == CV_COLOR && v->kw == K_CURRENTCOLOR) {
        v = &st->v[P_COLOR];
    }
    if (v->type != CV_COLOR) {
        return 0;
    }
    float a = v->num * 255.0f + 0.5f;
    uint32_t alpha = a <= 0 ? 0 : a >= 255 ? 255 : (uint32_t) a;
    return (alpha << 24) | (v->u.rgb & 0xFFFFFF);
}

static uint32_t shade(uint32_t argb, bool dark) {
    uint32_t r = (argb >> 16) & 255, g = (argb >> 8) & 255, b = argb & 255;
    if (dark) {
        r = r * 2 / 3;
        g = g * 2 / 3;
        b = b * 2 / 3;
    } else {
        r = r + (255 - r) / 3;
        g = g + (255 - g) / 3;
        b = b + (255 - b) / 3;
    }
    return (argb & 0xFF000000u) | (r << 16) | (g << 8) | b;
}

// One border side as a band of the box (top, right, bottom, left).
static void border_side(canvas* c, const lbox* b, int s, int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
    int32_t bw = snap(b->b[s]);
    if (bw <= 0) {
        return;
    }
    uint16_t style = b->st->v[P_BORDER_TOP_STYLE + s].kw;
    uint32_t col = color_of(&b->st->v[P_BORDER_TOP_COLOR + s], b->st);
    if (style == K_INSET || style == K_GROOVE) {
        col = shade(col, s == 0 || s == 3);
    } else if (style == K_OUTSET || style == K_RIDGE) {
        col = shade(col, s == 1 || s == 2);
    }
    int32_t ax0, ay0, ax1, ay1;  // the band
    if (s == 0) {
        ax0 = x0, ay0 = y0, ax1 = x1, ay1 = y0 + bw;
    } else if (s == 2) {
        ax0 = x0, ay0 = y1 - bw, ax1 = x1, ay1 = y1;
    } else if (s == 3) {
        ax0 = x0, ay0 = y0 + snap(b->b[0]), ax1 = x0 + bw, ay1 = y1 - snap(b->b[2]);
    } else {
        ax0 = x1 - bw, ay0 = y0 + snap(b->b[0]), ax1 = x1, ay1 = y1 - snap(b->b[2]);
    }
    bool horizontal = s == 0 || s == 2;
    if (style == K_DOUBLE && bw >= 3) {
        int32_t third = (bw + 1) / 3;
        if (horizontal) {
            fill_px(c, ax0, ay0, ax1, ay0 + third, col);
            fill_px(c, ax0, ay1 - third, ax1, ay1, col);
        } else {
            fill_px(c, ax0, ay0, ax0 + third, ay1, col);
            fill_px(c, ax1 - third, ay0, ax1, ay1, col);
        }
        return;
    }
    if (style == K_DOTTED || style == K_DASHED) {
        int64_t on = style == K_DOTTED ? bw : (int64_t) bw * 3;
        int64_t len = horizontal ? (int64_t) ax1 - ax0 : (int64_t) ay1 - ay0;
        // Only the dashes that reach the clip.
        int64_t lo = (horizontal ? (int64_t) c->cx0 - ax0 : (int64_t) c->cy0 - ay0) - on * 2;
        int64_t hi = horizontal ? (int64_t) c->cx1 - ax0 : (int64_t) c->cy1 - ay0;
        int64_t k = lo > 0 ? lo / (on * 2) * (on * 2) : 0;
        for (; k < len && k < hi; k += on * 2) {
            int64_t e = k + on < len ? k + on : len;
            if (horizontal) {
                fill_px(c, ax0 + k, ay0, ax0 + e, ay1, col);
            } else {
                fill_px(c, ax0, ay0 + k, ax1, ay0 + e, col);
            }
        }
        return;
    }
    fill_px(c, ax0, ay0, ax1, ay1, col);
}

// The body's background when it became the canvas's (the root has none).
static bool propagated_body(const lbox* b) {
    const lbox* r = b->parent;
    if (b->node == NULL || b->node->tag != TAG_BODY || b->node->ns != DOM_NS_HTML || r == NULL
        || !(r->flags & LBF_ROOT)) {
        return false;
    }
    return (color_of(&r->st->v[P_BACKGROUND_COLOR], r->st) >> 24) == 0;
}

static void paint_box_decoration(canvas* c, const lbox* b, lu x, lu y, lu w, lu h, uint8_t edges) {
    if (b->flags & LBF_ANON) {
        return;
    }
    if (b->st->v[P_VISIBILITY].kw != K_VISIBLE) {
        return;
    }
    if (!(b->flags & LBF_ROOT) && !propagated_body(b)) {
        fill_rect(c, x, y, w, h, color_of(&b->st->v[P_BACKGROUND_COLOR], b->st));
    }
    int32_t x0 = snap(x), y0 = snap(y), x1 = snap(x + w), y1 = snap(y + h);
    for (int s = 0; s < 4; s++) {
        if ((s == 3 && !(edges & LFRAG_START)) || (s == 1 && !(edges & LFRAG_END))) {
            continue;
        }
        border_side(c, b, s, x0, y0, x1, y1);
    }
}

// ---- text ----

static void draw_glyphs(layout_painter* p, canvas* c, const lfont* f, const char* text, uint32_t len, lu x, lu baseline,
                        int64_t expand, uint32_t argb) {
    int32_t by = snap(baseline);
    uint32_t size64 = (uint32_t) (f->size * 64.0f);
    int64_t pen = 0;  // 1/65536 px from x
    uint32_t i = 0;
    while (i < len) {
        uint32_t cp = lfont_utf8(text, len, &i);
        int64_t adv = lfont_advance(f, cp);
        if (cp == ' ') {
            adv += expand;
        }
        int64_t pos64 = (int64_t) x + (pen >> 10);
        // Glyphs reach at most about a size beyond their pen position.
        int64_t reach = (int64_t) f->size * 2 + 8;
        if (adv >= 0 && (pos64 >> 6) - reach > c->cx1) {
            break;  // the rest of the run is right of the clip
        }
        if (cp > ' ' && cp != 0xA0 && cp != 0xAD && (pos64 >> 6) + reach >= c->cx0 && (pos64 >> 6) - reach <= c->cx1
            && (int64_t) by + reach >= c->cy0 && (int64_t) by - reach <= c->cy1) {
            int32_t ix = (int32_t) (pos64 >> 6);
            uint32_t phase = (uint32_t) ((pos64 & 63) >> 4);
            uint8_t face;
            uint32_t g = lfont_glyph(f, cp, &face);
            const gentry* e = glyph_get(p, face, size64, g, phase);
            if (e && e->cov) {
                int32_t gx = ix + e->left;
                int32_t gy = by - e->top;
                for (int32_t yy = 0; yy < e->h; yy++) {
                    int32_t py = gy + yy;
                    if (py < c->cy0 || py >= c->cy1) {
                        continue;
                    }
                    uint32_t* row = c->px + (int64_t) (py - c->oy) * c->w;
                    for (int32_t xx = 0; xx < e->w; xx++) {
                        int32_t px = gx + xx;
                        uint8_t cv = e->cov[yy * e->w + xx];
                        if (cv && px >= c->cx0 && px < c->cx1) {
                            row[px - c->ox] = blend(row[px - c->ox], argb, cv);
                        }
                    }
                }
            }
        }
        pen += adv;
    }
}

static void draw_decorations(canvas* c, const lbox* t, const lfont* f, lu x, lu w, lu baseline) {
    // Decorations propagate to all in-flow content, but not into atomic
    // inlines (inline-block, inline-table): walk up to the first of those.
    for (const lbox* b = t->parent; b; b = b->parent) {
        const css_value* line = &b->st->v[P_TEXT_DECORATION_LINE];
        uint32_t lines = line->kw == K_NONE ? 0 : line->n;
        if (lines != 0 && !(b->flags & LBF_ANON)) {
            uint32_t col = color_of(&b->st->v[P_TEXT_DECORATION_COLOR], b->st);
            int32_t thick = (int32_t) (f->size / 14.0f + 0.5f);
            thick = thick < 1 ? 1 : thick;
            int32_t x0 = snap(x), x1 = snap(x + w);
            int32_t by = snap(baseline);
            if (lines & 1) {  // underline
                int32_t uy = by + (int32_t) (f->size / 12.0f + 0.5f);
                fill_px(c, x0, uy, x1, uy + thick, col);
            }
            if (lines & 2) {  // overline
                int32_t oy = by - f->ascent / LU_ONE;
                fill_px(c, x0, oy, x1, oy + thick, col);
            }
            if (lines & 4) {  // line-through
                int32_t ly = by - (f->x_height / LU_ONE) / 2 - thick / 2;
                fill_px(c, x0, ly, x1, ly + thick, col);
            }
        }
        if (latomic(b)) {
            break;
        }
    }
}

// ---- list markers ----

static void draw_symbol(canvas* c, uint16_t sym, lu x, lu y, lu size, uint32_t col) {
    int64_t x0 = snap(x), y0 = snap(y), n = snap(size);
    if (n <= 0) {
        return;
    }
    if (sym == K_SQUARE) {
        fill_px(c, x0, y0, x0 + n, y0 + n, col);
        return;
    }
    // A disc or ring, 4x4 supersampled; only the rows and columns in the clip.
    int64_t r2 = n * n * 4;  // (2n)^2 in half-subpixel units: radius n/2 at 4x scale -> 2n
    int64_t inner = (n * 4 - 6) * (n * 4 - 6) / 4;
    int64_t ys = c->cy0 - y0 > 0 ? c->cy0 - y0 : 0, ye = c->cy1 - y0 < n ? c->cy1 - y0 : n;
    int64_t xs = c->cx0 - x0 > 0 ? c->cx0 - x0 : 0, xe = c->cx1 - x0 < n ? c->cx1 - x0 : n;
    for (int64_t yy = ys; yy < ye; yy++) {
        for (int64_t xx = xs; xx < xe; xx++) {
            uint32_t hits = 0;
            for (int64_t sy = 0; sy < 4; sy++) {
                for (int64_t sx = 0; sx < 4; sx++) {
                    int64_t dx = (xx * 4 + sx) * 2 + 1 - n * 4;
                    int64_t dy = (yy * 4 + sy) * 2 + 1 - n * 4;
                    int64_t d = (dx * dx + dy * dy) / 4;
                    hits += d <= r2 && (sym == K_DISC || d >= inner);
                }
            }
            int64_t px = x0 + xx, py = y0 + yy;
            if (hits && px >= c->cx0 && px < c->cx1 && py >= c->cy0 && py < c->cy1) {
                uint32_t* d = &c->px[(py - c->oy) * c->w + (px - c->ox)];
                *d = blend(*d, col, hits * 255 / 16);
            }
        }
    }
}

static void draw_marker(layout_painter* p, canvas* c, const lbox* li, lu x, lu baseline, bool inside, lu box_x) {
    lfont f;
    lfont_get(p->fonts, li, &f);
    char text[64];
    uint32_t len;
    uint16_t sym = lmarker_text(li, text, sizeof text, &len);
    uint32_t col = color_of(&li->st->v[P_COLOR], li->st);
    if (sym == K_NONE) {
        return;
    }
    if (sym == K_DISC || sym == K_CIRCLE || sym == K_SQUARE) {
        lu dx, dy, size;
        lmarker_bullet(&f, &dx, &dy, &size);
        lu mx = inside ? box_x : x + lmarker_outside_offset(&f, lmarker_symbol_width(&f), true);
        draw_symbol(c, sym, mx + dx, baseline - f.ascent + dy, size, col);
        return;
    }
    int64_t hu = 0;
    uint32_t i = 0;
    while (i < len) {
        hu += lfont_advance(&f, lfont_utf8(text, len, &i));
    }
    lu w = lu_from_hu_ceil(hu);
    lu mx = inside ? box_x : x + lmarker_outside_offset(&f, w, false);
    draw_glyphs(p, c, &f, text, len, mx, baseline, 0, col);
}

// ---- boxes ----

static void paint_box(layout_painter* p, canvas* c, const lbox* b, uint32_t depth);

static void paint_lines(layout_painter* p, canvas* c, const lbox* blk, uint32_t depth) {
    for (const lfrag* f = blk->frags; f; f = f->next) {
        const lbox* o = f->box;
        if ((int64_t) f->y > (int64_t) c->cy1 * LU_ONE || (int64_t) f->y + f->h + 64 * LU_ONE < (int64_t) c->cy0 * LU_ONE) {
            if (!(latomic(o) || o->kind == LB_REPLACED)) {
                continue;  // off the canvas (atomics may overflow: paint them)
            }
        }
        switch (o->kind) {
        case LB_INLINE:
            paint_box_decoration(c, o, f->x, f->y, f->w, f->h, f->edges);
            break;
        case LB_TEXT: {
            if (f->len == 0 || o->st->v[P_VISIBILITY].kw != K_VISIBLE) {
                break;
            }
            lfont tf;
            lfont_get(p->fonts, o, &tf);
            uint32_t col = color_of(&o->st->v[P_COLOR], o->st);
            const char* s = o->text + f->start;
            bool white = true;
            for (uint32_t k = 0; k < f->len && white; k++) {
                white = s[k] == ' ' || s[k] == '\t' || s[k] == '\n';
            }
            if (!white) {
                draw_glyphs(p, c, &tf, s, f->len, f->x, f->baseline, f->expand, col);
            }
            draw_decorations(c, o, &tf, f->x, f->w, f->baseline);
            break;
        }
        case LB_MARKER: {
            const lbox* li = o->parent;
            while (li && !(li->flags & LBF_LIST_ITEM)) {
                li = li->parent;
            }
            if (li) {
                draw_marker(p, c, li, f->x, f->baseline, true, f->x);
            }
            break;
        }
        case LB_BR:
            break;
        default:
            paint_box(p, c, o, depth + 1);
            break;
        }
    }
}

static void paint_box(layout_painter* p, canvas* c, const lbox* b, uint32_t depth) {
    if (depth > LAYOUT_MAX_DEPTH + 8) {
        return;
    }
    paint_box_decoration(c, b, b->x, b->y, b->w, b->h, LFRAG_START | LFRAG_END);
    // An outside marker stays within about two font sizes of the item's top
    // (its first line, or its top when it has none): skip it off the clip.
    int64_t reach = (int64_t) b->st->v[P_FONT_SIZE].num * 2 + 8;
    int64_t top = ((int64_t) b->y + (b->base_first == LU_NONE ? 0 : b->base_first)) >> 6;
    if ((b->flags & LBF_LIST_ITEM) && b->st->v[P_LIST_STYLE_POSITION].kw != K_INSIDE
        && b->st->v[P_VISIBILITY].kw == K_VISIBLE && top + reach >= c->cy0 && top - reach <= c->cy1) {
        lu baseline = b->base_first;
        if (baseline == LU_NONE) {
            lfont f;
            lfont_get(p->fonts, b, &f);
            baseline = b->b[0] + b->p[0] + f.ascent;
        }
        draw_marker(p, c, b, b->x + b->b[3] + b->p[3], b->y + baseline, false, 0);
    }
    canvas saved = *c;
    if (b->flags & LBF_CLIP) {
        int32_t x0 = snap(b->x + b->b[3]), y0 = snap(b->y + b->b[0]);
        int32_t x1 = snap(b->x + b->w - b->b[1]), y1 = snap(b->y + b->h - b->b[2]);
        c->cx0 = x0 > c->cx0 ? x0 : c->cx0;
        c->cy0 = y0 > c->cy0 ? y0 : c->cy0;
        c->cx1 = x1 < c->cx1 ? x1 : c->cx1;
        c->cy1 = y1 < c->cy1 ? y1 : c->cy1;
    }
    if (c->cx0 < c->cx1 && c->cy0 < c->cy1) {
        if (b->flags & LBF_INLINE_CHILDREN) {
            paint_lines(p, c, b, depth);
        } else {
            for (const lbox* k = b->first; k; k = k->next) {
                paint_box(p, c, k, depth + 1);
            }
        }
    }
    c->cx0 = saved.cx0;
    c->cy0 = saved.cy0;
    c->cx1 = saved.cx1;
    c->cy1 = saved.cy1;
}

void layout_paint(layout_painter* p, const layout_tree* t, uint32_t* px, uint32_t w, uint32_t h, int32_t doc_x,
                  int32_t doc_y) {
    canvas c = {px, (int32_t) w, (int32_t) h, doc_x, doc_y, doc_x, doc_y, doc_x + (int32_t) w, doc_y + (int32_t) h};
    uint32_t bg = 0xFF000000u | (t->root_bg & 0xFFFFFF);
    if ((t->root_bg >> 24) != 255) {
        bg = blend(0xFFFFFFFFu, t->root_bg, 255);
    }
    for (uint64_t k = 0; k < (uint64_t) w * h; k++) {
        px[k] = bg;
    }
    if (t->root) {
        paint_box(p, &c, t->root, 0);
    }
}
