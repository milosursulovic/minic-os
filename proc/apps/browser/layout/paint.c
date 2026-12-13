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
        uint32_t* row = c->px + (py - c->oy) * c->w;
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
static void tile_size(const css_style* st, uint32_t k, const layout_image* img, lrect o, lu* tw, lu* th) {
    int64_t iw = (int64_t) img->w * LU_ONE, ih = (int64_t) img->h * LU_ONE;
    const css_value* sz = layer(st, P_BACKGROUND_SIZE, k);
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
        h = (lu) ((int64_t) w * ih / iw);
    } else if (wa) {
        w = (lu) ((int64_t) h * iw / ih);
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

// The background images of box b, last layer first: positioned against
// its border box r (whose box geometry b gives), painted within the
// layer's clip box - or within the whole canvas for the canvas background.
static void paint_bg_images(canvas* c, const lbox* b, const css_style* st, const layout_image* const* imgs,
                            uint32_t n, lrect r, bool whole_canvas) {
    for (uint32_t k = n; k-- > 0;) {
        const layout_image* img = imgs[k];
        if (img == NULL) {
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
        // The columns' samples once per 256 columns, not per pixel.
        for (int64_t cx = x0; y0 < y1 && cx < x1; cx += 256) {
            isample xs[256];
            bool xok[256];
            int64_t cn = x1 - cx < 256 ? x1 - cx : 256;
            for (int64_t i = 0; i < cn; i++) {
                xok[i] = axis_sample(&ax, cx + i, img->w, &xs[i]);
            }
            for (int64_t py = y0; py < y1; py++) {
                isample sy;
                if (!axis_sample(&ay, py, img->h, &sy)) {
                    continue;
                }
                uint32_t* row = c->px + (py - c->oy) * c->w + (cx - c->ox);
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

static void paint_box_decoration(canvas* c, const lbox* b, lu x, lu y, lu w, lu h, uint8_t edges) {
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
        lrect cb = bg_box(b, r, layer(b->st, P_BACKGROUND_CLIP, layers - 1)->kw);
        fill_rect(c, cb.x, cb.y, cb.w, cb.h, color_of(&b->st->v[P_BACKGROUND_COLOR], b->st));
        if (b->bg) {
            paint_bg_images(c, b, b->st, b->bg, b->nbg, r, false);
        }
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
                (lu) t->vh * LU_ONE};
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
        paint_bg_images(&c, html, t->bg_box->st, t->bg_box->bg, t->bg_box->nbg,
                        (lrect){html->x, html->y, html->w, html->h}, true);
    }
    if (t->root) {
        paint_box(p, &c, t->root, 0);
    }
}
