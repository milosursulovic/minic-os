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

// An opacity group being painted (CSS Color 4 opacity) is a transparent
// layer, as Chrome's saveLayerAlpha: the first time something inside it
// writes a canvas row, the row gets a record in the painter's layer stack
// - the row, the level that owned the row before (0: the canvas, k: the
// k-th open group) and its record, then the pixels, premultiplied and
// transparent to start with - and everything inside paints into that.
// At the end each record is composited onto the row's previous owner with
// Skia's SkBlendARGB32; a row the enclosing group hasn't touched yet keeps
// the record, scaled, as that group's. So a group's records always follow
// those of the groups around it. A group whose only drawing is one solid
// fill is folded, as cc does with a SaveLayerAlpha holding a single draw:
// the fill is drawn with its color's alpha times the opacity instead.
// GROUP_MAX levels deep and LAYER_BYTES of rows at most - past that a
// group paints as if opaque. A row handed up through many levels is scaled
// at each; once LAYER_WORK pixels have been composited in a paint, records
// are handed up unscaled (deep groups look less transparent), so the work
// stays bounded.
#define GROUP_MAX 1024
#define LAYER_BYTES (48u << 20)
#define LAYER_WORK (32u << 20)
#define LAYER_HDR 12
typedef struct {
    uint32_t alpha;  // 1..254
    float op;        // the opacity
    uint32_t start;  // its first record in layer
    uint32_t ops;    // draws inside it (a nested group is one)
    uint32_t col;    // the color of its only draw if that is a solid fill, else 0
} opgroup;

// Effect layers (transform, filter) nest at most EFFECT_DEPTH deep and one
// holds at most EFFECT_PIXELS; past that a box paints untransformed and
// unfiltered. A layer's pixels stay allocated for the next one at its depth
// (one mapping per layer would be a syscall per transformed box per frame)
// unless they were more than EFFECT_KEEP bytes.
#define EFFECT_DEPTH 16
#define EFFECT_PIXELS (16u << 20)
#define EFFECT_KEEP (4u << 20)

struct layout_painter {
    opgroup groups[GROUP_MAX];
    uint32_t ngroups;
    uint32_t gbase;       // groups below this one belong to canvases an effect layer is painted over
    uint32_t effects;     // effect layers being painted (nested)
    hbuf ebuf[EFFECT_DEPTH];  // their pixels, by depth
    uint32_t op_nest;     // inside a draw made of several fills (a uniform border)
    hbuf layer;           // the open groups' row records
    uint32_t* row_lvl;    // per canvas row: the level owning it
    uint32_t* row_off;    // and its record in layer
    uint32_t rows_h;
    uint64_t work;        // pixels composited by group_end in this paint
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
    hbuf_free(&p->layer);
    for (int i = 0; i < EFFECT_DEPTH; i++) {
        hbuf_free(&p->ebuf[i]);
    }
    if (p->row_lvl) {
        html_pages_free(p->row_lvl, p->rows_h * (uint32_t) sizeof(uint32_t));
    }
    if (p->row_off) {
        html_pages_free(p->row_off, p->rows_h * (uint32_t) sizeof(uint32_t));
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

// A row record's pixels.
static uint32_t* layer_px(layout_painter* p, uint32_t off) {
    return (uint32_t*) (p->layer.p + off + LAYER_HDR);
}

// The pixels of document row py (inside the canvas) about to be written:
// the innermost open group's record of it, made on the first write.
static uint32_t* canvas_row(canvas* c, int64_t py) {
    int64_t row = py - c->oy;
    layout_painter* p = c->gp;
    if (p == NULL || p->ngroups == p->gbase) {
        return c->px + row * c->w;
    }
    uint32_t top = p->ngroups - p->gbase;
    uint32_t lvl = p->row_lvl[row];
    if (lvl != top) {
        uint32_t rec = LAYER_HDR + (uint32_t) c->w * 4;
        if (p->layer.len + rec <= LAYER_BYTES && hbuf_reserve(&p->layer, rec)) {
            uint32_t off = p->layer.len;
            uint32_t* h = (uint32_t*) (p->layer.p + off);
            h[0] = (uint32_t) row;
            h[1] = lvl;
            h[2] = p->row_off[row];
            uint32_t* d = h + 3;
            for (int32_t x = 0; x < c->w; x++) {
                d[x] = 0;
            }
            p->layer.len += rec;
            p->row_lvl[row] = lvl = top;
            p->row_off[row] = off;
        }
        // Out of memory: the group paints into the row's owner, opaque.
    }
    return lvl == 0 ? c->px + row * c->w : layer_px(p, p->row_off[row]);
}

// One draw into the innermost open group (for folding): col is its color
// if it is a solid fill, else 0.
static void group_op(canvas* c, uint32_t col) {
    layout_painter* p = c->gp;
    if (p == NULL || p->ngroups == p->gbase || p->op_nest) {
        return;
    }
    opgroup* g = &p->groups[p->ngroups - 1];
    g->col = ++g->ops == 1 ? col : 0;
}

// Opens a group with alpha a (1..254), opacity op; false: too deep or no
// memory, paint it as if opaque.
static bool group_begin(canvas* c, uint32_t a, float op) {
    layout_painter* p = c->gp;
    if (p == NULL || p->ngroups >= GROUP_MAX) {
        return false;
    }
    if (p->rows_h != (uint32_t) c->h) {  // no group is open: every row is the canvas's
        if (p->row_lvl) {
            html_pages_free(p->row_lvl, p->rows_h * (uint32_t) sizeof(uint32_t));
        }
        if (p->row_off) {
            html_pages_free(p->row_off, p->rows_h * (uint32_t) sizeof(uint32_t));
        }
        p->rows_h = 0;
        p->row_lvl = (uint32_t*) html_pages_alloc((uint32_t) c->h * (uint32_t) sizeof(uint32_t));
        p->row_off = (uint32_t*) html_pages_alloc((uint32_t) c->h * (uint32_t) sizeof(uint32_t));
        if (p->row_lvl == NULL || p->row_off == NULL) {
            return false;
        }
        p->rows_h = (uint32_t) c->h;
        for (uint32_t r = 0; r < p->rows_h; r++) {
            p->row_lvl[r] = 0;
            p->row_off[r] = 0;
        }
    }
    group_op(c, 0);
    opgroup* g = &p->groups[p->ngroups++];
    g->alpha = a;
    g->op = op;
    g->start = p->layer.len;
    g->ops = 0;
    g->col = 0;
    return true;
}

// Skia's SkBlendARGB32: premultiplied src drawn with alpha s - 1 over dst.
static uint32_t blend_layer(uint32_t src, uint32_t dst, uint32_t s) {
    uint32_t ds = 0xFFFF - (src >> 24) * s;
    ds = (ds + (ds >> 8)) >> 8;
    uint32_t out = 0;
    for (int sh = 0; sh < 32; sh += 8) {
        uint32_t v = (((src >> sh) & 255) * s + ((dst >> sh) & 255) * ds) >> 8;
        out |= (v > 255 ? 255 : v) << sh;
    }
    return out;
}

// A solid color with alpha a (0..255) over premultiplied dst, as Skia's
// SkBlitRow::Color32: the premultiplied color plus dst * (256 - a) / 256.
static uint32_t over_solid(uint32_t dst, uint32_t rgb, uint32_t a) {
    if (a >= 255) {
        return 0xFF000000u | (rgb & 0xFFFFFF);
    }
    uint32_t inv = 256 - a;
    uint32_t out = (a + (((dst >> 24) * inv) >> 8)) << 24;
    for (int sh = 0; sh < 24; sh += 8) {
        out |= ((((rgb >> sh) & 255) * a + 127) / 255 + ((((dst >> sh) & 255) * inv) >> 8)) << sh;
    }
    return out;
}

// Closes the innermost group: each of its records is composited onto the
// row's previous owner, or becomes the enclosing group's.
static void group_end(canvas* c) {
    layout_painter* p = c->gp;
    opgroup* g = &p->groups[--p->ngroups];
    uint32_t parent = p->ngroups - p->gbase;
    uint32_t rec = LAYER_HDR + (uint32_t) c->w * 4;
    uint32_t s = g->alpha + 1;
    bool fold = g->ops == 1 && g->col != 0;
    // cc multiplies the draw's alpha by the opacity, as floats.
    uint32_t fa = (uint32_t) ((float) (g->col >> 24) / 255.0f * g->op * 255.0f + 0.5f);
    uint32_t keep = g->start;
    for (uint32_t off = g->start; off + rec <= p->layer.len; off += rec) {
        uint32_t* h = (uint32_t*) (p->layer.p + off);
        uint32_t row = h[0], prev = h[1], prev_off = h[2];
        uint32_t* src = h + 3;
        if (prev != parent) {
            // The enclosing group hasn't touched this row: the record,
            // composited onto transparent, becomes its.
            for (int32_t x = 0; p->work < LAYER_WORK && x < c->w; x++) {
                if (src[x]) {
                    src[x] = fold ? over_solid(0, g->col, fa) : blend_layer(src[x], 0, s);
                }
            }
            p->work += (uint32_t) c->w;
            if (keep != off) {
                uint32_t* d = (uint32_t*) (p->layer.p + keep);
                for (uint32_t k = 0; k < rec / 4; k++) {
                    d[k] = h[k];
                }
            }
            p->row_lvl[row] = parent;
            p->row_off[row] = keep;
            keep += rec;
            continue;
        }
        uint32_t* dst = parent == 0 ? c->px + (int64_t) row * c->w : layer_px(p, prev_off);
        for (int32_t x = 0; x < c->w; x++) {
            if (src[x]) {
                dst[x] = fold ? over_solid(dst[x], g->col, fa) : blend_layer(src[x], dst[x], s);
            }
        }
        p->row_lvl[row] = prev;
        p->row_off[row] = prev_off;
    }
    p->layer.len = keep;
}

static int32_t snap(lu v) {
    return (int32_t) ((v + LU_ONE / 2) >> 6);
}

// argb with coverage cov (0..255) over premultiplied dst; fully covered,
// Skia's solid color blit.
static uint32_t blend(uint32_t dst, uint32_t argb, uint32_t cov) {
    uint32_t a = ((argb >> 24) * cov + 127) / 255;
    if (a == 0) {
        return dst;
    }
    if (cov == 255 || a >= 255) {
        return over_solid(dst, argb, a);
    }
    uint32_t out = (a + ((dst >> 24) * (255 - a) + 127) / 255) << 24;
    for (int sh = 0; sh < 24; sh += 8) {
        out |= ((((argb >> sh) & 255) * a + ((dst >> sh) & 255) * (255 - a) + 127) / 255) << sh;
    }
    return out;
}

// Coordinates are 64-bit: x + width of a huge box must not wrap.
static void fill_px(canvas* c, int64_t x0, int64_t y0, int64_t x1, int64_t y1, uint32_t argb) {
    if ((argb >> 24) == 0) {
        return;
    }
    group_op(c, argb);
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

static void border_band(canvas* c, uint16_t style, uint32_t col, int s, int64_t ax0, int64_t ay0, int64_t ax1,
                        int64_t ay1, int64_t bw);

// One border side as a band of the box (top, right, bottom, left).
static void border_side(canvas* c, const lbox* b, int s, int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
    int32_t bw = snap(b->b[s]);
    if (bw <= 0) {
        return;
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
    border_band(c, b->st->v[P_BORDER_TOP_STYLE + s].kw, color_of(&b->st->v[P_BORDER_TOP_COLOR + s], b->st), s, ax0,
                ay0, ax1, ay1, bw);
}

// The band (ax0, ay0)-(ax1, ay1) of border side s, bw px thick, in a style.
static void border_band(canvas* c, uint16_t style, uint32_t col, int s, int64_t ax0, int64_t ay0, int64_t ax1,
                        int64_t ay1, int64_t bw) {
    if (style == K_INSET || style == K_GROOVE) {
        col = shade(col, s == 0 || s == 3);
    } else if (style == K_OUTSET || style == K_RIDGE) {
        col = shade(col, s == 1 || s == 2);
    }
    if (bw <= 0 || style == K_NONE || style == K_HIDDEN) {
        return;
    }
    bool horizontal = s == 0 || s == 2;
    if (style == K_DOUBLE && bw >= 3) {
        int64_t third = (bw + 1) / 3;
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
    uint32_t oa = a + ((*d >> 24) * (255 - a) + 127) / 255;
    *d = oa << 24 | (rr > 255 ? 255 : rr) << 16 | (gg > 255 ? 255 : gg) << 8 | (bb > 255 ? 255 : bb);
}

// Draws img scaled to the document rectangle (x, y, w, h), snapped to
// pixels; an image drawn at its own size is copied pixel for pixel.
// As Skia does it: every source pixel is premultiplied to 8 bits, those
// are interpolated (so a transparent pixel's meaningless color never
// bleeds into its neighbors) and rounded, then composited source-over:
// out = src + dst * (255 - a) / 255, each term rounded.
static void draw_image(canvas* c, const layout_image* img, lu x, lu y, lu w, lu h) {
    group_op(c, 0);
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
    uint32_t oa = a + ((*d >> 24) * (255 - a) + 127) / 255;
    *d = (oa > 255 ? 255 : oa) << 24 | (r > 255 ? 255 : r) << 16 | (g > 255 ? 255 : g) << 8 | (b > 255 ? 255 : b);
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
        group_op(c, 0);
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
// A table row's or section's background shows only under its cells (CSS
// 2.1 17.5.1), positioned against the row or section: painted clipped to
// each cell's border box.
static void paint_bg(canvas* c, const lbox* b, lrect r, lu slice_x);

static void paint_bg_cell(canvas* c, const lbox* b, const lbox* cell, lrect r) {
    canvas saved = *c;
    // With collapsing borders, the cell's padding box: the borders are the
    // table's.
    lu in[4] = {0, 0, 0, 0};
    for (int s = 0; cell->cb && s < 4; s++) {
        in[s] = cell->b[s];
    }
    int64_t x0 = snap64((int64_t) cell->x + in[3]), y0 = snap64((int64_t) cell->y + in[0]);
    int64_t x1 = snap64((int64_t) cell->x + cell->w - in[1]), y1 = snap64((int64_t) cell->y + cell->h - in[2]);
    c->cx0 = x0 > c->cx0 ? (int32_t) x0 : c->cx0;
    c->cy0 = y0 > c->cy0 ? (int32_t) y0 : c->cy0;
    c->cx1 = x1 < c->cx1 ? (int32_t) x1 : c->cx1;
    c->cy1 = y1 < c->cy1 ? (int32_t) y1 : c->cy1;
    if (c->cx0 < c->cx1 && c->cy0 < c->cy1) {
        paint_bg(c, b, r, 0);
    }
    c->cx0 = saved.cx0;
    c->cy0 = saved.cy0;
    c->cx1 = saved.cx1;
    c->cy1 = saved.cy1;
}

// One cell's collapsed borders: its top and left ones, and its right and
// bottom ones at the table's edges (inside, each is the next cell's top or
// left). Each is the full width of the winning border, centered on the grid
// line; a junction goes to the wider of the horizontal and the vertical
// border meeting there (the horizontal one when they are as wide).
static void collapsed_cell(canvas* c, const lbox* cell) {
    const lcborder* cb = cell->cb;
    int64_t bx0 = (int64_t) cell->x + cell->b[3], by0 = (int64_t) cell->y + cell->b[0];  // the grid lines
    int64_t bx1 = (int64_t) cell->x + cell->w - cell->b[1], by1 = (int64_t) cell->y + cell->h - cell->b[2];
    int64_t hx0 = snap64(bx0 - (cb->w[0] >= cb->w[3] ? cb->w[3] : 0));
    int64_t hx1 = snap64(bx1 + (cb->w[0] >= cb->w[1] ? cb->w[1] : 0));
    int64_t bhx0 = snap64(bx0 - (cb->w[2] >= cb->w[3] ? cb->w[3] : 0));
    int64_t bhx1 = snap64(bx1 + (cb->w[2] >= cb->w[1] ? cb->w[1] : 0));
    for (int s = 0; s < 4; s++) {
        if ((s == 1 && !(cb->edges & LCB_RIGHT_EDGE)) || (s == 2 && !(cb->edges & LCB_BOTTOM_EDGE))
            || cb->w[s] <= 0) {
            continue;
        }
        int64_t ax0, ay0, ax1, ay1;
        if (s == 0) {
            ax0 = hx0, ax1 = hx1, ay0 = snap64(by0 - cb->w[0]), ay1 = snap64(by0);
        } else if (s == 2) {
            ax0 = bhx0, ax1 = bhx1, ay0 = snap64(by1), ay1 = snap64(by1 + cb->w[2]);
        } else {
            // Up into the junction above when wider than the top border,
            // down into the one below when wider than the bottom one.
            ay0 = snap64(by0 - (cb->w[s] > cb->w[0] ? cb->w[0] : 0));
            ay1 = snap64(by1 + (cb->w[s] > cb->w[2] ? cb->w[2] : 0));
            if (s == 3) {
                ax0 = snap64(bx0 - cb->w[3]), ax1 = snap64(bx0);
            } else {
                ax0 = snap64(bx1), ax1 = snap64(bx1 + cb->w[1]);
            }
        }
        const css_style* st = cb->st[s];
        border_band(c, st->v[P_BORDER_TOP_STYLE + cb->side[s]].kw,
                    color_of(&st->v[P_BORDER_TOP_COLOR + cb->side[s]], st), s, ax0, ay0, ax1, ay1,
                    s == 0 || s == 2 ? ay1 - ay0 : ax1 - ax0);
    }
}

// A table's collapsed borders, after its background: the cells' and its
// own, resolved (table.c). Cells and rows with opacity don't fade them.
static void paint_collapsed(canvas* c, const lbox* t) {
    for (const lbox* g = t->first; g; g = g->next) {
        const lbox* row = g->kind == LB_TGROUP ? g->first : g->kind == LB_TROW ? g : NULL;
        for (; row; row = g->kind == LB_TGROUP ? row->next : NULL) {
            for (const lbox* cell = row->first; cell; cell = cell->next) {
                if (cell->cb && cell->st->v[P_VISIBILITY].kw == K_VISIBLE) {
                    collapsed_cell(c, cell);
                }
            }
        }
    }
}

// The background of b, whose box is r (an inline box: the fragment).
static void paint_bg(canvas* c, const lbox* b, lrect r, lu slice_x) {
    // The color fills the bottom layer's clip box.
    const css_value* img = &b->st->v[P_BACKGROUND_IMAGE];
    uint32_t layers = img->type == CV_LIST && img->n > 0 ? img->n : 1;
    canvas saved = *c;
    if (b->kind == LB_INLINE) {
        int64_t fx0 = snap64(r.x), fx1 = snap64((int64_t) r.x + r.w);
        r = (lrect){r.x - slice_x, r.y, b->slice_w, r.h};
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

static void paint_box_decoration(canvas* c, const lbox* b, lu x, lu y, lu w, lu h, lu slice_x, uint8_t edges) {
    if (b->flags & LBF_ANON) {
        return;
    }
    if (b->st->v[P_VISIBILITY].kw != K_VISIBLE) {
        return;
    }
    if (b->kind == LB_TROW || b->kind == LB_TGROUP) {
        if ((color_of(&b->st->v[P_BACKGROUND_COLOR], b->st) >> 24) != 0 || lhas_bg_images(b->st)) {
            for (const lbox* k = b->first; k; k = k->next) {
                if (k->kind == LB_TCELL) {
                    // A cell spanning rows shows its row's background all
                    // the way down.
                    lu bottom = k->y + k->h > y + h ? k->y + k->h : y + h;
                    paint_bg_cell(c, b, k, (lrect){x, y, w, bottom - y});
                }
                for (const lbox* cell = k->kind == LB_TROW ? k->first : NULL; cell; cell = cell->next) {
                    if (cell->kind == LB_TCELL) {
                        paint_bg_cell(c, b, cell, (lrect){x, y, w, h});
                    }
                }
            }
        }
    } else if (b->cb) {
        paint_bg_cell(c, b, b, (lrect){x, y, w, h});
        return;  // its borders are painted by the table
    } else if (!(b->flags & LBF_ROOT) && !propagated_body(b)) {
        paint_bg(c, b, (lrect){x, y, w, h}, slice_x);
    }
    if (b->kind == LB_TABLE && lkw(b, P_BORDER_COLLAPSE) == K_COLLAPSE) {
        paint_collapsed(c, b);
        return;
    }
    int32_t x0 = snap(x), y0 = snap(y), x1 = snap(x + w), y1 = snap(y + h);
    // Solid sides of one color are one draw (Chrome's DrawDRRect).
    uint32_t col = 0;
    bool one = true, any = false;
    for (int s = 0; s < 4 && one; s++) {
        if (snap(b->b[s]) <= 0 || (s == 3 && !(edges & LFRAG_START)) || (s == 1 && !(edges & LFRAG_END))) {
            continue;
        }
        uint32_t sc = color_of(&b->st->v[P_BORDER_TOP_COLOR + s], b->st);
        one = b->st->v[P_BORDER_TOP_STYLE + s].kw == K_SOLID && (!any || sc == col);
        col = sc;
        any = true;
    }
    if (any && one && (col >> 24) != 0 && c->gp) {
        group_op(c, col);
        c->gp->op_nest++;
    }
    for (int s = 0; s < 4; s++) {
        if ((s == 3 && !(edges & LFRAG_START)) || (s == 1 && !(edges & LFRAG_END))) {
            continue;
        }
        border_side(c, b, s, x0, y0, x1, y1);
    }
    if (any && one && (col >> 24) != 0 && c->gp) {
        c->gp->op_nest--;
    }
}

// ---- text ----

static void draw_glyphs(layout_painter* p, canvas* c, const lfont* f, const char* text, uint32_t len, lu x, lu baseline,
                        int64_t expand, uint32_t argb) {
    group_op(c, 0);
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
    group_op(c, 0);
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
        if (a->flags & (LBF_POSITIONED | LBF_OPACITY | LBF_EFFECTS)) {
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
    return (b->flags & (LBF_POSITIONED | LBF_ZITEM | LBF_OPACITY | LBF_EFFECTS)) && !(b->flags & LBF_ROOT);
}

// The group alpha of an opacity box (255: none).
static uint32_t group_alpha(const lbox* b) {
    if (!(b->flags & LBF_OPACITY)) {
        return 255;
    }
    float o = b->st->v[P_OPACITY].num;
    return o <= 0 ? 0 : o >= 1 ? 255 : (uint32_t) (o * 255.0f + 0.5f);
}

static float group_opacity(const lbox* b) {
    return b->st->v[P_OPACITY].num;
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
        } else if (b->flags & (LBF_FLEX | LBF_GRID)) {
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

// Inside a box fixed to the viewport (not held by a transformed or
// filtered ancestor).
static bool in_fixed(const lbox* b) {
    bool fixed = false;
    for (uint32_t depth = 0; b && depth <= LAYOUT_MAX_DEPTH + 8; b = b->parent, depth++) {
        if (fixed && (b->flags & LBF_EFFECTS)) {
            fixed = false;
        }
        if (loof(b) && b->st->v[P_POSITION].kw == K_FIXED) {
            fixed = true;
        }
    }
    return fixed;
}

static const lbox* inline_container(const lbox* b) {
    while (b && !(b->flags & LBF_INLINE_CHILDREN)) {
        b = b->parent;
    }
    return b;
}

// ---- effect layers: transforms and filters ----

// A transformed or filtered box is painted into a transparent layer of its
// own, in its untransformed (document) coordinates and cut to its ink
// (lbox.ink) and to what of it can reach the clip; its filters run on that,
// then it is drawn through its matrix onto the canvas - bilinear, with its
// opacity - as Skia draws a layer.

static void paint_layer_content(layout_painter* p, canvas* c, const lbox* k, uint32_t depth) {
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

// Maps (x, y) through the 3x3 homography m; false behind the viewer.
static bool map3(const double* m, double x, double y, double* ox, double* oy) {
    double w = m[6] * x + m[7] * y + m[8];
    if (!(w > 1e-9)) {
        return false;
    }
    *ox = (m[0] * x + m[1] * y + m[2]) / w;
    *oy = (m[3] * x + m[4] * y + m[5]) / w;
    return true;
}

static const css_ffn* filters_of(const lbox* k, uint32_t* n) {
    const css_value* v = &k->st->v[P_FILTER];
    *n = (k->flags & LBF_FILTER) && v->type == CV_FILTER ? v->n : 0;
    return *n ? (const css_ffn*) v->u.p : NULL;
}

static double px_of(const css_value* v) {
    return v->type == CV_LEN ? v->num : 0;
}

// How far the filters can spread what is painted, px.
static double filter_outset(const lbox* k) {
    uint32_t n;
    const css_ffn* f = filters_of(k, &n);
    double out = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (f[i].fn == CSS_FF_BLUR) {
            out += px_of(&f[i].a[0]) * 3;
        } else if (f[i].fn == CSS_FF_DROP_SHADOW) {
            double dx = px_of(&f[i].a[1]), dy = px_of(&f[i].a[2]);
            dx = dx < 0 ? -dx : dx;
            dy = dy < 0 ? -dy : dy;
            out += (dx > dy ? dx : dy) + px_of(&f[i].a[3]) * 3;
        }
    }
    return out > 4096 ? 4096 : out;
}

// One box blur pass of size d along rows (dx 1) or columns of buf
// (premultiplied), the window [i - left, i - left + d).
static void box_pass(uint32_t* buf, uint32_t* tmp, int32_t w, int32_t h, bool horizontal, int32_t d, int32_t left) {
    int32_t n = horizontal ? w : h, lines = horizontal ? h : w;
    for (int32_t ln = 0; ln < lines; ln++) {
        uint32_t* base = horizontal ? buf + (int64_t) ln * w : buf + ln;
        int64_t step = horizontal ? 1 : w;
        uint32_t sum[4] = {0, 0, 0, 0};
        // The window of output 0: [-left, d - left).
        for (int32_t j = -left; j < d - left; j++) {
            if (j >= 0 && j < n) {
                uint32_t q = base[j * step];
                for (int ch = 0; ch < 4; ch++) {
                    sum[ch] += (q >> (ch * 8)) & 255;
                }
            }
        }
        for (int32_t i = 0; i < n; i++) {
            uint32_t o = 0;
            for (int ch = 0; ch < 4; ch++) {
                o |= ((sum[ch] + (uint32_t) d / 2) / (uint32_t) d) << (ch * 8);
            }
            tmp[i] = o;
            int32_t out = i - left, in = i - left + d;
            if (out >= 0 && out < n) {
                uint32_t q = base[out * step];
                for (int ch = 0; ch < 4; ch++) {
                    sum[ch] -= (q >> (ch * 8)) & 255;
                }
            }
            if (in >= 0 && in < n) {
                uint32_t q = base[in * step];
                for (int ch = 0; ch < 4; ch++) {
                    sum[ch] += (q >> (ch * 8)) & 255;
                }
            }
        }
        for (int32_t i = 0; i < n; i++) {
            base[i * step] = tmp[i];
        }
    }
}

// A Gaussian blur of standard deviation sigma px, as Filter Effects 1
// approximates it: three box blurs per direction.
static void blur(uint32_t* buf, int32_t w, int32_t h, double sigma) {
    if (!(sigma > 0) || w <= 0 || h <= 0) {
        return;
    }
    int32_t d = (int32_t) (sigma * 3 * 2.5066282746310002 / 4 + 0.5);
    if (d < 2) {
        return;
    }
    int32_t n = w > h ? w : h;
    uint32_t* tmp = (uint32_t*) html_pages_alloc((uint64_t) n * 4);
    if (tmp == NULL) {
        return;
    }
    for (int dir = 0; dir < 2; dir++) {
        bool hz = dir == 0;
        if (d & 1) {
            for (int k = 0; k < 3; k++) {
                box_pass(buf, tmp, w, h, hz, d, d / 2);
            }
        } else {
            box_pass(buf, tmp, w, h, hz, d, d / 2);
            box_pass(buf, tmp, w, h, hz, d, d / 2 - 1);
            box_pass(buf, tmp, w, h, hz, d + 1, d / 2);
        }
    }
    html_pages_free(tmp, (uint64_t) n * 4);
}

// The color matrix (4 x 5, on unpremultiplied 0..1 RGBA) of a filter
// function, CSS Filter Effects 1; false for the others.
static bool color_matrix(const css_ffn* f, double m[4][5]) {
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 5; c++) {
            m[r][c] = r == c;
        }
    }
    double a = f->a[0].num;
    switch (f->fn) {
    case CSS_FF_GRAYSCALE: {
        double s = 1 - a;
        double g[3][3] = {{0.2126 + 0.7874 * s, 0.7152 - 0.7152 * s, 0.0722 - 0.0722 * s},
                          {0.2126 - 0.2126 * s, 0.7152 + 0.2848 * s, 0.0722 - 0.0722 * s},
                          {0.2126 - 0.2126 * s, 0.7152 - 0.7152 * s, 0.0722 + 0.9278 * s}};
        for (int r = 0; r < 3; r++) {
            for (int c = 0; c < 3; c++) {
                m[r][c] = g[r][c];
            }
        }
        return true;
    }
    case CSS_FF_SEPIA: {
        double s = 1 - a;
        double g[3][3] = {{0.393 + 0.607 * s, 0.769 - 0.769 * s, 0.189 - 0.189 * s},
                          {0.349 - 0.349 * s, 0.686 + 0.314 * s, 0.168 - 0.168 * s},
                          {0.272 - 0.272 * s, 0.534 - 0.534 * s, 0.131 + 0.869 * s}};
        for (int r = 0; r < 3; r++) {
            for (int c = 0; c < 3; c++) {
                m[r][c] = g[r][c];
            }
        }
        return true;
    }
    case CSS_FF_SATURATE: {
        double s = a;
        double g[3][3] = {{0.213 + 0.787 * s, 0.715 - 0.715 * s, 0.072 - 0.072 * s},
                          {0.213 - 0.213 * s, 0.715 + 0.285 * s, 0.072 - 0.072 * s},
                          {0.213 - 0.213 * s, 0.715 - 0.715 * s, 0.072 + 0.928 * s}};
        for (int r = 0; r < 3; r++) {
            for (int c = 0; c < 3; c++) {
                m[r][c] = g[r][c];
            }
        }
        return true;
    }
    case CSS_FF_HUE_ROTATE: {
        double sn, cs;
        css_sincos_deg(a, &sn, &cs);
        double g[3][3] = {{0.213 + cs * 0.787 - sn * 0.213, 0.715 - cs * 0.715 - sn * 0.715, 0.072 - cs * 0.072 + sn * 0.928},
                          {0.213 - cs * 0.213 + sn * 0.143, 0.715 + cs * 0.285 + sn * 0.140, 0.072 - cs * 0.072 - sn * 0.283},
                          {0.213 - cs * 0.213 - sn * 0.787, 0.715 - cs * 0.715 + sn * 0.715, 0.072 + cs * 0.928 + sn * 0.072}};
        for (int r = 0; r < 3; r++) {
            for (int c = 0; c < 3; c++) {
                m[r][c] = g[r][c];
            }
        }
        return true;
    }
    case CSS_FF_INVERT:
        for (int r = 0; r < 3; r++) {
            m[r][r] = 1 - 2 * a;
            m[r][4] = a;
        }
        return true;
    case CSS_FF_OPACITY:
        m[3][3] = a;
        return true;
    case CSS_FF_BRIGHTNESS:
        for (int r = 0; r < 3; r++) {
            m[r][r] = a;
        }
        return true;
    case CSS_FF_CONTRAST:
        for (int r = 0; r < 3; r++) {
            m[r][r] = a;
            m[r][4] = 0.5 - 0.5 * a;
        }
        return true;
    default:
        return false;
    }
}

// Applies the nm color matrices m in turn, each result clamped to 0..1
// (as Chrome does - composing them first gives other colors).
static void apply_color_matrices(uint32_t* buf, uint64_t n, double (*m)[4][5], uint32_t nm) {
    for (uint64_t i = 0; i < n; i++) {
        uint32_t q = buf[i];
        double a = (q >> 24) / 255.0;
        double out[4] = {0, 0, 0, a};
        if (a > 0) {
            for (int ch = 0; ch < 3; ch++) {
                out[ch] = ((q >> (16 - ch * 8)) & 255) / 255.0 / a;
            }
        }
        for (uint32_t j = 0; j < nm; j++) {
            double in[4] = {out[0], out[1], out[2], out[3]};
            for (int r = 0; r < 4; r++) {
                double v = m[j][r][4];
                for (int k = 0; k < 4; k++) {
                    v += m[j][r][k] * in[k];
                }
                out[r] = v < 0 ? 0 : v > 1 ? 1 : v;
            }
        }
        uint32_t oa = (uint32_t) (out[3] * 255 + 0.5);
        uint32_t o = oa << 24;
        for (int ch = 0; ch < 3; ch++) {
            o |= (uint32_t) (out[ch] * out[3] * 255 + 0.5) << (16 - ch * 8);
        }
        buf[i] = o;
    }
}

// drop-shadow: the layer's alpha in the color, offset and blurred, under it.
static void drop_shadow(uint32_t* buf, int32_t w, int32_t h, const css_ffn* f, uint32_t color) {
    uint64_t n = (uint64_t) w * h;
    uint32_t* sh = (uint32_t*) html_pages_alloc(n * 4);
    if (sh == NULL) {
        return;
    }
    int32_t dx = (int32_t) (px_of(&f->a[1]) + (px_of(&f->a[1]) < 0 ? -0.5 : 0.5));
    int32_t dy = (int32_t) (px_of(&f->a[2]) + (px_of(&f->a[2]) < 0 ? -0.5 : 0.5));
    uint32_t ca = color >> 24;
    for (int32_t y = 0; y < h; y++) {
        int32_t sy = y - dy;
        for (int32_t x = 0; x < w; x++) {
            int32_t sx = x - dx;
            uint32_t a = sx >= 0 && sx < w && sy >= 0 && sy < h ? buf[(int64_t) sy * w + sx] >> 24 : 0;
            a = (a * ca + 127) / 255;
            uint32_t o = a << 24;
            for (int ch = 0; ch < 3; ch++) {
                o |= ((((color >> (16 - ch * 8)) & 255) * a + 127) / 255) << (16 - ch * 8);
            }
            sh[(int64_t) y * w + x] = o;
        }
    }
    blur(sh, w, h, px_of(&f->a[3]));
    for (uint64_t i = 0; i < n; i++) {
        buf[i] = blend_layer(buf[i], sh[i], 256);
    }
    html_pages_free(sh, n * 4);
}

static void apply_filters(uint32_t* buf, int32_t w, int32_t h, const lbox* k) {
    uint32_t n;
    const css_ffn* f = filters_of(k, &n);
    for (uint32_t i = 0; i < n;) {
        // Consecutive color filters: one pass over the pixels.
        double m[8][4][5];
        uint32_t nm = 0;
        while (i < n && nm < 8 && color_matrix(&f[i], m[nm])) {
            nm++, i++;
        }
        if (nm) {
            apply_color_matrices(buf, (uint64_t) w * h, m, nm);
            continue;
        }
        if (f[i].fn == CSS_FF_BLUR) {
            blur(buf, w, h, px_of(&f[i].a[0]));
        } else if (f[i].fn == CSS_FF_DROP_SHADOW) {
            const css_value* cv = &f[i].a[0];
            if (cv->type != CV_COLOR || cv->kw == K_CURRENTCOLOR) {
                cv = &k->st->v[P_COLOR];
            }
            drop_shadow(buf, w, h, &f[i], color_of(cv, k->st));
        }
        i++;
    }
}

// The root's filters on the canvas background (painted, opaque, before the
// content): Chrome filters it with the root but doesn't transform it. Only
// the color filters change an opaque infinite canvas - a blur or a shadow
// of it is the same color - and what they leave translucent is put over
// white, like a translucent canvas color.
static void filter_canvas(uint32_t* px, uint64_t n, const lbox* root) {
    uint32_t nf;
    const css_ffn* f = filters_of(root, &nf);
    double m[8][4][5];
    uint32_t nm = 0;
    for (uint32_t i = 0; i < nf && nm < 8; i++) {
        nm += color_matrix(&f[i], m[nm]);
    }
    if (nm == 0) {
        return;
    }
    apply_color_matrices(px, n, m, nm);
    for (uint64_t i = 0; i < n; i++) {
        if ((px[i] >> 24) != 255) {
            px[i] = blend_layer(px[i], 0xFFFFFFFFu, 256);
        }
    }
}

// Draws layer buf (w x h at document (lx, ly)) through homography hm onto
// the canvas, with alpha a (0..255): each canvas pixel's center mapped back
// into the layer and sampled bilinearly, clamped to its edges, times the
// pixel's coverage by the layer's quad on the canvas - the edges are
// antialiased like a drawn rectangle, as Skia draws a transformed box, not
// faded over two pixels. With a corner behind the viewer, transparent
// outside the layer instead.
static void draw_layer(canvas* c, const uint32_t* buf, int32_t w, int32_t h, int32_t lx, int32_t ly, const double* hm,
                       uint32_t a) {
    double inv[9];
    if (!css_invert3(hm, inv)) {
        return;
    }
    // The canvas pixels it can reach.
    double x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    for (int k = 0; k < 4; k++) {
        double sx, sy;
        if (!map3(hm, lx + (k & 1 ? w : 0), ly + (k & 2 ? h : 0), &sx, &sy)) {
            x0 = c->cx0, y0 = c->cy0, x1 = c->cx1, y1 = c->cy1;
            break;
        }
        x0 = k == 0 || sx < x0 ? sx : x0;
        y0 = k == 0 || sy < y0 ? sy : y0;
        x1 = k == 0 || sx > x1 ? sx : x1;
        y1 = k == 0 || sy > y1 ? sy : y1;
    }
    int64_t px0 = x0 - 1 < c->cx0 ? c->cx0 : (int64_t) (x0 - 1), py0 = y0 - 1 < c->cy0 ? c->cy0 : (int64_t) (y0 - 1);
    int64_t px1 = x1 + 2 > c->cx1 ? c->cx1 : (int64_t) (x1 + 2), py1 = y1 + 2 > c->cy1 ? c->cy1 : (int64_t) (y1 + 2);
    // The quad's edges as lines a x + b y + c, positive inside, |(a, b)| = 1.
    double edge[4][3];
    bool quad = true;
    double qx[4], qy[4];
    for (int k = 0; k < 4 && quad; k++) {
        int corner = k == 0 ? 0 : k == 1 ? 1 : k == 2 ? 3 : 2;  // around
        quad = map3(hm, lx + (corner & 1 ? w : 0), ly + (corner & 2 ? h : 0), &qx[k], &qy[k]);
    }
    if (quad) {
        double area = 0;
        for (int k = 0; k < 4; k++) {
            area += qx[k] * qy[(k + 1) & 3] - qx[(k + 1) & 3] * qy[k];
        }
        for (int k = 0; k < 4 && quad; k++) {
            double ex = qx[(k + 1) & 3] - qx[k], ey = qy[(k + 1) & 3] - qy[k];
            double len = ex * ex + ey * ey;
            if (!(len > 1e-18)) {
                quad = false;
                break;
            }
            len = css_sqrt(len) * (area > 0 ? 1 : -1);
            edge[k][0] = -ey / len;
            edge[k][1] = ex / len;
            edge[k][2] = -(edge[k][0] * qx[k] + edge[k][1] * qy[k]);
        }
    }
    uint32_t s = a + 1;
    // A translation by whole pixels: copied.
    bool copy = hm[0] == 1 && hm[1] == 0 && hm[3] == 0 && hm[4] == 1 && hm[6] == 0 && hm[7] == 0 && hm[8] == 1
                && hm[2] == (double) (int64_t) hm[2] && hm[5] == (double) (int64_t) hm[5];
    for (int64_t py = py0; py < py1; py++) {
        uint32_t* row = NULL;
        for (int64_t px = px0; px < px1; px++) {
            uint32_t q;
            if (copy) {
                int64_t u = px - (int64_t) hm[2] - lx, v = py - (int64_t) hm[5] - ly;
                if (u < 0 || v < 0 || u >= w || v >= h) {
                    continue;
                }
                q = buf[v * w + u];
            } else {
                double lxp, lyp;
                if (!map3(inv, px + 0.5, py + 0.5, &lxp, &lyp)) {
                    continue;
                }
                uint32_t cov = 256;
                if (quad) {
                    double cf = 1;
                    for (int k = 0; k < 4; k++) {
                        double d = edge[k][0] * (px + 0.5) + edge[k][1] * (py + 0.5) + edge[k][2] + 0.5;
                        cf *= d < 0 ? 0 : d > 1 ? 1 : d;
                    }
                    cov = (uint32_t) (cf * 256 + 0.5);
                    if (cov == 0) {
                        continue;
                    }
                }
                double fu = lxp - lx - 0.5, fv = lyp - ly - 0.5;
                if (quad) {
                    fu = fu < 0 ? 0 : fu > w - 1 ? w - 1 : fu;
                    fv = fv < 0 ? 0 : fv > h - 1 ? h - 1 : fv;
                } else if (!(fu > -1 && fv > -1 && fu < w && fv < h)) {
                    continue;
                }
                int64_t iu = (int64_t) (fu + 1) - 1, iv = (int64_t) (fv + 1) - 1;  // floor
                uint32_t tu = (uint32_t) ((fu - iu) * 256 + 0.5), tv = (uint32_t) ((fv - iv) * 256 + 0.5);
                uint32_t acc[4] = {0, 0, 0, 0};
                for (int k = 0; k < 4; k++) {
                    int64_t su = iu + (k & 1), sv = iv + (k >> 1);
                    if (su < 0 || sv < 0 || su >= w || sv >= h) {
                        continue;
                    }
                    uint32_t wgt = (k & 1 ? tu : 256 - tu) * (k >> 1 ? tv : 256 - tv);
                    uint32_t sq = buf[sv * w + su];
                    for (int ch = 0; ch < 4; ch++) {
                        acc[ch] += ((sq >> (ch * 8)) & 255) * wgt;
                    }
                }
                q = 0;
                for (int ch = 0; ch < 4; ch++) {
                    uint32_t v = (acc[ch] + 32768) >> 16;
                    q |= (cov == 256 ? v : (v * cov + 128) >> 8) << (ch * 8);
                }
            }
            if (q == 0) {
                continue;
            }
            if (row == NULL) {
                row = canvas_row(c, py);
            }
            row[px - c->ox] = blend_layer(q, row[px - c->ox], s);
        }
    }
}

// Paints effect box k (its clip already set in c) through a layer; false
// when it can't (too deep, too big): paint it plainly.
static bool paint_effect(layout_painter* p, canvas* c, const lbox* k, uint32_t depth, uint32_t alpha) {
    if (k->ink == NULL || p->effects >= EFFECT_DEPTH) {
        return false;
    }
    double hm[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    if (k->tm) {
        css_matrix_plane(k->tm, hm);
    }
    double inv[9];
    if (!css_invert3(hm, inv)) {
        return true;  // flattened to nothing (scale(0)): invisible
    }
    double out = filter_outset(k);
    double lx0 = k->ink[0] - out, ly0 = k->ink[1] - out, lx1 = k->ink[2] + out, ly1 = k->ink[3] + out;
    // Only what can reach the clip: the clip mapped back into the layer.
    double qx0 = 0, qy0 = 0, qx1 = 0, qy1 = 0;
    bool all = true;
    for (int i = 0; i < 4 && all; i++) {
        double cx = i & 1 ? c->cx1 : c->cx0, cy = i & 2 ? c->cy1 : c->cy0, ux = 0, uy = 0;
        if (!(all = map3(inv, cx, cy, &ux, &uy))) {
            break;
        }
        qx0 = i == 0 || ux < qx0 ? ux : qx0;
        qy0 = i == 0 || uy < qy0 ? uy : qy0;
        qx1 = i == 0 || ux > qx1 ? ux : qx1;
        qy1 = i == 0 || uy > qy1 ? uy : qy1;
    }
    if (all) {
        lx0 = lx0 < qx0 - out - 1 ? qx0 - out - 1 : lx0;
        ly0 = ly0 < qy0 - out - 1 ? qy0 - out - 1 : ly0;
        lx1 = lx1 > qx1 + out + 1 ? qx1 + out + 1 : lx1;
        ly1 = ly1 > qy1 + out + 1 ? qy1 + out + 1 : ly1;
    }
    if (!(lx1 > lx0 && ly1 > ly0)) {
        return true;  // nothing of it shows
    }
    if (lx0 < -1e9 || ly0 < -1e9 || lx1 > 1e9 || ly1 > 1e9) {
        return false;
    }
    int32_t x0 = (int32_t) (lx0 < 0 ? lx0 - 1 : lx0), y0 = (int32_t) (ly0 < 0 ? ly0 - 1 : ly0);
    int32_t x1 = (int32_t) (lx1 < 0 ? lx1 : lx1 + 1), y1 = (int32_t) (ly1 < 0 ? ly1 : ly1 + 1);
    int64_t w = (int64_t) x1 - x0, h = (int64_t) y1 - y0;
    if (w <= 0 || h <= 0 || w * h > EFFECT_PIXELS) {
        return false;
    }
    hbuf* eb = &p->ebuf[p->effects];
    eb->len = 0;
    if (!hbuf_reserve(eb, (uint32_t) (w * h * 4))) {
        return false;
    }
    uint32_t* buf = (uint32_t*) eb->p;
    for (int64_t i = 0; i < w * h; i++) {
        buf[i] = 0;
    }
    canvas oc = *c;
    oc.px = buf;
    oc.w = (int32_t) w;
    oc.h = (int32_t) h;
    oc.ox = oc.cx0 = oc.bx0 = x0;
    oc.oy = oc.cy0 = oc.by0 = y0;
    oc.cx1 = oc.bx1 = x1;
    oc.cy1 = oc.by1 = y1;
    // The layer is a canvas of its own: its groups start afresh.
    hbuf layer = p->layer;
    uint32_t* row_lvl = p->row_lvl;
    uint32_t* row_off = p->row_off;
    uint32_t rows_h = p->rows_h, gbase = p->gbase, op_nest = p->op_nest;
    p->layer = (hbuf){0};
    p->row_lvl = p->row_off = NULL;
    p->rows_h = 0;
    p->gbase = p->ngroups;
    p->op_nest = 0;
    p->effects++;
    group_op(c, 0);
    paint_layer_content(p, &oc, k, depth);
    p->effects--;
    hbuf_free(&p->layer);
    if (p->row_lvl) {
        html_pages_free(p->row_lvl, p->rows_h * (uint32_t) sizeof(uint32_t));
    }
    if (p->row_off) {
        html_pages_free(p->row_off, p->rows_h * (uint32_t) sizeof(uint32_t));
    }
    p->layer = layer;
    p->row_lvl = row_lvl;
    p->row_off = row_off;
    p->rows_h = rows_h;
    p->gbase = gbase;
    p->op_nest = op_nest;
    apply_filters(buf, (int32_t) w, (int32_t) h, k);
    draw_layer(c, buf, (int32_t) w, (int32_t) h, x0, y0, hm, alpha);
    if (eb->cap > EFFECT_KEEP) {
        hbuf_free(eb);
    }
    return true;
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
    if ((k->flags & LBF_EFFECTS) && c->cx0 < c->cx1 && c->cy0 < c->cy1 && a > 0 && paint_effect(p, c, k, depth, a)) {
        *c = saved;
        return;
    }
    bool group = a < 255 && c->cx0 < c->cx1 && c->cy0 < c->cy1 && a > 0 && group_begin(c, a, group_opacity(k));
    if (c->cx0 < c->cx1 && c->cy0 < c->cy1 && a > 0) {
        paint_layer_content(p, c, k, depth);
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
    if (html && (html->flags & LBF_FILTER)) {
        filter_canvas(px, (uint64_t) w * h, html);
    }
    if (html) {
        p->layers.len = 0;
        p->ngroups = 0;
        p->gbase = 0;
        p->effects = 0;
        p->op_nest = 0;
        p->layer.len = 0;
        p->work = 0;
        uint32_t a = group_alpha(html);  // the root's opacity: everything but the canvas background
        if ((html->flags & LBF_EFFECTS) && a > 0 && paint_effect(p, &c, html, 0, a)) {
            return;  // a transformed or filtered root: so is everything but the canvas background
        }
        bool group = a < 255 && a > 0 && group_begin(&c, a, group_opacity(html));
        if (a > 0) {
            paint_stack(p, &c, html, 0);  // the initial containing block paints nothing
        }
        if (group) {
            group_end(&c);
        }
    }
}
