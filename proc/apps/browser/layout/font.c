// Fonts for layout: which face a box uses, its metrics at the box's size,
// and advances - rounded the way Blink rounds them, so line breaks and
// widths match Chrome's for the same font file.

#include "lbox.h"

uint32_t lfont_utf8(const char* s, uint32_t len, uint32_t* i) {
    const uint8_t* p = (const uint8_t*) s;
    uint32_t k = *i;
    uint32_t c = p[k];
    uint32_t n = c < 0x80 ? 1 : c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
    if (k + n > len) {
        *i = k + 1;
        return 0xFFFD;
    }
    uint32_t cp = n == 1 ? c : n == 2 ? c & 0x1F : n == 3 ? c & 0x0F : c & 0x07;
    for (uint32_t j = 1; j < n; j++) {
        cp = (cp << 6) | (p[k + j] & 0x3F);
    }
    *i = k + n;
    return cp;
}

static float round_px(float v) {
    // Skia's SkScalarRoundToScalar.
    float f = v + 0.5f;
    float t = (float) (int64_t) f;
    return t > f ? t - 1.0f : t;
}

static int64_t spacing_hu(const css_value* v) {
    if (v->type != CV_LEN) {
        return 0;  // normal
    }
    return (int64_t) (v->num * 65536.0f);
}

// The face to use for face: itself, the family's regular face, the other
// family's.
static uint8_t usable(const layout_fonts* fonts, uint8_t face) {
    const uint8_t order[4] = {face, (uint8_t) (face & LF_MONO), (uint8_t) (face ^ LF_MONO),
                              (uint8_t) ((face & LF_MONO) ^ LF_MONO)};
    for (int k = 0; k < 4; k++) {
        if (fonts->ok[order[k]]) {
            return order[k];
        }
    }
    return face;
}

// The glyph for cp in face, or in the other family's face of the same
// style when face lacks it (*face updated).
static uint32_t glyph_in(const layout_fonts* fonts, uint8_t* face, uint32_t cp) {
    uint32_t g = ttf_glyph_index(&fonts->face[*face], cp);
    uint8_t other = usable(fonts, (uint8_t) (*face ^ LF_MONO));
    if (g == 0 && other != *face && fonts->ok[other]) {
        uint32_t g2 = ttf_glyph_index(&fonts->face[other], cp);
        if (g2 != 0) {
            *face = other;
            return g2;
        }
    }
    return g;
}

void lfont_get(const layout_fonts* fonts, const lbox* b, lfont* out) {
    const css_style* st = b->st;
    out->fonts = fonts;
    out->face = usable(fonts, b->face);
    float size = st->v[P_FONT_SIZE].num;
    if (size < 0) {
        size = 0;
    }
    // Blink's font cache keys a font by its size in 1/100 px (truncated):
    // the font is used at that size.
    float scaled = size * 100.0f;
    out->size = scaled < 4.0e9f ? (float) (uint32_t) scaled / 100.0f : size;
    const ttf_font* f = &fonts->face[out->face];
    float upem = fonts->ok[out->face] && f->units_per_em ? (float) f->units_per_em : 2048.0f;
    out->scale = out->size / upem;
    float asc = fonts->ok[out->face] ? (float) f->ascender : 1901.0f;
    float desc = fonts->ok[out->face] ? (float) -f->descender : 483.0f;
    float gap = fonts->ok[out->face] ? (float) f->line_gap : 0.0f;
    float a = round_px(asc * out->scale);
    float d = round_px(desc * out->scale);
    float g = round_px(gap * out->scale);
    out->ascent = (lu) a * LU_ONE;
    out->descent = (lu) d * LU_ONE;
    out->line_spacing = (lu) (a + d + g) * LU_ONE;
    out->x_height = lu_from_px(1120.0f * out->scale);  // the top of DejaVu's 'x' (every face)
    out->letter_spacing = spacing_hu(&st->v[P_LETTER_SPACING]);
    out->word_spacing = spacing_hu(&st->v[P_WORD_SPACING]);
}

uint32_t lfont_glyph(const lfont* f, uint32_t cp, uint8_t* face_out) {
    const layout_fonts* fonts = f->fonts;
    uint8_t face = f->face;
    *face_out = face;
    if (!fonts->ok[face]) {
        return 0;
    }
    uint32_t g = glyph_in(fonts, &face, cp);
    *face_out = face;
    return g;
}

int64_t lfont_advance(const lfont* f, uint32_t cp) {
    if (cp == 0x00AD || cp == 0x200B || cp == 0x200C || cp == 0x200D || cp == 0xFEFF || cp < 0x20) {
        return 0;  // soft hyphen, zero-width characters, controls
    }
    const layout_fonts* fonts = f->fonts;
    uint8_t face = f->face;
    if (!fonts->ok[face]) {
        return (int64_t) (f->size * 0.6f * 65536.0f);
    }
    uint32_t g = glyph_in(fonts, &face, cp);
    const ttf_font* tf = &fonts->face[face];
    float a = (float) ttf_advance_width(tf, g) * (f->size / (float) tf->units_per_em);
    int64_t hu = (int64_t) (a * 65536.0f);  // Skia to HarfBuzz: truncated to 16.16
    hu += f->letter_spacing;
    if (cp == ' ' || cp == 0xA0) {
        hu += f->word_spacing;
    }
    return hu;
}

lu lfont_line_height(const lfont* f, const css_style* st) {
    const css_value* v = &st->v[P_LINE_HEIGHT];
    if (v->type == CV_NUM) {
        // A number is a percentage of the font size, against LayoutUnit(size).
        float size = (float) lu_from_px(st->v[P_FONT_SIZE].num) / 64.0f;
        return lu_from_px(size * v->num);
    }
    if (v->type == CV_LEN) {
        return lu_from_px(v->num);
    }
    return f->line_spacing;
}
