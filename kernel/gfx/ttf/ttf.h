#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Hand-written TrueType font engine (Faza II point 20): parses a .ttf
// (head, maxp, hhea, hmtx, cmap formats 4/12, loca, glyf - simple and
// composite glyphs) and rasterizes glyph outlines with exact-area
// anti-aliasing. Everything is fixed-point: the kernel is built with
// -mgeneral-regs-only, so there's no FPU math anywhere.
//
// Rendering is unhinted (no bytecode interpreter) - the anti-aliasing
// carries the quality, as in most modern rasterizers. No shaping or
// kerning tables (GSUB/GPOS/kern): text is laid out glyph by glyph using
// each glyph's advance width.

typedef struct {
    const uint8_t* data;
    uint32_t length;
    uint32_t cmap;
    uint32_t glyf;
    uint32_t loca;
    uint32_t hmtx;
    uint32_t cmap_subtable;
    uint16_t cmap_format;  // 4 (BMP) or 12 (full Unicode)
    uint16_t units_per_em;
    uint16_t num_glyphs;
    uint16_t num_hmetrics;
    int16_t ascender;
    int16_t descender;
    int16_t line_gap;
    bool loca_long;
} ttf_font;

// An anti-aliased glyph image: coverage 0-255 per pixel, row-major.
// left/top place it relative to the pen position on the baseline: the
// bitmap's top-left pixel is at (pen_x + left, baseline_y - top).
typedef struct {
    uint32_t width;
    uint32_t height;
    int32_t left;
    int32_t top;
    uint8_t* coverage;
} ttf_bitmap;

bool ttf_init(ttf_font* font, const uint8_t* data, uint32_t length);
// 0 = the .notdef glyph (no mapping).
uint32_t ttf_glyph_index(const ttf_font* font, uint32_t codepoint);
uint16_t ttf_advance_width(const ttf_font* font, uint32_t glyph);  // font units
// Renders `glyph` at `pixel_size` pixels per em into a kalloc'd bitmap
// (the caller kfrees out->coverage). An empty glyph (space) gives a 0x0
// bitmap with coverage == NULL. False if the outline is malformed or too
// complex for the fixed buffers.
bool ttf_render_glyph(const ttf_font* font, uint32_t glyph, uint32_t pixel_size, ttf_bitmap* out);

// The built-in faces: the UI font (assets/fonts/DejaVuSans.ttf) and a
// monospace one for terminals (DejaVuSansMono.ttf), both embedded.
#define TTF_FACE_SANS 0
#define TTF_FACE_MONO 1
#define TTF_FACE_COUNT 2

// Every `pixel_size` below may carry a face in its upper half:
// TTF_SIZE(TTF_FACE_MONO, 14). A plain size means the UI font.
#define TTF_SIZE(face, pixels) (((uint32_t) (face) << 16) | (pixels))
#define TTF_SIZE_PIXELS(size) ((size) & 0xFFFFu)
#define TTF_SIZE_FACE(size) ((size) >> 16)

// Each face is parsed once on first use; NULL if it doesn't parse (or
// face is out of range).
const ttf_font* ttf_face(uint32_t face);
const ttf_font* ttf_system_font(void);  // the UI font

// Decodes one UTF-8 sequence at *s, advancing it. Malformed input gives
// U+FFFD and consumes one byte.
uint32_t utf8_next(const char** s);

// Text in the system font: horizontal advance of `text` at `pixel_size`
// (sum of advance widths, rounded once at the end), and the line height
// (ascender - descender + line gap).
uint32_t ttf_text_width(const char* text, uint32_t pixel_size);
uint32_t ttf_line_height(uint32_t pixel_size);
// The cached rendering of one glyph of the size's face (owned by the
// cache - don't free). NULL if it can't be rendered.
const ttf_bitmap* ttf_cached_glyph(uint32_t glyph, uint32_t pixel_size);

#pragma GCC visibility pop
