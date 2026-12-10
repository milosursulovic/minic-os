#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../../proc/lib/ttf/ttf.h"

#pragma GCC visibility push(hidden)

// The kernel's text rendering on top of the shared TrueType engine
// (proc/lib/ttf/): the two built-in faces, a glyph cache, and the
// one-call renderer kernel code uses.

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

// Text in the size's face: horizontal advance of `text` and the line
// height (see ttf_text_width_px / ttf_line_height_px).
uint32_t ttf_text_width(const char* text, uint32_t pixel_size);
uint32_t ttf_line_height(uint32_t pixel_size);
// The cached rendering of one glyph of the size's face (owned by the
// cache - don't free). NULL if it can't be rendered.
const ttf_bitmap* ttf_cached_glyph(uint32_t glyph, uint32_t pixel_size);

#pragma GCC visibility pop
