// Painting (CSS 2 Appendix E, simplified): the canvas background, then
// each box in tree order - its background and borders, its children, then
// the lines of its inline content (inline boxes' backgrounds and borders,
// text with its decorations, atomic inlines, list markers). Glyphs are
// rasterized by proc/lib/ttf at the box's size and a quarter-pixel phase
// and kept in a cache. Everything is integer or deterministic float math,
// so the host and the browser paint the same pixels.

#include "lbox.h"

typedef struct {
    uint64_t key;     // face | phase << 3 | size64 << 5, top bit set (0: empty)
    uint32_t glyph;
    int16_t left, top;
    uint16_t w, h;
    uint8_t* cov;
} gentry;

#define GLYPH_SLOTS 8192

// An opacity group being painted (CSS Color 4 opacity): the canvas rows it
// has touched are copied before the first write (gen_of[row] == gen marks
// them) into data - records of the row number and its pixels - and at the
// end every copied row R becomes R + (painted - R) * alpha: the group
// composited over what was there. Groups nest up to OPACITY_DEPTH deep
// (deeper ones paint as if opaque).
#define OPACITY_DEPTH 8
typedef struct {
    uint32_t* gen_of;  // rows_h entries
    uint32_t rows_h;
    uint32_t gen;
    uint32_t alpha;    // 0..255
    hbuf data;
} opgroup;

struct layout_painter {
    opgroup groups[OPACITY_DEPTH];
    uint32_t ngroups;
    const layout_fonts* fonts;
    ttf_workspace* ws;
    hbuf acc;
    hbuf scratch;  // a gradient's stops and tile
    hbuf layers;   // the stacking contexts' positioned descendants being painted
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
    hbuf_free(&p->scratch);
    hbuf_free(&p->layers);
    for (uint32_t k = 0; k < OPACITY_DEPTH; k++) {
        if (p->groups[k].gen_of) {
            html_pages_free(p->groups[k].gen_of, p->groups[k].rows_h * (uint32_t) sizeof(uint32_t));
        }
        hbuf_free(&p->groups[k].data);
    }
    arena_free(&p->mem);
    html_pages_free(p, sizeof(layout_painter));
}

static const gentry* glyph_get(layout_painter* p, uint8_t face, uint32_t size64, uint32_t glyph, uint32_t phase) {
    uint64_t key = (uint64_t) face | (uint64_t) phase << 3 | (uint64_t) size64 << 5 | 1ull << 63;
    uint32_t h = (uint32_t) ((key * 11400714819323198485ull) >> 32) ^ (glyph * 40503u);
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
    lu vx, vy, vw, vh;           // the viewport (fixed backgrounds), document LUs
    hbuf* scratch;               // the painter's
    int32_t bx0, by0, bx1, by1;  // the whole canvas: the clip a positioned box starts from
    int32_t scroll;              // the viewport's scroll (fixed boxes move with it), px
    int32_t shift;               // how far the canvas is shifted for a fixed box now (0 or scroll)
    layout_painter* gp;          // its opacity groups
} canvas;

// Copies canvas row "row" for every open opacity group that has not yet.
static void group_touch(canvas* c, int64_t row) {
    layout_painter* p = c->gp;
    for (uint32_t k = 0; k < p->ngroups; k++) {
        opgroup* g = &p->groups[k];
        if (g->gen_of[row] == g->gen) {
            continue;
        }
        uint32_t r = (uint32_t) row;
        if (hbuf_reserve(&g->data, 4 + (uint32_t) c->w * 4)) {
            hbuf_push(&g->data, &r, 4);
            hbuf_push(&g->data, c->px + row * c->w, (uint32_t) c->w * 4);
            g->gen_of[row] = g->gen;
        }
    }
}

// The pixels of document row py (inside the canvas) about to be written.
static uint32_t* canvas_row(canvas* c, int64_t py) {
    int64_t row = py - c->oy;
    if (c->gp && c->gp->ngroups) {
        group_touch(c, row);
    }
    return c->px + row * c->w;
}

// Opens a group with alpha a (1..254); false: too deep or no memory, paint
// it as if opaque.
static bool group_begin(canvas* c, uint32_t a) {
    layout_painter* p = c->gp;
    if (p == NULL || p->ngroups >= OPACITY_DEPTH) {
        return false;
    }
    opgroup* g = &p->groups[p->ngroups];
    if (g->rows_h != (uint32_t) c->h) {
        if (g->gen_of) {
            html_pages_free(g->gen_of, g->rows_h * (uint32_t) sizeof(uint32_t));
        }
        g->rows_h = 0;
        g->gen_of = (uint32_t*) html_pages_alloc((uint32_t) c->h * (uint32_t) sizeof(uint32_t));
        if (g->gen_of == NULL) {
            return false;
        }
        g->rows_h = (uint32_t) c->h;
        for (uint32_t r = 0; r < g->rows_h; r++) {
            g->gen_of[r] = 0;
        }
        g->gen = 0;
    }
    if (++g->gen == 0) {
        for (uint32_t r = 0; r < g->rows_h; r++) {
            g->gen_of[r] = 0;
        }
        g->gen = 1;
    }
    g->data.len = 0;
    g->alpha = a;
    p->ngroups++;
    return true;
}

// Closes the innermost group: each row it touched becomes the old row
// plus (painted - old) * alpha, per channel as Skia's lerp rounds.
static void group_end(canvas* c) {
    layout_painter* p = c->gp;
    opgroup* g = &p->groups[--p->ngroups];
    uint32_t s = g->alpha + (g->alpha >> 7);  // 0..256
    uint32_t rec = 4 + (uint32_t) c->w * 4;
    for (uint32_t off = 0; off + rec <= g->data.len; off += rec) {
        uint32_t r;
        const uint8_t* d = g->data.p + off;
        r = (uint32_t) d[0] | ((uint32_t) d[1] << 8) | ((uint32_t) d[2] << 16) | ((uint32_t) d[3] << 24);
        const uint32_t* old = (const uint32_t*) (d + 4);
        uint32_t* row = c->px + (int64_t) r * c->w;
        for (int32_t x = 0; x < c->w; x++) {
            uint32_t b = old[x], q = row[x];
            if (b == q) {
                continue;
            }
            uint32_t out = 0xFF000000u;
            for (int sh = 0; sh < 24; sh += 8) {
                int32_t bc = (int32_t) ((b >> sh) & 255), qc = (int32_t) ((q >> sh) & 255);
                out |= (uint32_t) (bc + (((qc - bc) * (int32_t) s) >> 8)) << sh;
            }
            row[x] = out;
        }
    }
    g->data.len = 0;
}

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
        uint32_t* row = canvas_row(c, y);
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

// ---- images ----

// Where destination pixel d of n samples source pixel row/column s of
// size m: 16.16 position of the sample point (d + 0.5) * m / n - 0.5,
// clamped to the edge pixels (Skia's bilinear sampling, clamp tiling).
typedef struct {
    uint32_t i0, i1;  // the two source pixels
    uint32_t t;       // weight of i1, 0..65536
    uint32_t cov;     // how much of the destination pixel the image covers, 0..65536
} isample;

static isample sample_at_px(int64_t d, int64_t n, uint32_t m) {
    isample s;
    // A box is at most 2 * 2^31 LayoutUnits = 2^26 px, m < 2^16: the
    // product stays below 2^59.
    int64_t f = ((2 * d + 1) * (int64_t) m * 65536) / (2 * n) - 32768;
    int64_t last = ((int64_t) m - 1) << 16;
    f = f < 0 ? 0 : f > last ? last : f;
    s.i0 = (uint32_t) (f >> 16);
    s.i1 = s.i0 + 1 < m ? s.i0 + 1 : s.i0;
    s.t = (uint32_t) (f & 0xFFFF);
    s.cov = 65536;
    return s;
}

// Composites the bilinear sample (sx, sy) of img onto *d.
static void put_sample(uint32_t* d, const layout_image* img, isample sx, isample sy) {
    const uint32_t* r0 = img->px + (uint64_t) sy.i0 * img->w;
    const uint32_t* r1 = img->px + (uint64_t) sy.i1 * img->w;
    uint32_t q[4] = {r0[sx.i0], r0[sx.i1], r1[sx.i0], r1[sx.i1]};
    uint64_t wt[4] = {(uint64_t) (65536 - sx.t) * (65536 - sy.t) >> 16, (uint64_t) sx.t * (65536 - sy.t) >> 16,
                      (uint64_t) (65536 - sx.t) * sy.t >> 16, (uint64_t) sx.t * sy.t >> 16};
    uint64_t aa = 0, ar = 0, ag = 0, ab = 0;
    for (int k = 0; k < 4; k++) {
        uint32_t a = q[k] >> 24;
        aa += wt[k] * a;
        ar += wt[k] * ((((q[k] >> 16) & 255) * a + 127) / 255);
        ag += wt[k] * ((((q[k] >> 8) & 255) * a + 127) / 255);
        ab += wt[k] * (((q[k] & 255) * a + 127) / 255);
    }
    if ((sx.cov & sy.cov) != 65536) {  // a partly covered pixel
        uint64_t cov = (uint64_t) sx.cov * sy.cov >> 16;
        aa = aa * cov >> 16;
        ar = ar * cov >> 16;
        ag = ag * cov >> 16;
        ab = ab * cov >> 16;
    }
    uint32_t a = (uint32_t) ((aa + 32768) >> 16);
    if (a == 0) {
        return;
    }
    uint32_t rr = (uint32_t) ((ar + 32768) >> 16) + (((*d >> 16) & 255) * (255 - a) + 127) / 255;
    uint32_t gg = (uint32_t) ((ag + 32768) >> 16) + (((*d >> 8) & 255) * (255 - a) + 127) / 255;
    uint32_t bb = (uint32_t) ((ab + 32768) >> 16) + ((*d & 255) * (255 - a) + 127) / 255;
    *d = 0xFF000000u | (rr > 255 ? 255 : rr) << 16 | (gg > 255 ? 255 : gg) << 8 | (bb > 255 ? 255 : bb);
}

// Draws img scaled to the document rectangle (x, y, w, h), snapped to
// pixels; an image drawn at its own size is copied pixel for pixel.
// As Skia does it: every source pixel is premultiplied to 8 bits, those
// are interpolated (so a transparent pixel's meaningless color never
// bleeds into its neighbors) and rounded, then composited source-over:
// out = src + dst * (255 - a) / 255, each term rounded.
static void draw_image(canvas* c, const layout_image* img, lu x, lu y, lu w, lu h) {
    int64_t x0 = snap64(x), y0 = snap64(y), x1 = snap64((int64_t) x + w), y1 = snap64((int64_t) y + h);
    int64_t dw = x1 - x0, dh = y1 - y0;
    if (dw <= 0 || dh <= 0) {
        return;
    }
    int64_t cx0 = x0 < c->cx0 ? c->cx0 : x0, cy0 = y0 < c->cy0 ? c->cy0 : y0;
    int64_t cx1 = x1 > c->cx1 ? c->cx1 : x1, cy1 = y1 > c->cy1 ? c->cy1 : y1;
    for (int64_t py = cy0; py < cy1; py++) {
        isample sy = sample_at_px(py - y0, dh, img->h);
        uint32_t* row = canvas_row(c, py);
        for (int64_t px = cx0; px < cx1; px++) {
            put_sample(&row[px - c->ox], img, sample_at_px(px - x0, dw, img->w), sy);
        }
    }
}

// ---- backgrounds ----

// The body's background when it became the canvas's (the root has none).
static bool propagated_body(const lbox* b) {
    const lbox* r = b->parent;
    if (b->node == NULL || b->node->tag != TAG_BODY || b->node->ns != DOM_NS_HTML || r == NULL
        || !(r->flags & LBF_ROOT)) {
        return false;
    }
    return !lhas_background(r->st);
}

// Layer k of a background longhand: shorter lists repeat.
static const css_value* layer(const css_style* st, int p, uint32_t k) {
    const css_value* v = &st->v[p];
    if (v->type == CV_LIST && v->n > 0) {
        return &((const css_value*) v->u.p)[k % v->n];
    }
    return v;
}

// A length-percentage against basis, which may be negative (a position:
// the box minus the image).
static lu bg_len(const css_value* v, const css_style* st, lu basis) {
    if (v->type == CV_LEN) {
        return lu_from_px(v->num) + lu_from_px((float) basis / 64.0f * v->pct / 100.0f);
    }
    if (v->type == CV_CALC) {
        float fs = st->v[P_FONT_SIZE].num;
        css_len_ctx ctx = {fs, fs, fs * 1.2f, fs * 1.2f, 0, 0};
        int kind = 0;
        return lu_from_px((float) css_calc_eval((const css_calc*) v->u.p, &ctx, (double) basis / 64.0, &kind));
    }
    return 0;
}

typedef struct {
    lu x, y, w, h;
} lrect;

// The border, padding or content box of a box whose border box is r.
static lrect bg_box(const lbox* b, lrect r, uint16_t which) {
    if (which == K_PADDING_BOX || which == K_CONTENT_BOX) {
        bool content = which == K_CONTENT_BOX;
        lu l = b->b[3] + (content ? b->p[3] : 0), t = b->b[0] + (content ? b->p[0] : 0);
        lu rr = b->b[1] + (content ? b->p[1] : 0), bb = b->b[2] + (content ? b->p[2] : 0);
        r.x += l;
        r.y += t;
        r.w = r.w - l - rr > 0 ? r.w - l - rr : 0;
        r.h = r.h - t - bb > 0 ? r.h - t - bb : 0;
    }
    return r;
}

static double floor_d(double v) {
    double t = (double) (int64_t) v;
    return t > v ? t - 1 : t;
}

// The tile size of image img in an origin box o (CSS Backgrounds 3 3.9).
// img NULL: a gradient, which has no natural size or ratio - what isn't
// given is the origin box's.
static void tile_size(const css_style* st, uint32_t k, const layout_image* img, lrect o, lu* tw, lu* th) {
    int64_t iw = img ? (int64_t) img->w * LU_ONE : o.w, ih = img ? (int64_t) img->h * LU_ONE : o.h;
    const css_value* sz = layer(st, P_BACKGROUND_SIZE, k);
    if (img == NULL && sz->type == CV_KW) {
        *tw = o.w;
        *th = o.h;
        return;
    }
    if (sz->type == CV_KW && (sz->kw == K_COVER || sz->kw == K_CONTAIN)) {
        // Width-limited when o is relatively narrower than the image.
        bool by_width = (int64_t) o.w * ih <= (int64_t) o.h * iw;
        if (sz->kw == K_COVER) {
            by_width = !by_width;
        }
        if (by_width) {
            *tw = o.w;
            *th = (lu) ((int64_t) o.w * ih / iw);
        } else {
            *th = o.h;
            *tw = (lu) ((int64_t) o.h * iw / ih);
        }
        return;
    }
    const css_value* a = NULL;
    const css_value* b = NULL;
    if (sz->type == CV_LIST && sz->n == 2) {
        a = &((const css_value*) sz->u.p)[0];
        b = &((const css_value*) sz->u.p)[1];
    }
    bool wa = a == NULL || a->type == CV_KW, ha = b == NULL || b->type == CV_KW;
    lu w = wa ? 0 : bg_len(a, st, o.w), h = ha ? 0 : bg_len(b, st, o.h);
    if (wa && ha) {
        w = (lu) iw;
        h = (lu) ih;
    } else if (ha) {
        h = img ? (lu) ((int64_t) w * ih / iw) : o.h;
    } else if (wa) {
        w = img ? (lu) ((int64_t) h * iw / ih) : o.w;
    }
    // round: a whole number of tiles; the other axis keeps the ratio when
    // its size is auto.
    const css_value* rep = layer(st, P_BACKGROUND_REPEAT, k);
    bool rx = rep->kw == K_ROUND && w > 0, ry = rep->n == K_ROUND && h > 0;
    if (rx) {
        int64_t n = ((int64_t) o.w + w / 2) / w;
        lu nw = (lu) (o.w / (n < 1 ? 1 : n));
        if (!ry && ha) {
            h = (lu) ((int64_t) h * nw / w);
        }
        w = nw;
    }
    if (ry) {
        int64_t n = ((int64_t) o.h + h / 2) / h;
        lu nh = (lu) (o.h / (n < 1 ? 1 : n));
        if (!rx && wa) {
            w = (lu) ((int64_t) w * nh / h);
        }
        h = nh;
    }
    *tw = w;
    *th = h;
}

// One axis of a background layer, as Skia's image shader samples it.
// One tile (no-repeat, or space with room for one) is drawn like an
// <img>: into its rectangle snapped to pixels. Repeated tiles are one
// continuous pattern from the unsnapped start - repeat and round wrap
// around (a tile's edge pixel blends with the next tile's), space leaves
// its gaps and clamps.
typedef struct {
    int64_t start, step, tile;  // LUs; step 0: one tile
    int64_t p0, p1;             // one tile: its pixels
} bg_axis;

static bg_axis tile_axis(uint16_t rep, lu origin, lu extent, lu tile, lu pos) {
    bg_axis a = {(int64_t) origin + pos, 0, tile, 0, 0};
    if (rep == K_REPEAT || rep == K_ROUND) {
        a.step = tile;
    } else if (rep == K_SPACE) {
        int64_t n = tile > 0 ? extent / tile : 0;
        if (n >= 2) {
            a.start = origin;
            a.step = tile + (extent - n * tile) / (n - 1);
        }
    }
    if (a.step == 0) {
        a.p0 = snap64(a.start);
        a.p1 = a.p0 + snap64(tile);
    }
    return a;
}

// Where pixel p's center falls in its tile (px from the tile's start);
// cov: how much of the pixel the tile covers (space
// edges). False where the layer has nothing.
static bool axis_local(const bg_axis* a, int64_t p, double* local, uint32_t* cov) {
    *cov = 65536;
    double c = (double) (p * LU_ONE + LU_ONE / 2 - a->start);
    if (a->step == 0) {
        *local = c / LU_ONE;
        return p >= a->p0 && p < a->p1;
    }
    double step = (double) a->step, tile = (double) a->tile;
    double l = c - floor_d(c / step) * step;
    if (a->step != a->tile) {
        double left = c - LU_ONE / 2, ts = floor_d(left / step) * step, best = 0, best_ts = 0;
        for (int k = 0; k < 2; k++, ts += step) {
            double lo = left > ts ? left : ts, hi = left + LU_ONE < ts + tile ? left + LU_ONE : ts + tile;
            if (hi - lo > best) {
                best = hi - lo;
                best_ts = ts;
            }
        }
        if (best <= 0) {
            return false;
        }
        *cov = (uint32_t) (best / LU_ONE * 65536.0 + 0.5);
        l = c - best_ts;
        l = l < 0 ? 0 : l >= tile ? tile : l;
    }
    *local = l / LU_ONE;
    return true;
}

// The sample for pixel p; false where the layer has nothing.
static bool axis_sample(const bg_axis* a, int64_t p, uint32_t m, isample* s) {
    if (a->step == 0) {
        if (p < a->p0 || p >= a->p1) {
            return false;
        }
        *s = sample_at_px(p - a->p0, a->p1 - a->p0, m);
        return true;
    }
    double c = (double) (p * LU_ONE + LU_ONE / 2 - a->start);
    double step = (double) a->step, tile = (double) a->tile;
    double local = c - floor_d(c / step) * step;
    bool wrap = a->step == a->tile;
    s->cov = 65536;
    if (!wrap) {
        // space: the tile that covers most of the pixel, antialiased at
        // its edges.
        double left = c - LU_ONE / 2, ts = floor_d(left / step) * step, best = 0, best_ts = 0;
        for (int k = 0; k < 2; k++, ts += step) {
            double lo = left > ts ? left : ts, hi = left + LU_ONE < ts + tile ? left + LU_ONE : ts + tile;
            if (hi - lo > best) {
                best = hi - lo;
                best_ts = ts;
            }
        }
        if (best <= 0) {
            return false;  // a gap
        }
        s->cov = (uint32_t) (best / LU_ONE * 65536.0 + 0.5);
        local = c - best_ts;
        local = local < 0 ? 0 : local >= tile ? tile : local;
    }
    double f = local * m / tile - 0.5;
    if (f < 0) {
        f = wrap ? f + m : 0;
    }
    if (f > m - 1 && !wrap) {
        f = m - 1;
    }
    uint32_t i = (uint32_t) f;
    s->i0 = i < m ? i : m - 1;
    s->i1 = s->i0 + 1 < m ? s->i0 + 1 : wrap ? 0 : s->i0;
    s->t = (uint32_t) ((f - (double) i) * 65536.0);
    s->t = s->t > 65535 ? 65535 : s->t;
    return true;
}

// ---- gradients ----

// A gradient laid out for one tile size: color stops (premultiplied,
// 0..1) at positions along the gradient's parameter.
typedef struct {
    uint8_t kind, repeating;
    double dx, dy, len;         // linear: the direction and the line's length
    double w, h;                // the tile, px
    double cx, cy, rx, ry;      // radial / conic: the center; radial radii
    double from;                // conic: the start angle, turns
    uint32_t n;
    double* pos;
    double (*col)[4];
} gradient_geom;

static void stop_color(const css_value* v, const css_style* st, double* out) {
    if (v->type == CV_COLOR && v->kw == K_CURRENTCOLOR) {
        v = &st->v[P_COLOR];
    }
    double a = v->type == CV_COLOR ? v->num : 0;
    a = a < 0 ? 0 : a > 1 ? 1 : a;
    uint32_t rgb = v->type == CV_COLOR ? v->u.rgb : 0;
    out[0] = a * ((rgb >> 16) & 255) / 255.0;
    out[1] = a * ((rgb >> 8) & 255) / 255.0;
    out[2] = a * (rgb & 255) / 255.0;
    out[3] = a;
}

static double stop_pos(const css_value* v, const css_style* st, double basis) {
    if (v->type == CV_LEN) {
        return v->num + basis * v->pct / 100.0;
    }
    if (v->type == CV_CALC) {
        float fs = st->v[P_FONT_SIZE].num;
        css_len_ctx ctx = {fs, fs, fs * 1.2f, fs * 1.2f, 0, 0};
        int kind = 0;
        return css_calc_eval((const css_calc*) v->u.p, &ctx, basis, &kind);
    }
    return 0;
}

static double dmin(double a, double b) {
    return a < b ? a : b;
}

static double dmax(double a, double b) {
    return a > b ? a : b;
}

// Lays g out for a w x h px tile (CSS Images 4: gradient lines, ending
// shapes, color stop fixup), in gradient_bytes(g) bytes at mem.
static uint64_t gradient_bytes(const css_gradient* g) {
    // A hint becomes up to 9 stops: room for 9 per entry, plus the
    // specified positions and two flags per entry.
    return ((uint64_t) g->nstops * 9 * sizeof(double) * 5 + (uint64_t) g->nstops * (sizeof(double) + 2) + 7) & ~7ull;
}

static void gradient_layout(const css_gradient* g, const css_style* st, double w, double h, double* mem,
                            gradient_geom* o) {
    *o = (gradient_geom){0};
    o->kind = g->kind;
    o->repeating = g->repeating;
    o->w = w;
    o->h = h;
    double basis = 1;
    if (g->kind == CG_LINEAR) {
        if (g->to) {
            double sx = (g->to & 2) ? 1 : (g->to & 1) ? -1 : 0, sy = (g->to & 8) ? 1 : (g->to & 4) ? -1 : 0;
            if (sx != 0 && sy != 0) {
                // To a corner: perpendicular to the line through the other two.
                double nrm = css_sqrt(w * w + h * h);
                o->dx = nrm > 0 ? sx * h / nrm : 0;
                o->dy = nrm > 0 ? sy * w / nrm : 0;
            } else {
                o->dx = sx;
                o->dy = sy;
            }
        } else {
            double a = g->angle * 3.141592653589793 / 180.0;
            o->dx = css_sin(a);
            o->dy = -css_cos(a);
        }
        o->len = (o->dx < 0 ? -o->dx : o->dx) * w + (o->dy < 0 ? -o->dy : o->dy) * h;
        basis = o->len;
    } else {
        o->cx = stop_pos(&g->px, st, w);
        o->cy = stop_pos(&g->py, st, h);
    }
    if (g->kind == CG_RADIAL) {
        double l = o->cx < 0 ? -o->cx : o->cx, r = w - o->cx < 0 ? o->cx - w : w - o->cx;
        double t = o->cy < 0 ? -o->cy : o->cy, b = h - o->cy < 0 ? o->cy - h : h - o->cy;
        double near_x = dmin(l, r), near_y = dmin(t, b), far_x = dmax(l, r), far_y = dmax(t, b);
        switch (g->size) {
        case CG_CLOSEST_SIDE:
            o->rx = g->circle ? dmin(near_x, near_y) : near_x;
            o->ry = g->circle ? o->rx : near_y;
            break;
        case CG_FARTHEST_SIDE:
            o->rx = g->circle ? dmax(far_x, far_y) : far_x;
            o->ry = g->circle ? o->rx : far_y;
            break;
        case CG_CLOSEST_CORNER:
            if (g->circle) {
                // The nearest of the four corners.
                double d = 1e300;
                for (int k = 0; k < 4; k++) {
                    double ex = (k & 1) ? r : l, ey = (k & 2) ? b : t;
                    d = dmin(d, ex * ex + ey * ey);
                }
                o->rx = o->ry = css_sqrt(d);
            } else {
                o->rx = near_x * 1.4142135623730951;
                o->ry = near_y * 1.4142135623730951;
            }
            break;
        case CG_EXPLICIT:
            o->rx = stop_pos(&g->rx, st, w);
            o->ry = g->circle ? o->rx : stop_pos(&g->ry, st, h);
            break;
        default:  // farthest-corner
            if (g->circle) {
                o->rx = o->ry = css_sqrt(far_x * far_x + far_y * far_y);
            } else {
                o->rx = far_x * 1.4142135623730951;
                o->ry = far_y * 1.4142135623730951;
            }
            break;
        }
        basis = o->rx;
    }
    if (g->kind == CG_CONIC) {
        o->from = g->angle / 360.0;
        basis = 1;
    }
    uint32_t n = g->nstops;
    uint64_t cap = (uint64_t) n * 9;
    o->pos = mem;
    o->col = (double (*)[4]) (mem + cap);
    double* p = mem + cap * 5;
    bool* has = (bool*) (p + n);
    bool* is_hint = has + n;
    // Specified positions, clamped to never go back (stops and hints).
    double maxp = -1e300;
    for (uint32_t k = 0; k < n; k++) {
        const css_gstop* s = &g->stops[k];
        is_hint[k] = s->color.type == CV_NONE;
        has[k] = s->pos.type != CV_NONE;
        if (has[k]) {
            p[k] = g->kind == CG_CONIC ? (s->pos.pct / 100.0) : stop_pos(&s->pos, st, basis);
        }
    }
    if (!has[0]) {
        p[0] = 0;
        has[0] = true;
    }
    if (!has[n - 1]) {
        p[n - 1] = basis;
        has[n - 1] = true;
    }
    for (uint32_t k = 0; k < n; k++) {
        if (has[k]) {
            p[k] = p[k] < maxp ? maxp : p[k];
            maxp = p[k];
        }
    }
    // Runs of color stops without positions: evenly between their neighbors.
    for (uint32_t k = 0; k < n; k++) {
        if (has[k]) {
            continue;
        }
        uint32_t e = k;
        while (!has[e]) {
            e++;
        }
        uint32_t cnt = 0;
        for (uint32_t i = k; i < e; i++) {
            cnt += !is_hint[i];
        }
        uint32_t j = 0;
        for (uint32_t i = k; i < e; i++) {
            if (!is_hint[i]) {
                j++;
                p[i] = p[k - 1] + (p[e] - p[k - 1]) * j / (cnt + 1);
            }
        }
        k = e;
    }
    // Color stops; a hint between two of them becomes 9 stops on the
    // curve t^(ln .5 / ln H), H the hint's fraction of the segment - as
    // Blink does, so the curve is drawn linearly between those.
    uint32_t m = 0;
    for (uint32_t k = 0; k < n; k++) {
        if (!is_hint[k]) {
            o->pos[m] = p[k];
            stop_color(&g->stops[k].color, st, o->col[m]);
            m++;
            continue;
        }
        double l = p[k - 1], r = p[k + 1], h = p[k];
        double lc[4], rc[4];
        stop_color(&g->stops[k - 1].color, st, lc);
        stop_color(&g->stops[k + 1].color, st, rc);
        double seg = r - l;
        if (seg <= 0 || ((h - l) / seg > 0.4999 && (h - l) / seg < 0.5001)) {
            continue;  // no curve: linear
        }
        if (h <= l || h >= r) {
            // The hint on one end: a hard switch to the other color there.
            o->pos[m] = h;
            for (int c = 0; c < 4; c++) {
                o->col[m][c] = h <= l ? rc[c] : lc[c];
            }
            m++;
            continue;
        }
        double at[9];
        if (r - h < h - l) {
            for (int j = 0; j < 7; j++) {
                at[j] = l + (h - l) * (7 + j) / 13;
            }
            at[7] = h + (r - h) / 3;
            at[8] = h + (r - h) * 2 / 3;
        } else {
            at[0] = l + (h - l) / 3;
            at[1] = l + (h - l) * 2 / 3;
            for (int j = 0; j < 7; j++) {
                at[j + 2] = h + (r - h) * j / 13;
            }
        }
        double e = css_log(0.5) / css_log((h - l) / seg);
        for (int j = 0; j < 9; j++) {
            double f = css_pow((at[j] - l) / seg, e);
            o->pos[m] = at[j];
            for (int c = 0; c < 4; c++) {
                o->col[m][c] = lc[c] + (rc[c] - lc[c]) * f;
            }
            m++;
        }
    }
    o->n = m;
}

// The premultiplied color at (x, y) px in the tile.
static void gradient_at(const gradient_geom* g, double x, double y, double* out) {
    double t;
    if (g->kind == CG_LINEAR) {
        // From the start of the gradient line, whose center is the tile's.
        t = (x - g->w / 2) * g->dx + (y - g->h / 2) * g->dy + g->len / 2;
    } else if (g->kind == CG_RADIAL) {
        double ex = x - g->cx, ey = y - g->cy;
        if (g->rx <= 0 || g->ry <= 0) {
            t = 1e300;
        } else {
            double u = ex / g->rx, v = ey / g->ry;
            t = css_sqrt(u * u + v * v) * g->rx;
        }
    } else {
        double a = css_atan2(x - g->cx, g->cy - y) / 6.283185307179586 - g->from;
        t = a - floor_d(a);
    }
    const double* p = g->pos;
    uint32_t n = g->n;
    if (g->repeating) {
        double period = p[n - 1] - p[0];
        if (period <= 0) {
            for (int c = 0; c < 4; c++) {
                out[c] = g->col[n - 1][c];
            }
            return;
        }
        double q = (t - p[0]) / period;
        t = p[0] + (q - floor_d(q)) * period;
    }
    if (t <= p[0]) {
        for (int c = 0; c < 4; c++) {
            out[c] = g->col[0][c];
        }
        return;
    }
    if (t >= p[n - 1]) {
        for (int c = 0; c < 4; c++) {
            out[c] = g->col[n - 1][c];
        }
        return;
    }
    // The last stop at or before t.
    uint32_t lo = 0, hi = n - 1;
    while (hi - lo > 1) {
        uint32_t mid = (lo + hi) / 2;
        if (p[mid] <= t) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    double seg = p[hi] - p[lo];
    double f = seg > 0 ? (t - p[lo]) / seg : 1;
    for (int c = 0; c < 4; c++) {
        out[c] = g->col[lo][c] + (g->col[hi][c] - g->col[lo][c]) * f;
    }
}

// Composites premultiplied color pm (0..1) with coverage cov onto *d.
static void put_color(uint32_t* d, const double* pm, uint32_t cov) {
    double k = cov / 65536.0 * 255.0;
    uint32_t a = (uint32_t) (pm[3] * k + 0.5);
    if (a == 0) {
        return;
    }
    uint32_t r = (uint32_t) (pm[0] * k + 0.5) + (((*d >> 16) & 255) * (255 - a) + 127) / 255;
    uint32_t g = (uint32_t) (pm[1] * k + 0.5) + (((*d >> 8) & 255) * (255 - a) + 127) / 255;
    uint32_t b = (uint32_t) (pm[2] * k + 0.5) + ((*d & 255) * (255 - a) + 127) / 255;
    *d = 0xFF000000u | (r > 255 ? 255 : r) << 16 | (g > 255 ? 255 : g) << 8 | (b > 255 ? 255 : b);
}

// img's bilinear sample at (u, v), its own pixels (a pixel's center at
// i + 0.5), clamped at the edges: premultiplied, 0..1.
static void image_at(const layout_image* img, double u, double v, double* pm) {
    double f[2] = {u - 0.5, v - 0.5};
    uint32_t i0[2], i1[2];
    double t[2];
    uint32_t m[2] = {img->w, img->h};
    for (int a = 0; a < 2; a++) {
        double x = f[a] < 0 ? 0 : f[a] > m[a] - 1 ? m[a] - 1 : f[a];
        i0[a] = (uint32_t) x;
        i1[a] = i0[a] + 1 < m[a] ? i0[a] + 1 : i0[a];
        t[a] = x - i0[a];
    }
    uint32_t q[4] = {img->px[(uint64_t) i0[1] * img->w + i0[0]], img->px[(uint64_t) i0[1] * img->w + i1[0]],
                     img->px[(uint64_t) i1[1] * img->w + i0[0]], img->px[(uint64_t) i1[1] * img->w + i1[0]]};
    double wt[4] = {(1 - t[0]) * (1 - t[1]), t[0] * (1 - t[1]), (1 - t[0]) * t[1], t[0] * t[1]};
    pm[0] = pm[1] = pm[2] = pm[3] = 0;
    for (int k = 0; k < 4; k++) {
        double a = (q[k] >> 24) / 255.0;
        pm[0] += wt[k] * a * ((q[k] >> 16) & 255) / 255.0;
        pm[1] += wt[k] * a * ((q[k] >> 8) & 255) / 255.0;
        pm[2] += wt[k] * a * (q[k] & 255) / 255.0;
        pm[3] += wt[k] * a;
    }
}

// A premultiplied 0..1 color as 8-bit 0xAARRGGBB, not premultiplied.
static uint32_t unpremul(const double* pm) {
    double a = pm[3] < 0 ? 0 : pm[3] > 1 ? 1 : pm[3];
    uint32_t a8 = (uint32_t) (a * 255.0 + 0.5);
    if (a8 == 0) {
        return 0;
    }
    uint32_t out = a8 << 24;
    for (int k = 0; k < 3; k++) {
        double v = pm[k] / a * 255.0 + 0.5;
        out |= (uint32_t) (v < 0 ? 0 : v > 255 ? 255 : v) << (16 - 8 * k);
    }
    return out;
}

enum { GRADIENT_TILE_PIXELS = 1 << 20 };

// The background images of box b, last layer first: positioned against
// its border box r (whose box geometry b gives), painted within the
// layer's clip box - or within the whole canvas for the canvas background.
static void paint_bg_images(canvas* c, const lbox* b, const css_style* st, const layout_image* const* imgs,
                            lrect r, bool whole_canvas) {
    const css_value* list = &st->v[P_BACKGROUND_IMAGE];
    if (list->type != CV_LIST) {
        return;
    }
    const css_value* items = (const css_value*) list->u.p;
    for (uint32_t k = list->n; k-- > 0;) {
        const css_gradient* g = items[k].type == CV_GRADIENT ? (const css_gradient*) items[k].u.p : NULL;
        const layout_image* img = imgs && g == NULL ? imgs[k] : NULL;
        if (img == NULL && g == NULL) {
            continue;
        }
        lrect o = layer(st, P_BACKGROUND_ATTACHMENT, k)->kw == K_FIXED
                      ? (lrect){c->vx, c->vy, c->vw, c->vh}
                      : bg_box(b, r, layer(st, P_BACKGROUND_ORIGIN, k)->kw);
        lu tw, th;
        tile_size(st, k, img, o, &tw, &th);
        if (tw <= 0 || th <= 0) {
            continue;
        }
        const css_value* rep = layer(st, P_BACKGROUND_REPEAT, k);
        // Tiles under a pixel would only cost time: at least one pixel.
        if (rep->kw != K_NO_REPEAT && tw < LU_ONE) {
            tw = LU_ONE;
        }
        if (rep->n != K_NO_REPEAT && th < LU_ONE) {
            th = LU_ONE;
        }
        bg_axis ax = tile_axis(rep->kw, o.x, o.w, tw, bg_len(layer(st, P_BACKGROUND_POSITION_X, k), st, o.w - tw));
        bg_axis ay = tile_axis(rep->n, o.y, o.h, th, bg_len(layer(st, P_BACKGROUND_POSITION_Y, k), st, o.h - th));
        canvas saved = *c;
        if (!whole_canvas) {
            lrect p = bg_box(b, r, layer(st, P_BACKGROUND_CLIP, k)->kw);
            int64_t px0 = snap64(p.x), py0 = snap64(p.y);
            int64_t px1 = snap64((int64_t) p.x + p.w), py1 = snap64((int64_t) p.y + p.h);
            c->cx0 = px0 > c->cx0 ? (int32_t) px0 : c->cx0;
            c->cy0 = py0 > c->cy0 ? (int32_t) py0 : c->cy0;
            c->cx1 = px1 < c->cx1 ? (int32_t) px1 : c->cx1;
            c->cy1 = py1 < c->cy1 ? (int32_t) py1 : c->cy1;
        }
        int64_t x0 = c->cx0, x1 = c->cx1, y0 = c->cy0, y1 = c->cy1;
        if (ax.step == 0) {
            x0 = ax.p0 > x0 ? ax.p0 : x0;
            x1 = ax.p1 < x1 ? ax.p1 : x1;
        }
        if (ay.step == 0) {
            y0 = ay.p0 > y0 ? ay.p0 : y0;
            y1 = ay.p1 < y1 ? ay.p1 : y1;
        }
        // As Skia's picture shader: the tile rasterized to whole pixels,
        // then drawn like an image - unless it's too big to hold. With
        // space the pattern's cell is the tile and its gap: that's what
        // gets rasterized and repeated.
        gradient_geom gg = {0};
        layout_image tile = {0};
        bool spaced = (ax.step && ax.step != ax.tile) || (ay.step && ay.step != ay.tile);
        if (g || spaced) {
            int64_t cw = ax.step ? ax.step : tw, ch = ay.step ? ay.step : th;
            uint64_t w = ((uint64_t) cw + LU_ONE - 1) / LU_ONE, h = ((uint64_t) ch + LU_ONE - 1) / LU_ONE;
            uint64_t gb = g ? gradient_bytes(g) : 0, tb = w * h <= GRADIENT_TILE_PIXELS ? w * h * 4 : 0;
            if (x0 >= x1 || y0 >= y1 || gb + tb > 0x40000000u || !hbuf_reserve(c->scratch, (uint32_t) (gb + tb))) {
                y1 = y0;  // nothing to paint, or no memory
            } else {
                if (g) {
                    gradient_layout(g, st, (double) tw / LU_ONE, (double) th / LU_ONE, (double*) c->scratch->p, &gg);
                }
                uint32_t* px = tb ? (uint32_t*) (c->scratch->p + gb) : NULL;
                if (px) {
                    double sx = (double) cw / LU_ONE / (double) w, sy = (double) ch / LU_ONE / (double) h;
                    double tx = (double) tw / LU_ONE, ty = (double) th / LU_ONE;
                    // A raster pixel the tile's edge crosses is covered in part.
                    for (uint64_t j = 0; j < h; j++) {
                        double y = ((double) j + 0.5) * sy, cy = (ty - (double) j * sy) / sy;
                        cy = cy > 1 ? 1 : cy;
                        for (uint64_t i = 0; i < w; i++) {
                            double x = ((double) i + 0.5) * sx, cx = (tx - (double) i * sx) / sx, pm[4];
                            cx = cx > 1 ? 1 : cx;
                            if (cx <= 0 || cy <= 0) {
                                px[j * w + i] = 0;  // the gap
                                continue;
                            }
                            if (g) {
                                gradient_at(&gg, x, y, pm);
                            } else {
                                image_at(img, x * img->w / tx, y * img->h / ty, pm);
                            }
                            for (int q = 0; q < 4; q++) {
                                pm[q] *= cx * cy;
                            }
                            px[j * w + i] = unpremul(pm);
                        }
                    }
                    ax.tile = ax.step ? ax.step : ax.tile;
                    ay.tile = ay.step ? ay.step : ay.tile;
                    tile = (layout_image){(uint32_t) w, (uint32_t) h, px};
                    img = &tile;
                    g = NULL;
                }
            }
        }
        // The columns' samples once per 256 columns, not per pixel.
        for (int64_t cx = x0; y0 < y1 && cx < x1; cx += 256) {
            isample xs[256];
            double xl[256];
            uint32_t xc[256];
            bool xok[256];
            int64_t cn = x1 - cx < 256 ? x1 - cx : 256;
            for (int64_t i = 0; i < cn; i++) {
                xok[i] = g ? axis_local(&ax, cx + i, &xl[i], &xc[i]) : axis_sample(&ax, cx + i, img->w, &xs[i]);
            }
            for (int64_t py = y0; py < y1; py++) {
                uint32_t* row = canvas_row(c, py) + (cx - c->ox);
                if (g) {
                    double yl;
                    uint32_t yc;
                    if (!axis_local(&ay, py, &yl, &yc)) {
                        continue;
                    }
                    for (int64_t i = 0; i < cn; i++) {
                        if (xok[i]) {
                            double pm[4];
                            gradient_at(&gg, xl[i], yl, pm);
                            put_color(&row[i], pm, (uint32_t) (((uint64_t) xc[i] * yc) >> 16));
                        }
                    }
                    continue;
                }
                isample sy;
                if (!axis_sample(&ay, py, img->h, &sy)) {
                    continue;
                }
                for (int64_t i = 0; i < cn; i++) {
                    if (xok[i]) {
                        put_sample(&row[i], img, xs[i], sy);
                    }
                }
            }
        }
        c->cx0 = saved.cx0;
        c->cy0 = saved.cy0;
        c->cx1 = saved.cx1;
        c->cy1 = saved.cy1;
    }
}

// x, y, w, h: the box, or an inline box's fragment: its background is
// positioned and clipped as if the fragments were one box laid end to
// end (box-decoration-break: slice), each fragment showing its piece.
static void paint_box_decoration(canvas* c, const lbox* b, lu x, lu y, lu w, lu h, lu slice_x, uint8_t edges) {
    if (b->flags & LBF_ANON) {
        return;
    }
    if (b->st->v[P_VISIBILITY].kw != K_VISIBLE) {
        return;
    }
    if (!(b->flags & LBF_ROOT) && !propagated_body(b)) {
        // The color fills the bottom layer's clip box.
        const css_value* img = &b->st->v[P_BACKGROUND_IMAGE];
        uint32_t layers = img->type == CV_LIST && img->n > 0 ? img->n : 1;
        lrect r = {x, y, w, h};
        canvas saved = *c;
        if (b->kind == LB_INLINE) {
            r = (lrect){x - slice_x, y, b->slice_w, h};
            int64_t fx0 = snap64(x), fx1 = snap64((int64_t) x + w);
            c->cx0 = fx0 > c->cx0 ? (int32_t) fx0 : c->cx0;
            c->cx1 = fx1 < c->cx1 ? (int32_t) fx1 : c->cx1;
        }
        lrect cb = bg_box(b, r, layer(b->st, P_BACKGROUND_CLIP, layers - 1)->kw);
        fill_rect(c, cb.x, cb.y, cb.w, cb.h, color_of(&b->st->v[P_BACKGROUND_COLOR], b->st));
        if (c->cx0 < c->cx1 && lhas_bg_images(b->st)) {
            paint_bg_images(c, b, b->st, b->bg, r, false);
        }
        c->cx0 = saved.cx0;
        c->cx1 = saved.cx1;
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
                    uint32_t* row = canvas_row(c, py);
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
                uint32_t* d = canvas_row(c, py) + (px - c->ox);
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

// The layer box (positioned, or with opacity) that paints o's fragment in
// block blk: the nearest one ancestor-or-self within blk's lines (NULL:
// none, blk paints it).
static const lbox* frag_owner(const lbox* blk, const lbox* o) {
    const lbox* a = o->kind == LB_TEXT || o->kind == LB_BR || o->kind == LB_MARKER ? o->parent : o;
    for (uint32_t depth = 0; a && a != blk && depth <= LAYOUT_MAX_DEPTH; a = a->parent, depth++) {
        if (a->flags & (LBF_POSITIONED | LBF_OPACITY)) {
            return a;
        }
    }
    return NULL;
}

// The lines of blk; only: paint just the content positioned inline box
// `only` owns (its layer), else just what no positioned box owns.
static bool inside_box(const lbox* blk, const lbox* o, const lbox* a) {
    for (uint32_t depth = 0; o && o != blk && depth <= LAYOUT_MAX_DEPTH; o = o->parent, depth++) {
        if (o == a) {
            return true;
        }
    }
    return false;
}

static void paint_lines(layout_painter* p, canvas* c, const lbox* blk, uint32_t depth, const lbox* only) {
    bool sort = (blk->flags & LBF_POS_INSIDE) != 0;
    // `only`'s content lies from its first fragment to the end of what's
    // inside it after its last one: walk just that.
    bool past_last = false;
    for (const lfrag* f = only ? only->frags : blk->frags; f; f = f->next) {
        const lbox* o = f->box;
        if (only != NULL && past_last && !inside_box(blk, o, only)) {
            break;
        }
        past_last = past_last || (only != NULL && f == only->frags_last);
        if (sort ? frag_owner(blk, o) != only : only != NULL) {
            continue;
        }
        if (only == NULL && lfloating(o)) {
            continue;  // the float phase paints it
        }
        if ((int64_t) f->y > (int64_t) c->cy1 * LU_ONE || (int64_t) f->y + f->h + 64 * LU_ONE < (int64_t) c->cy0 * LU_ONE) {
            if (!(latomic(o) || o->kind == LB_REPLACED)) {
                continue;  // off the canvas (atomics may overflow: paint them)
            }
        }
        switch (o->kind) {
        case LB_INLINE:
            paint_box_decoration(c, o, f->x, f->y, f->w, f->h, f->slice_x, f->edges);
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

static bool layered(const lbox* b) {
    return (b->flags & (LBF_POSITIONED | LBF_ZITEM | LBF_OPACITY)) && !(b->flags & LBF_ROOT);
}

// The group alpha of an opacity box (255: none).
static uint32_t group_alpha(const lbox* b) {
    if (!(b->flags & LBF_OPACITY)) {
        return 255;
    }
    float o = b->st->v[P_OPACITY].num;
    return o <= 0 ? 0 : o >= 1 ? 255 : (uint32_t) (o * 255.0f + 0.5f);
}

// A box's own foreground: its image and outside marker.
static void paint_box_fg(layout_painter* p, canvas* c, const lbox* b) {
    if (b->kind == LB_REPLACED && b->img && b->st->v[P_VISIBILITY].kw == K_VISIBLE) {
        draw_image(c, b->img, b->x + b->b[3] + b->p[3], b->y + b->b[0] + b->p[0],
                   b->w - b->b[1] - b->b[3] - b->p[1] - b->p[3], b->h - b->b[0] - b->b[2] - b->p[0] - b->p[2]);
    }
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
}

static void clip_to(canvas* c, const lbox* b) {
    int32_t x0 = snap(b->x + b->b[3]), y0 = snap(b->y + b->b[0]);
    int32_t x1 = snap(b->x + b->w - b->b[1]), y1 = snap(b->y + b->h - b->b[2]);
    c->cx0 = x0 > c->cx0 ? x0 : c->cx0;
    c->cy0 = y0 > c->cy0 ? y0 : c->cy0;
    c->cx1 = x1 < c->cx1 ? x1 : c->cx1;
    c->cy1 = y1 < c->cy1 ? y1 : c->cy1;
}

static void paint_stack(layout_painter* p, canvas* c, const lbox* s, uint32_t depth);

// The phases of a box's content (CSS 2 Appendix E steps 4, 5 and 7):
// the in-flow block-level descendants' backgrounds and borders, then the
// floats, then the foreground - lines, images, markers. A float or an
// inline-block paints all three itself, atomically (paint_box); positioned
// descendants are left to the stacking context's layers.
enum { PH_BG, PH_FLOAT, PH_FG };

typedef struct {
    const lbox* box;
    int32_t z;  // a layer: z-index; a flex item: order
} layer_ref;

static void sort_layers(layer_ref* a, layer_ref* tmp, uint32_t n);

// A flex container's items paint atomically, like inline-blocks, in
// order-modified document order (CSS Flexbox 5.4).
static void paint_flex_items(layout_painter* p, canvas* c, const lbox* b, uint32_t depth) {
    bool ordered = true;
    int32_t prev = INT32_MIN;
    for (const lbox* k = b->first; k && ordered; k = k->next) {
        if (!layered(k) && !(k->flags & LBF_ANON)) {
            int32_t o = (int32_t) k->st->v[P_ORDER].num;
            ordered = o >= prev;
            prev = o;
        }
    }
    if (ordered) {
        for (const lbox* k = b->first; k; k = k->next) {
            if (!layered(k)) {
                paint_box(p, c, k, depth + 1);
            }
        }
        return;
    }
    uint32_t base = p->layers.len, n = 0;
    for (const lbox* k = b->first; k; k = k->next) {
        if (!layered(k)) {
            layer_ref r = {k, (k->flags & LBF_ANON) ? 0 : (int32_t) k->st->v[P_ORDER].num};
            if (!hbuf_push(&p->layers, &r, sizeof r)) {
                p->layers.len = base;
                return;
            }
            n++;
        }
    }
    if (n > 1 && hbuf_reserve(&p->layers, n * (uint32_t) sizeof(layer_ref))) {
        layer_ref* a = (layer_ref*) (p->layers.p + base);
        sort_layers(a, a + n, n);
    }
    for (uint32_t k = 0; k < n; k++) {
        paint_box(p, c, ((layer_ref*) (p->layers.p + base))[k].box, depth + 1);
    }
    p->layers.len = base;
}

static void paint_phase(layout_painter* p, canvas* c, const lbox* b, int phase, uint32_t depth) {
    if (depth > LAYOUT_MAX_DEPTH + 8) {
        return;
    }
    canvas saved = *c;
    if (b->flags & LBF_CLIP) {
        clip_to(c, b);
    }
    if (c->cx0 < c->cx1 && c->cy0 < c->cy1) {
        if (b->flags & LBF_INLINE_CHILDREN) {
            if (phase == PH_FG) {
                paint_lines(p, c, b, depth, NULL);
            } else if (phase == PH_FLOAT && (b->flags & LBF_FLOAT_INSIDE)) {
                for (const lfrag* f = b->frags; f; f = f->next) {
                    if (lfloating(f->box) && frag_owner(b, f->box) == NULL) {
                        paint_box(p, c, f->box, depth + 1);
                    }
                }
            }
        } else if (b->flags & LBF_FLEX) {
            if (phase == PH_FG) {
                paint_flex_items(p, c, b, depth);
            }
        } else {
            for (const lbox* k = b->first; k; k = k->next) {
                if (layered(k)) {
                    continue;
                }
                if (lfloating(k)) {
                    if (phase == PH_FLOAT) {
                        paint_box(p, c, k, depth + 1);
                    }
                    continue;
                }
                if (phase == PH_BG) {
                    paint_box_decoration(c, k, k->x, k->y, k->w, k->h, 0, LFRAG_START | LFRAG_END);
                } else if (phase == PH_FG) {
                    paint_box_fg(p, c, k);
                }
                paint_phase(p, c, k, phase, depth + 1);
            }
        }
    }
    c->cx0 = saved.cx0;
    c->cy0 = saved.cy0;
    c->cx1 = saved.cx1;
    c->cy1 = saved.cy1;
}

static void paint_box_content(layout_painter* p, canvas* c, const lbox* b, uint32_t depth) {
    paint_phase(p, c, b, PH_BG, depth);
    paint_phase(p, c, b, PH_FLOAT, depth);
    paint_box_fg(p, c, b);
    paint_phase(p, c, b, PH_FG, depth);
}

// A box painted atomically: its own background and borders, then its
// content's phases.
static void paint_box(layout_painter* p, canvas* c, const lbox* b, uint32_t depth) {
    if (depth > LAYOUT_MAX_DEPTH + 8) {
        return;
    }
    paint_box_decoration(c, b, b->x, b->y, b->w, b->h, 0, LFRAG_START | LFRAG_END);
    paint_box_content(p, c, b, depth);
}

// ---- stacking contexts (CSS 2 Appendix E) ----

// The positioned descendants of s that its stacking context paints, in
// tree order: through boxes of z-index auto, not into stacking contexts.
static void collect_layers(layout_painter* p, const lbox* b, uint32_t depth) {
    if (depth > LAYOUT_MAX_DEPTH + 8) {
        return;
    }
    for (const lbox* k = b->first; k; k = k->next) {
        if (layered(k)) {
            layer_ref r = {k, k->z};
            hbuf_push(&p->layers, &r, sizeof r);
        }
        if (k->first && !(layered(k) && (k->flags & LBF_STACK))) {
            collect_layers(p, k, depth + 1);
        }
    }
}

// A stable sort by z (bottom-up merge sort; tmp holds n entries).
static void sort_layers(layer_ref* a, layer_ref* tmp, uint32_t n) {
    for (uint32_t w = 1; w < n; w *= 2) {
        for (uint32_t lo = 0; lo < n; lo += 2 * w) {
            uint32_t mid = lo + w < n ? lo + w : n, hi = lo + 2 * w < n ? lo + 2 * w : n;
            uint32_t i = lo, j = mid, k = lo;
            while (i < mid && j < hi) {
                tmp[k++] = a[j].z < a[i].z ? a[j++] : a[i++];
            }
            while (i < mid) {
                tmp[k++] = a[i++];
            }
            while (j < hi) {
                tmp[k++] = a[j++];
            }
        }
        for (uint32_t k = 0; k < n; k++) {
            a[k] = tmp[k];
        }
    }
}

// The clip a positioned box's layer starts from: the overflow clips of
// the ancestors on its containing block chain (an absolute box escapes
// those between it and its containing block, a fixed one all of them).
static void layer_clip(canvas* c, const lbox* b) {
    c->cx0 = c->bx0;
    c->cy0 = c->by0;
    c->cx1 = c->bx1;
    c->cy1 = c->by1;
    const lbox* cb = NULL;  // clips apply again from this ancestor up
    bool skipping = false;
    const lbox* k = b;
    for (uint32_t depth = 0; k && depth <= LAYOUT_MAX_DEPTH + 8; depth++) {
        if (loof(k)) {
            if (k->st->v[P_POSITION].kw == K_FIXED) {
                return;
            }
            for (cb = k->parent; cb && !(cb->flags & LBF_POSITIONED); cb = cb->parent) {
            }
            if (cb == NULL) {
                return;  // the initial containing block
            }
            skipping = true;
        }
        const lbox* a = k->parent;
        if (a == NULL) {
            return;
        }
        if (skipping && a == cb) {
            skipping = false;
        }
        if (!skipping && (a->flags & LBF_CLIP)) {
            clip_to(c, a);
        }
        k = a;
    }
}

static bool in_fixed(const lbox* b) {
    for (uint32_t depth = 0; b && depth <= LAYOUT_MAX_DEPTH + 8; b = b->parent, depth++) {
        if (loof(b) && b->st->v[P_POSITION].kw == K_FIXED) {
            return true;
        }
    }
    return false;
}

static const lbox* inline_container(const lbox* b) {
    while (b && !(b->flags & LBF_INLINE_CHILDREN)) {
        b = b->parent;
    }
    return b;
}

static void paint_layer(layout_painter* p, canvas* c, const lbox* k, uint32_t depth) {
    canvas saved = *c;
    // A fixed box was laid out at scroll 0; the viewport has scrolled
    // since: the canvas shows its coordinates shifted up by the scroll.
    int32_t d = (in_fixed(k) ? c->scroll : 0) - c->shift;
    c->oy -= d;
    c->by0 -= d;
    c->by1 -= d;
    c->shift += d;
    layer_clip(c, k);
    uint32_t a = group_alpha(k);
    bool group = a < 255 && c->cx0 < c->cx1 && c->cy0 < c->cy1 && a > 0 && group_begin(c, a);
    if (c->cx0 < c->cx1 && c->cy0 < c->cy1 && a > 0) {
        if (k->flags & LBF_STACK) {
            paint_stack(p, c, k, depth + 1);
        } else if (k->kind == LB_INLINE) {
            const lbox* blk = inline_container(k);
            if (blk) {
                paint_lines(p, c, blk, depth, k);
            }
        } else {
            paint_box(p, c, k, depth + 1);
        }
    }
    if (group) {
        group_end(c);
    }
    *c = saved;
}

// A stacking context: its own box, the layers below 0, its content, then
// the layers at 0 (z-index auto included, in tree order) and above.
static void paint_stack(layout_painter* p, canvas* c, const lbox* s, uint32_t depth) {
    if (depth > LAYOUT_MAX_DEPTH + 8) {
        return;
    }
    uint32_t base = p->layers.len;
    collect_layers(p, s, 0);
    uint32_t n = (p->layers.len - base) / (uint32_t) sizeof(layer_ref);
    if (n > 1 && hbuf_reserve(&p->layers, n * (uint32_t) sizeof(layer_ref))) {
        layer_ref* a = (layer_ref*) (p->layers.p + base);
        sort_layers(a, a + n, n);
    }
    p->layers.len = base + n * (uint32_t) sizeof(layer_ref);
    uint32_t k = 0;
    if (s->kind == LB_INLINE) {
        for (; k < n && ((layer_ref*) (p->layers.p + base))[k].z < 0; k++) {
            paint_layer(p, c, ((layer_ref*) (p->layers.p + base))[k].box, depth);
        }
        const lbox* blk = inline_container(s);
        if (blk) {
            paint_lines(p, c, blk, depth, s);
        }
    } else {
        paint_box_decoration(c, s, s->x, s->y, s->w, s->h, 0, LFRAG_START | LFRAG_END);
        for (; k < n && ((layer_ref*) (p->layers.p + base))[k].z < 0; k++) {
            paint_layer(p, c, ((layer_ref*) (p->layers.p + base))[k].box, depth);
        }
        paint_box_content(p, c, s, depth);
    }
    for (; k < n; k++) {
        paint_layer(p, c, ((layer_ref*) (p->layers.p + base))[k].box, depth);
    }
    p->layers.len = base;
}

void layout_paint(layout_painter* p, const layout_tree* t, uint32_t* px, uint32_t w, uint32_t h, int32_t doc_x,
                  int32_t doc_y, int32_t scroll_y) {
    canvas c = {px,
                (int32_t) w,
                (int32_t) h,
                doc_x,
                doc_y,
                doc_x,
                doc_y,
                doc_x + (int32_t) w,
                doc_y + (int32_t) h,
                0,
                (lu) scroll_y * LU_ONE,
                (lu) t->vw * LU_ONE,
                (lu) t->vh * LU_ONE,
                &p->scratch,
                doc_x,
                doc_y,
                doc_x + (int32_t) w,
                doc_y + (int32_t) h,
                scroll_y,
                0,
                p};
    uint32_t bg = 0xFF000000u | (t->root_bg & 0xFFFFFF);
    if ((t->root_bg >> 24) != 255) {
        bg = blend(0xFFFFFFFFu, t->root_bg, 255);
    }
    for (uint64_t k = 0; k < (uint64_t) w * h; k++) {
        px[k] = bg;
    }
    // The canvas background's images: positioned against the root
    // element's box, over the whole canvas.
    const lbox* html = t->root ? t->root->first : NULL;
    if (t->bg_box && html && (html->flags & LBF_ROOT) && t->bg_box->st->v[P_VISIBILITY].kw == K_VISIBLE) {
        paint_bg_images(&c, html, t->bg_box->st, t->bg_box->bg,
                        (lrect){html->x, html->y, html->w, html->h}, true);
    }
    if (html) {
        p->layers.len = 0;
        p->ngroups = 0;
        uint32_t a = group_alpha(html);  // the root's opacity: everything but the canvas background
        bool group = a < 255 && a > 0 && group_begin(&c, a);
        if (a > 0) {
            paint_stack(p, &c, html, 0);  // the initial containing block paints nothing
        }
        if (group) {
            group_end(&c);
        }
    }
}
