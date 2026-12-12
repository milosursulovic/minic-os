#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Hand-written TrueType font engine (Faza II point 20, shared kernel <->
// ring3 since P8): parses a .ttf (head, maxp, hhea, hmtx, cmap formats
// 4/12, loca, glyf - simple and composite glyphs) and rasterizes glyph
// outlines with exact-area anti-aliasing. Everything is fixed-point: the
// kernel is built with -mgeneral-regs-only, so there's no FPU math
// anywhere, and ring3 builds of this file produce the same bits.
//
// Rendering is unhinted (no bytecode interpreter) - the anti-aliasing
// carries the quality, as in most modern rasterizers. No shaping or
// kerning tables (GSUB/GPOS/kern): text is laid out glyph by glyph using
// each glyph's advance width.
//
// No allocator: a glyph is rendered in two steps into the caller's
// memory - ttf_outline_glyph() fills a ttf_workspace and gives the
// bitmap's size, then ttf_rasterize() writes the coverage. The kernel's
// wrapper with the built-in faces and a glyph cache is kernel/gfx/ttf/.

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

#define TTF_MAX_POINTS 2048
#define TTF_MAX_EDGES 8192
#define TTF_MAX_GLYPH_PIXELS 512  // per side

// One glyph's flattened outline (~150KB: keep it off the stack).
typedef struct {
    int32_t edges[TTF_MAX_EDGES][4];
    uint32_t edge_count;
    bool overflow;
    uint8_t flags[TTF_MAX_POINTS];
    int32_t px[TTF_MAX_POINTS];
    int32_t py[TTF_MAX_POINTS];
} ttf_workspace;

bool ttf_init(ttf_font* font, const uint8_t* data, uint32_t length);
// 0 = the .notdef glyph (no mapping).
uint32_t ttf_glyph_index(const ttf_font* font, uint32_t codepoint);
uint16_t ttf_advance_width(const ttf_font* font, uint32_t glyph);  // font units

// Step 1: outlines `glyph` at `pixel_size` pixels per em into ws and sets
// out's width/height/left/top (coverage stays NULL). An empty glyph
// (space) gives 0x0. False if the outline is malformed or too complex.
bool ttf_outline_glyph(const ttf_font* font, uint32_t glyph, uint32_t pixel_size, ttf_workspace* ws,
                       ttf_bitmap* out);
// The same at a size in 1/64 pixels per em, moved right by x_offset64/64
// of a pixel (subpixel glyph positions); ttf_outline_glyph(size) is
// ttf_outline_glyph_fx(size << 6, 0).
bool ttf_outline_glyph_fx(const ttf_font* font, uint32_t glyph, uint32_t size64, int32_t x_offset64, ttf_workspace* ws,
                          ttf_bitmap* out);
// int32_t cells of accumulator ttf_rasterize() needs for that box.
uint32_t ttf_accumulator_cells(const ttf_bitmap* box);
// Step 2: coverage (box->width * box->height bytes) from ws's outline.
void ttf_rasterize(const ttf_workspace* ws, const ttf_bitmap* box, int32_t* acc, uint8_t* coverage);

// Horizontal advance of UTF-8 `text` (sum of advance widths, rounded once
// at the end) and the line height (ascender - descender + line gap), in
// pixels at pixel_size.
uint32_t ttf_text_width_px(const ttf_font* font, const char* text, uint32_t pixel_size);
uint32_t ttf_line_height_px(const ttf_font* font, uint32_t pixel_size);

// Decodes one UTF-8 sequence at *s, advancing it. Malformed input gives
// U+FFFD and consumes one byte.
uint32_t utf8_next(const char** s);

#pragma GCC visibility pop
