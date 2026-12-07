// Hand-written TrueType parser + anti-aliased rasterizer (Faza II point
// 20) - see ttf.h. Table layouts per the OpenType spec ("TrueType
// outlines"); everything big-endian, every read bounds-checked against
// the font's length.
//
// Rasterization: glyph outlines (quadratic B-splines) are transformed to
// pixel space in 16.16 fixed point, curves are flattened into line
// segments, and each segment adds its exact signed area contribution to
// an accumulation buffer, one row at a time. A running sum along each
// row then gives every pixel's covered area - so the total coverage of a
// glyph equals the area of its outline (the property the kernel's
// `fonttest` command checks against an independent host computation).

#include "ttf.h"
#include "../../mm/heap/heap.h"

#define FIX_ONE 65536
#define MAX_POINTS 2048
#define MAX_EDGES 8192
#define MAX_COMPOSITE_DEPTH 8
#define MAX_GLYPH_PIXELS 512  // per side

#define FLAG_ON_CURVE 0x01
#define FLAG_X_SHORT 0x02
#define FLAG_Y_SHORT 0x04
#define FLAG_REPEAT 0x08
#define FLAG_X_SAME_OR_POSITIVE 0x10
#define FLAG_Y_SAME_OR_POSITIVE 0x20

#define COMPONENT_ARG_WORDS 0x0001
#define COMPONENT_ARGS_ARE_XY 0x0002
#define COMPONENT_SCALE 0x0008
#define COMPONENT_MORE 0x0020
#define COMPONENT_XY_SCALE 0x0040
#define COMPONENT_TWO_BY_TWO 0x0080

// --- big-endian reads, bounds-checked (out of range reads as 0) ---

static uint8_t rd8(const ttf_font* f, uint32_t at) {
    return at < f->length ? f->data[at] : 0;
}

static uint16_t rd16(const ttf_font* f, uint32_t at) {
    if (at + 2 > f->length || at + 2 < at) {
        return 0;
    }
    return (uint16_t) ((f->data[at] << 8) | f->data[at + 1]);
}

static int16_t rds16(const ttf_font* f, uint32_t at) {
    return (int16_t) rd16(f, at);
}

static uint32_t rd32(const ttf_font* f, uint32_t at) {
    if (at + 4 > f->length || at + 4 < at) {
        return 0;
    }
    return ((uint32_t) f->data[at] << 24) | ((uint32_t) f->data[at + 1] << 16) | ((uint32_t) f->data[at + 2] << 8)
        | f->data[at + 3];
}

static uint32_t find_table(const ttf_font* f, const char* tag) {
    uint16_t count = rd16(f, 4);
    uint32_t i = 0;
    while (i < count) {
        uint32_t record = 12 + i * 16;
        if (rd8(f, record) == (uint8_t) tag[0] && rd8(f, record + 1) == (uint8_t) tag[1]
            && rd8(f, record + 2) == (uint8_t) tag[2] && rd8(f, record + 3) == (uint8_t) tag[3]) {
            uint32_t offset = rd32(f, record + 8);
            uint32_t length = rd32(f, record + 12);
            if (offset < f->length && length <= f->length - offset) {
                return offset;
            }
            return 0;
        }
        i = i + 1;
    }
    return 0;
}

bool ttf_init(ttf_font* font, const uint8_t* data, uint32_t length) {
    font->data = data;
    font->length = length;
    if (length < 12) {
        return false;
    }
    uint32_t head = find_table(font, "head");
    uint32_t maxp = find_table(font, "maxp");
    uint32_t hhea = find_table(font, "hhea");
    font->hmtx = find_table(font, "hmtx");
    font->cmap = find_table(font, "cmap");
    font->loca = find_table(font, "loca");
    font->glyf = find_table(font, "glyf");
    if (head == 0 || maxp == 0 || hhea == 0 || font->hmtx == 0 || font->cmap == 0 || font->loca == 0
        || font->glyf == 0 || rd32(font, head + 12) != 0x5F0F3CF5) {  // head.magicNumber
        return false;
    }
    font->units_per_em = rd16(font, head + 18);
    font->loca_long = rds16(font, head + 50) != 0;
    font->num_glyphs = rd16(font, maxp + 4);
    font->ascender = rds16(font, hhea + 4);
    font->descender = rds16(font, hhea + 6);
    font->line_gap = rds16(font, hhea + 8);
    font->num_hmetrics = rd16(font, hhea + 34);
    if (font->units_per_em < 16 || font->units_per_em > 16384 || font->num_hmetrics == 0) {
        return false;
    }

    // Prefer a full-Unicode format 12 subtable, else the BMP format 4 one.
    font->cmap_subtable = 0;
    font->cmap_format = 0;
    uint16_t subtables = rd16(font, font->cmap + 2);
    uint32_t i = 0;
    while (i < subtables) {
        uint32_t record = font->cmap + 4 + i * 8;
        uint16_t platform = rd16(font, record);
        uint16_t encoding = rd16(font, record + 2);
        uint32_t sub = font->cmap + rd32(font, record + 4);
        uint16_t format = rd16(font, sub);
        bool unicode = platform == 0 || (platform == 3 && (encoding == 1 || encoding == 10));
        if (unicode && format == 12) {
            font->cmap_subtable = sub;
            font->cmap_format = 12;
        } else if (unicode && format == 4 && font->cmap_format != 12) {
            font->cmap_subtable = sub;
            font->cmap_format = 4;
        }
        i = i + 1;
    }
    return font->cmap_format != 0;
}

uint32_t ttf_glyph_index(const ttf_font* f, uint32_t cp) {
    uint32_t sub = f->cmap_subtable;
    if (f->cmap_format == 12) {
        uint32_t groups = rd32(f, sub + 12);
        uint32_t lo = 0;
        uint32_t hi = groups;
        while (lo < hi) {  // groups are sorted by start code
            uint32_t mid = (lo + hi) / 2;
            uint32_t group = sub + 16 + mid * 12;
            uint32_t start = rd32(f, group);
            uint32_t end = rd32(f, group + 4);
            if (cp < start) {
                hi = mid;
            } else if (cp > end) {
                lo = mid + 1;
            } else {
                uint32_t glyph = rd32(f, group + 8) + (cp - start);
                return glyph < f->num_glyphs ? glyph : 0;
            }
        }
        return 0;
    }
    if (cp > 0xFFFF) {
        return 0;
    }
    uint16_t seg_x2 = rd16(f, sub + 6);
    uint32_t end_codes = sub + 14;
    uint32_t start_codes = end_codes + seg_x2 + 2;  // + reservedPad
    uint32_t deltas = start_codes + seg_x2;
    uint32_t range_offsets = deltas + seg_x2;
    uint32_t seg = 0;
    while (seg < (uint32_t) seg_x2 / 2) {
        uint16_t end = rd16(f, end_codes + seg * 2);
        if (cp <= end) {
            uint16_t start = rd16(f, start_codes + seg * 2);
            if (cp < start) {
                return 0;
            }
            uint16_t delta = rd16(f, deltas + seg * 2);
            uint16_t range_offset = rd16(f, range_offsets + seg * 2);
            uint32_t glyph;
            if (range_offset == 0) {
                glyph = (cp + delta) & 0xFFFF;
            } else {
                // idRangeOffset is relative to its own position in the array.
                uint32_t at = range_offsets + seg * 2 + range_offset + (cp - start) * 2;
                glyph = rd16(f, at);
                if (glyph != 0) {
                    glyph = (glyph + delta) & 0xFFFF;
                }
            }
            return glyph < f->num_glyphs ? glyph : 0;
        }
        seg = seg + 1;
    }
    return 0;
}

uint16_t ttf_advance_width(const ttf_font* f, uint32_t glyph) {
    uint32_t index = glyph < f->num_hmetrics ? glyph : (uint32_t) f->num_hmetrics - 1;
    return rd16(f, f->hmtx + index * 4);
}

// Byte range of a glyph's outline in 'glyf'; false for an empty glyph.
static bool glyph_range(const ttf_font* f, uint32_t glyph, uint32_t* start, uint32_t* end) {
    if (glyph >= f->num_glyphs) {
        return false;
    }
    uint32_t a;
    uint32_t b;
    if (f->loca_long) {
        a = rd32(f, f->loca + glyph * 4);
        b = rd32(f, f->loca + glyph * 4 + 4);
    } else {
        a = (uint32_t) rd16(f, f->loca + glyph * 2) * 2;
        b = (uint32_t) rd16(f, f->loca + glyph * 2 + 2) * 2;
    }
    if (b <= a || f->glyf + b > f->length) {
        return false;
    }
    *start = f->glyf + a;
    *end = f->glyf + b;
    return true;
}

// --- outline -> line segments (16.16 pixel coordinates, y up) ---

// Font units -> pixels: (x, y) maps to (a*x + c*y + e, b*x + d*y + f).
// a..d in 16.16 pixels per font unit, e/f in 16.16 pixels.
typedef struct {
    int64_t a;
    int64_t b;
    int64_t c;
    int64_t d;
    int64_t e;
    int64_t f;
} xform;

static int32_t g_edges[MAX_EDGES][4];
static uint32_t g_edge_count;
static bool g_edges_overflow;

static uint8_t g_flags[MAX_POINTS];
static int32_t g_px[MAX_POINTS];
static int32_t g_py[MAX_POINTS];

static void add_line(int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
    if (y0 == y1) {
        return;  // horizontal: covers no area
    }
    if (g_edge_count >= MAX_EDGES) {
        g_edges_overflow = true;
        return;
    }
    g_edges[g_edge_count][0] = x0;
    g_edges[g_edge_count][1] = y0;
    g_edges[g_edge_count][2] = x1;
    g_edges[g_edge_count][3] = y1;
    g_edge_count = g_edge_count + 1;
}

static uint64_t isqrt(uint64_t v) {
    uint64_t r = 0;
    uint64_t bit = (uint64_t) 1 << 62;
    while (bit > v) {
        bit = bit >> 2;
    }
    while (bit != 0) {
        if (v >= r + bit) {
            v = v - (r + bit);
            r = (r >> 1) + bit;
        } else {
            r = r >> 1;
        }
        bit = bit >> 2;
    }
    return r;
}

static int64_t abs64(int64_t v) {
    return v < 0 ? -v : v;
}

// Flattened into n segments: a quadratic's deviation from its chord is at
// most |p0 - 2p1 + p2| / (8 n^2), so n = sqrt(4 * that, in pixels) keeps
// every segment within 1/32 pixel of the true curve.
static void add_quad(int32_t x0, int32_t y0, int32_t cx, int32_t cy, int32_t x1, int32_t y1) {
    int64_t dd = abs64((int64_t) x0 - 2 * (int64_t) cx + x1) + abs64((int64_t) y0 - 2 * (int64_t) cy + y1);
    int64_t n = (int64_t) isqrt((uint64_t) (4 * dd) >> 16) + 1;
    if (n > 64) {
        n = 64;
    }
    int64_t nn = n * n;
    int32_t px = x0;
    int32_t py = y0;
    int64_t i = 1;
    while (i <= n) {
        int64_t u = n - i;
        int32_t qx = (int32_t) ((u * u * x0 + 2 * i * u * cx + i * i * x1) / nn);
        int32_t qy = (int32_t) ((u * u * y0 + 2 * i * u * cy + i * i * y1) / nn);
        add_line(px, py, qx, qy);
        px = qx;
        py = qy;
        i = i + 1;
    }
}

static bool emit_glyph(const ttf_font* f, uint32_t glyph, const xform* t, int depth);

static bool emit_simple(const ttf_font* f, uint32_t at, uint32_t end, int16_t contours, const xform* t) {
    uint32_t end_points = at + 10;
    uint32_t point_count = (uint32_t) rd16(f, end_points + (contours - 1) * 2) + 1;
    if (point_count > MAX_POINTS) {
        return false;
    }
    uint32_t p = end_points + contours * 2;
    p = p + 2 + rd16(f, p);  // skip the hinting instructions
    uint32_t i = 0;
    while (i < point_count) {
        if (p >= end) {
            return false;
        }
        uint8_t flag = rd8(f, p);
        p = p + 1;
        g_flags[i] = flag;
        i = i + 1;
        if ((flag & FLAG_REPEAT) != 0) {
            uint8_t repeat = rd8(f, p);
            p = p + 1;
            while (repeat > 0 && i < point_count) {
                g_flags[i] = flag;
                i = i + 1;
                repeat = (uint8_t) (repeat - 1);
            }
        }
    }
    int32_t value = 0;
    i = 0;
    while (i < point_count) {  // x deltas
        uint8_t flag = g_flags[i];
        if ((flag & FLAG_X_SHORT) != 0) {
            int32_t dx = rd8(f, p);
            p = p + 1;
            value = value + ((flag & FLAG_X_SAME_OR_POSITIVE) != 0 ? dx : -dx);
        } else if ((flag & FLAG_X_SAME_OR_POSITIVE) == 0) {
            value = value + rds16(f, p);
            p = p + 2;
        }
        g_px[i] = value;
        i = i + 1;
    }
    value = 0;
    i = 0;
    while (i < point_count) {  // y deltas
        uint8_t flag = g_flags[i];
        if ((flag & FLAG_Y_SHORT) != 0) {
            int32_t dy = rd8(f, p);
            p = p + 1;
            value = value + ((flag & FLAG_Y_SAME_OR_POSITIVE) != 0 ? dy : -dy);
        } else if ((flag & FLAG_Y_SAME_OR_POSITIVE) == 0) {
            value = value + rds16(f, p);
            p = p + 2;
        }
        g_py[i] = value;
        i = i + 1;
    }
    if (p > end) {
        return false;
    }
    i = 0;
    while (i < point_count) {  // to pixel space (an affine map keeps curves exact)
        int64_t x = g_px[i];
        int64_t y = g_py[i];
        g_px[i] = (int32_t) (t->a * x + t->c * y + t->e);
        g_py[i] = (int32_t) (t->b * x + t->d * y + t->f);
        i = i + 1;
    }

    uint32_t first = 0;
    int16_t c = 0;
    while (c < contours) {
        uint32_t last = rd16(f, end_points + c * 2);
        if (last < first || last >= point_count) {
            return false;
        }
        // Start on an on-curve point: the first one, else the last one,
        // else the implied midpoint between them.
        int32_t start_x;
        int32_t start_y;
        uint32_t k = first;
        if ((g_flags[first] & FLAG_ON_CURVE) != 0) {
            start_x = g_px[first];
            start_y = g_py[first];
            k = first + 1;
        } else if ((g_flags[last] & FLAG_ON_CURVE) != 0) {
            start_x = g_px[last];
            start_y = g_py[last];
            last = last - 1;
        } else {
            start_x = (g_px[first] + g_px[last]) / 2;
            start_y = (g_py[first] + g_py[last]) / 2;
        }
        int32_t cur_x = start_x;
        int32_t cur_y = start_y;
        bool have_control = false;
        int32_t ctrl_x = 0;
        int32_t ctrl_y = 0;
        while (k <= last && k < point_count) {
            int32_t x = g_px[k];
            int32_t y = g_py[k];
            if ((g_flags[k] & FLAG_ON_CURVE) != 0) {
                if (have_control) {
                    add_quad(cur_x, cur_y, ctrl_x, ctrl_y, x, y);
                } else {
                    add_line(cur_x, cur_y, x, y);
                }
                cur_x = x;
                cur_y = y;
                have_control = false;
            } else {
                if (have_control) {  // two off-curve points imply an on-curve one between
                    int32_t mid_x = (ctrl_x + x) / 2;
                    int32_t mid_y = (ctrl_y + y) / 2;
                    add_quad(cur_x, cur_y, ctrl_x, ctrl_y, mid_x, mid_y);
                    cur_x = mid_x;
                    cur_y = mid_y;
                }
                ctrl_x = x;
                ctrl_y = y;
                have_control = true;
            }
            k = k + 1;
        }
        if (have_control) {
            add_quad(cur_x, cur_y, ctrl_x, ctrl_y, start_x, start_y);
        } else {
            add_line(cur_x, cur_y, start_x, start_y);
        }
        first = rd16(f, end_points + c * 2) + 1;
        c = (int16_t) (c + 1);
    }
    return true;
}

static bool emit_composite(const ttf_font* f, uint32_t at, uint32_t end, const xform* t, int depth) {
    uint32_t p = at + 10;
    uint16_t flags;
    do {
        if (p + 4 > end) {
            return false;
        }
        flags = rd16(f, p);
        uint32_t component = rd16(f, p + 2);
        p = p + 4;
        int32_t arg1;
        int32_t arg2;
        if ((flags & COMPONENT_ARG_WORDS) != 0) {
            arg1 = rds16(f, p);
            arg2 = rds16(f, p + 2);
            p = p + 4;
        } else {
            arg1 = (int8_t) rd8(f, p);
            arg2 = (int8_t) rd8(f, p + 1);
            p = p + 2;
        }
        // Point-matched placement (args are point numbers) is rare in
        // practice; such a component is placed at its own origin.
        int64_t ox = (flags & COMPONENT_ARGS_ARE_XY) != 0 ? arg1 : 0;
        int64_t oy = (flags & COMPONENT_ARGS_ARE_XY) != 0 ? arg2 : 0;
        int64_t xscale = 1 << 14;  // F2Dot14
        int64_t yscale = 1 << 14;
        int64_t scale01 = 0;
        int64_t scale10 = 0;
        if ((flags & COMPONENT_SCALE) != 0) {
            xscale = rds16(f, p);
            yscale = xscale;
            p = p + 2;
        } else if ((flags & COMPONENT_XY_SCALE) != 0) {
            xscale = rds16(f, p);
            yscale = rds16(f, p + 2);
            p = p + 4;
        } else if ((flags & COMPONENT_TWO_BY_TWO) != 0) {
            xscale = rds16(f, p);
            scale01 = rds16(f, p + 2);
            scale10 = rds16(f, p + 4);
            yscale = rds16(f, p + 6);
            p = p + 8;
        }
        // component point q = M * p + o (font units), then the parent map.
        xform child;
        child.a = (t->a * xscale + t->c * scale01) >> 14;
        child.b = (t->b * xscale + t->d * scale01) >> 14;
        child.c = (t->a * scale10 + t->c * yscale) >> 14;
        child.d = (t->b * scale10 + t->d * yscale) >> 14;
        child.e = t->a * ox + t->c * oy + t->e;
        child.f = t->b * ox + t->d * oy + t->f;
        if (!emit_glyph(f, component, &child, depth + 1)) {
            return false;
        }
    } while ((flags & COMPONENT_MORE) != 0);
    return true;
}

static bool emit_glyph(const ttf_font* f, uint32_t glyph, const xform* t, int depth) {
    if (depth > MAX_COMPOSITE_DEPTH) {
        return false;
    }
    uint32_t start;
    uint32_t end;
    if (!glyph_range(f, glyph, &start, &end)) {
        return true;  // no outline (e.g. space)
    }
    int16_t contours = rds16(f, start);
    if (contours > 0) {
        return emit_simple(f, start, end, contours, t);
    }
    if (contours < 0) {
        return emit_composite(f, start, end, t, depth);
    }
    return true;
}

// --- exact-area coverage accumulation ---

static void acc_add(int32_t* row, uint32_t width, int64_t column, int64_t value) {
    if (column < 0) {
        column = 0;
    }
    if (column > (int64_t) width + 1) {
        column = (int64_t) width + 1;
    }
    row[column] = row[column] + (int32_t) value;
}

// A piece of an edge within one pixel row: from x=xa to x=xb (16.16),
// covering `dy` (16.16, signed by direction) of the row's height. Each
// pixel column it crosses gets its exact share of the signed area.
static void acc_piece(int32_t* row, uint32_t width, int64_t xa, int64_t xb, int64_t dy) {
    if (xa > xb) {
        int64_t swap = xa;
        xa = xb;
        xb = swap;
    }
    int64_t column = xa >> 16;
    if ((xb >> 16) == column || xb == xa) {
        int64_t frac = ((xa + xb) >> 1) - (column << 16);
        acc_add(row, width, column, (dy * (FIX_ONE - frac)) >> 16);
        acc_add(row, width, column + 1, (dy * frac) >> 16);
        return;
    }
    int64_t span = xb - xa;
    while ((column << 16) < xb) {
        int64_t sx0 = xa > (column << 16) ? xa : (column << 16);
        int64_t sx1 = xb < ((column + 1) << 16) ? xb : ((column + 1) << 16);
        int64_t sub = dy * (sx1 - sx0) / span;
        int64_t frac = ((sx0 + sx1) >> 1) - (column << 16);
        acc_add(row, width, column, (sub * (FIX_ONE - frac)) >> 16);
        acc_add(row, width, column + 1, (sub * frac) >> 16);
        column = column + 1;
    }
}

static void raster_edge(int32_t* acc, uint32_t width, uint32_t height, int64_t x0, int64_t y0, int64_t x1,
                        int64_t y1) {
    int64_t sign = 1;
    if (y0 > y1) {
        int64_t swap = x0;
        x0 = x1;
        x1 = swap;
        swap = y0;
        y0 = y1;
        y1 = swap;
        sign = -1;
    }
    int64_t row = y0 >> 16;
    if (row < 0) {
        row = 0;
    }
    while (row < (int64_t) height && (row << 16) < y1) {
        int64_t ya = y0 > (row << 16) ? y0 : (row << 16);
        int64_t yb = y1 < ((row + 1) << 16) ? y1 : ((row + 1) << 16);
        if (yb > ya) {
            int64_t xa = x0 + (x1 - x0) * (ya - y0) / (y1 - y0);
            int64_t xb = x0 + (x1 - x0) * (yb - y0) / (y1 - y0);
            acc_piece(&acc[row * (width + 2)], width, xa, xb, (yb - ya) * sign);
        }
        row = row + 1;
    }
}

static int64_t floor16(int64_t v) {
    return v >> 16;  // arithmetic shift: floor for negatives too
}

static int64_t ceil16(int64_t v) {
    return -((-v) >> 16);
}

bool ttf_render_glyph(const ttf_font* font, uint32_t glyph, uint32_t pixel_size, ttf_bitmap* out) {
    out->width = 0;
    out->height = 0;
    out->left = 0;
    out->top = 0;
    out->coverage = NULL;
    xform t;
    t.a = ((int64_t) pixel_size << 16) / font->units_per_em;
    t.d = t.a;
    t.b = 0;
    t.c = 0;
    t.e = 0;
    t.f = 0;
    g_edge_count = 0;
    g_edges_overflow = false;
    if (!emit_glyph(font, glyph, &t, 0) || g_edges_overflow) {
        return false;
    }
    if (g_edge_count == 0) {
        return true;  // nothing to draw
    }
    int64_t min_x = g_edges[0][0];
    int64_t max_x = min_x;
    int64_t min_y = g_edges[0][1];
    int64_t max_y = min_y;
    uint32_t e = 0;
    while (e < g_edge_count) {
        int k = 0;
        while (k < 2) {
            int64_t x = g_edges[e][k * 2];
            int64_t y = g_edges[e][k * 2 + 1];
            min_x = x < min_x ? x : min_x;
            max_x = x > max_x ? x : max_x;
            min_y = y < min_y ? y : min_y;
            max_y = y > max_y ? y : max_y;
            k = k + 1;
        }
        e = e + 1;
    }
    int64_t left = floor16(min_x);
    int64_t right = ceil16(max_x);
    int64_t bottom = floor16(min_y);
    int64_t top = ceil16(max_y);
    if (right <= left || top <= bottom) {
        return true;
    }
    uint32_t width = (uint32_t) (right - left);
    uint32_t height = (uint32_t) (top - bottom);
    if (width > MAX_GLYPH_PIXELS || height > MAX_GLYPH_PIXELS) {
        return false;
    }
    uint32_t acc_cells = (width + 2) * height;
    int32_t* acc = (int32_t*) kalloc((uint64_t) acc_cells * 4);
    uint8_t* coverage = (uint8_t*) kalloc((uint64_t) width * height);
    if (acc == NULL || coverage == NULL) {
        if (acc != NULL) {
            kfree(acc);
        }
        if (coverage != NULL) {
            kfree(coverage);
        }
        return false;
    }
    uint32_t c = 0;
    while (c < acc_cells) {
        acc[c] = 0;
        c = c + 1;
    }
    // Bitmap space: origin at the box's top-left, y pointing down.
    int64_t origin_x = left << 16;
    int64_t origin_y = top << 16;
    e = 0;
    while (e < g_edge_count) {
        raster_edge(acc, width, height, g_edges[e][0] - origin_x, origin_y - g_edges[e][1],
                    g_edges[e][2] - origin_x, origin_y - g_edges[e][3]);
        e = e + 1;
    }
    uint32_t y = 0;
    while (y < height) {
        int64_t sum = 0;
        uint32_t x = 0;
        while (x < width) {
            sum = sum + acc[y * (width + 2) + x];
            int64_t v = abs64(sum);  // nonzero winding: either direction is "inside"
            if (v > FIX_ONE) {
                v = FIX_ONE;
            }
            coverage[y * width + x] = (uint8_t) ((v * 255 + FIX_ONE / 2) >> 16);
            x = x + 1;
        }
        y = y + 1;
    }
    kfree(acc);
    out->width = width;
    out->height = height;
    out->left = (int32_t) left;
    out->top = (int32_t) top;
    out->coverage = coverage;
    return true;
}

// --- UTF-8 ---

uint32_t utf8_next(const char** s) {
    const uint8_t* p = (const uint8_t*) *s;
    uint32_t c = p[0];
    if (c < 0x80) {
        *s = *s + 1;
        return c;
    }
    int extra;
    uint32_t min;
    if ((c & 0xE0) == 0xC0) {
        extra = 1;
        c = c & 0x1F;
        min = 0x80;
    } else if ((c & 0xF0) == 0xE0) {
        extra = 2;
        c = c & 0x0F;
        min = 0x800;
    } else if ((c & 0xF8) == 0xF0) {
        extra = 3;
        c = c & 0x07;
        min = 0x10000;
    } else {
        *s = *s + 1;
        return 0xFFFD;
    }
    int i = 1;
    while (i <= extra) {
        if ((p[i] & 0xC0) != 0x80) {
            *s = *s + 1;
            return 0xFFFD;
        }
        c = (c << 6) | (p[i] & 0x3F);
        i = i + 1;
    }
    *s = *s + 1 + extra;
    if (c < min || c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF)) {
        return 0xFFFD;  // overlong, out of range, or a surrogate
    }
    return c;
}

// --- the system font + glyph cache ---

#pragma GCC visibility push(hidden)
extern uint8_t g_font_ttf_start;
extern uint8_t g_font_ttf_end;
extern uint8_t g_font_mono_ttf_start;
extern uint8_t g_font_mono_ttf_end;
#pragma GCC visibility pop

static ttf_font g_fonts[TTF_FACE_COUNT];
static int g_font_state[TTF_FACE_COUNT];  // 0 = not tried, 1 = ok, -1 = failed

const ttf_font* ttf_face(uint32_t face) {
    if (face >= TTF_FACE_COUNT) {
        return NULL;
    }
    if (g_font_state[face] == 0) {
        const uint8_t* start = face == TTF_FACE_MONO ? &g_font_mono_ttf_start : &g_font_ttf_start;
        const uint8_t* end = face == TTF_FACE_MONO ? &g_font_mono_ttf_end : &g_font_ttf_end;
        g_font_state[face] = ttf_init(&g_fonts[face], start, (uint32_t) (end - start)) ? 1 : -1;
    }
    return g_font_state[face] == 1 ? &g_fonts[face] : NULL;
}

const ttf_font* ttf_system_font(void) {
    return ttf_face(TTF_FACE_SANS);
}

uint32_t ttf_text_width(const char* text, uint32_t size) {
    const ttf_font* f = ttf_face(TTF_SIZE_FACE(size));
    uint32_t pixel_size = TTF_SIZE_PIXELS(size);
    if (f == NULL) {
        return 0;
    }
    uint64_t units = 0;
    while (*text != '\0') {
        units = units + ttf_advance_width(f, ttf_glyph_index(f, utf8_next(&text)));
    }
    return (uint32_t) ((units * pixel_size + f->units_per_em / 2) / f->units_per_em);
}

uint32_t ttf_line_height(uint32_t size) {
    const ttf_font* f = ttf_face(TTF_SIZE_FACE(size));
    uint32_t pixel_size = TTF_SIZE_PIXELS(size);
    if (f == NULL) {
        return 0;
    }
    int64_t units = (int64_t) f->ascender - f->descender + f->line_gap;
    return (uint32_t) ((units * pixel_size + f->units_per_em - 1) / f->units_per_em);
}

#define GLYPH_CACHE_SLOTS 256

typedef struct {
    bool used;
    uint32_t glyph;
    uint32_t size;
    ttf_bitmap bitmap;
} cache_entry;

static cache_entry g_cache[GLYPH_CACHE_SLOTS];
static uint32_t g_cache_next;

const ttf_bitmap* ttf_cached_glyph(uint32_t glyph, uint32_t pixel_size) {
    const ttf_font* f = ttf_face(TTF_SIZE_FACE(pixel_size));
    if (f == NULL) {
        return NULL;
    }
    uint32_t i = 0;
    while (i < GLYPH_CACHE_SLOTS) {
        if (g_cache[i].used && g_cache[i].glyph == glyph && g_cache[i].size == pixel_size) {
            return &g_cache[i].bitmap;
        }
        i = i + 1;
    }
    cache_entry* slot = &g_cache[g_cache_next % GLYPH_CACHE_SLOTS];  // round-robin eviction
    g_cache_next = g_cache_next + 1;
    if (slot->used && slot->bitmap.coverage != NULL) {
        kfree(slot->bitmap.coverage);
    }
    slot->used = false;
    if (!ttf_render_glyph(f, glyph, TTF_SIZE_PIXELS(pixel_size), &slot->bitmap)) {
        return NULL;
    }
    slot->glyph = glyph;
    slot->size = pixel_size;
    slot->used = true;
    return &slot->bitmap;
}
