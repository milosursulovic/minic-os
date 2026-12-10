// The kernel's side of text rendering - see ttf.h. The engine itself is
// proc/lib/ttf/ttf.c (shared with ring3); this file adds the built-in
// faces, the glyph cache and kalloc'd bitmaps.

#include "ttf.h"
#include "../../mm/heap/heap.h"

// One outline at a time: kernel text rendering runs from the compositor
// and the shell, never two glyphs at once on one workspace.
static ttf_workspace g_workspace;

bool ttf_render_glyph(const ttf_font* font, uint32_t glyph, uint32_t pixel_size, ttf_bitmap* out) {
    if (!ttf_outline_glyph(font, glyph, pixel_size, &g_workspace, out)) {
        return false;
    }
    if (out->width == 0 || out->height == 0) {
        return true;  // nothing to draw
    }
    int32_t* acc = (int32_t*) kalloc((uint64_t) ttf_accumulator_cells(out) * 4);
    uint8_t* coverage = (uint8_t*) kalloc((uint64_t) out->width * out->height);
    if (acc == NULL || coverage == NULL) {
        if (acc != NULL) {
            kfree(acc);
        }
        if (coverage != NULL) {
            kfree(coverage);
        }
        return false;
    }
    ttf_rasterize(&g_workspace, out, acc, coverage);
    kfree(acc);
    out->coverage = coverage;
    return true;
}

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
    return f == NULL ? 0 : ttf_text_width_px(f, text, TTF_SIZE_PIXELS(size));
}

uint32_t ttf_line_height(uint32_t size) {
    const ttf_font* f = ttf_face(TTF_SIZE_FACE(size));
    return f == NULL ? 0 : ttf_line_height_px(f, TTF_SIZE_PIXELS(size));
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
    for (uint32_t i = 0; i < GLYPH_CACHE_SLOTS; i++) {
        if (g_cache[i].used && g_cache[i].glyph == glyph && g_cache[i].size == pixel_size) {
            return &g_cache[i].bitmap;
        }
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
