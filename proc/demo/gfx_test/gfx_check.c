// See gfx_check.h.

#include "gfx_check.h"
#include "inflate_vectors.h"
#include "../../lib/inflate/inflate.h"
#include "../../lib/png/png_core.h"
#include "../../lib/ttf/ttf.h"

uint64_t gfx_hash(const uint8_t* data, size_t len, uint64_t h) {
    for (size_t i = 0; i < len; i++) {
        h ^= data[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

static void* arena_take(gfx_arena* a, size_t bytes) {
    size_t at = (a->used + 15) & ~(size_t) 15;
    if (at + bytes > a->size) {
        return NULL;
    }
    a->used = at + bytes;
    return a->base + at;
}

// "<prefix> <label>" into out.
static void label2(char* out, size_t cap, const char* a, const char* b) {
    size_t n = 0;
    for (const char* p = a; *p && n + 1 < cap; p++) {
        out[n++] = *p;
    }
    if (n + 1 < cap) {
        out[n++] = ' ';
    }
    for (const char* p = b; *p && n + 1 < cap; p++) {
        out[n++] = *p;
    }
    out[n] = 0;
}

void gfx_check_inflate(gfx_arena* arena, gfx_report report, void* ctx) {
    size_t mark = arena->used;
    uint32_t passed = 0;
    for (int i = 0; i < INFLATE_VECTOR_COUNT; i++) {
        const uint64_t* v = INFLATE_VECTOR_TABLE[i];
        uint32_t cap = (uint32_t) v[2] + 64;  // room for a stream that inflates too far
        uint8_t* out = (uint8_t*) arena_take(arena, cap);
        uint32_t got = 0;
        bool ok = out != NULL && inflate(INFLATE_VECTOR_DATA + v[0], (uint32_t) v[1], out, cap, &got);
        bool correct = v[4] ? ok && got == v[2] && gfx_hash(out, got, GFX_HASH_INIT) == v[3] : !ok;
        passed += correct;
        report(ctx, "inflate vector ok", (uint64_t) ok);
        report(ctx, "inflate vector length", got);
        report(ctx, "inflate vector as expected", (uint64_t) correct);
        arena->used = mark;
    }
    report(ctx, "inflate vectors passed", passed);
    report(ctx, "inflate vectors total", INFLATE_VECTOR_COUNT);
}

void gfx_check_png(const char* name, const uint8_t* data, uint32_t len, gfx_arena* arena, gfx_report report,
                   void* ctx) {
    char label[64];
    size_t mark = arena->used;
    label2(label, sizeof(label), name, "file hash");
    report(ctx, label, gfx_hash(data, len, GFX_HASH_INIT));
    png_info* info = (png_info*) arena_take(arena, sizeof(png_info));
    bool ok = info != NULL && png_parse(data, len, info);
    uint8_t* scratch = ok ? (uint8_t*) arena_take(arena, png_scratch_size(info)) : NULL;
    uint32_t* pixels = ok ? (uint32_t*) arena_take(arena, (size_t) info->width * info->height * 4) : NULL;
    ok = ok && scratch != NULL && pixels != NULL && png_decode_into(data, len, info, scratch, pixels);
    label2(label, sizeof(label), name, "decoded");
    report(ctx, label, (uint64_t) ok);
    if (ok) {
        label2(label, sizeof(label), name, "width");
        report(ctx, label, info->width);
        label2(label, sizeof(label), name, "height");
        report(ctx, label, info->height);
        label2(label, sizeof(label), name, "pixel hash");
        report(ctx, label, gfx_hash((const uint8_t*) pixels, (size_t) info->width * info->height * 4, GFX_HASH_INIT));
    }
    arena->used = mark;
}

void gfx_check_font(const char* name, const uint8_t* data, uint32_t len, gfx_arena* arena, gfx_report report,
                    void* ctx) {
    char label[64];
    size_t mark = arena->used;
    label2(label, sizeof(label), name, "file hash");
    report(ctx, label, gfx_hash(data, len, GFX_HASH_INIT));
    ttf_font font;
    bool ok = ttf_init(&font, data, len);
    label2(label, sizeof(label), name, "parsed");
    report(ctx, label, (uint64_t) ok);
    ttf_workspace* ws = (ttf_workspace*) arena_take(arena, sizeof(ttf_workspace));
    if (!ok || ws == NULL) {
        arena->used = mark;
        return;
    }
    label2(label, sizeof(label), name, "units per em");
    report(ctx, label, font.units_per_em);
    label2(label, sizeof(label), name, "glyphs");
    report(ctx, label, font.num_glyphs);

    // Latin, Serbian Latin and Cyrillic, punctuation, digits.
    const char* text = "Zdravo, svete! \xC4\x87\xC4\x8D\xC5\xA1\xC4\x91\xC5\xBE \xD0\x8B\xD0\xB8\xD1\x80\xD0\xB8"
                       "\xD0\xBB\xD0\xB8\xD1\x86\xD0\xB0 0123456789 &@#%";
    static const uint32_t sizes[4] = {9, 14, 24, 48};
    uint64_t all = GFX_HASH_INIT;
    uint64_t total_coverage = 0;
    uint32_t rendered = 0;
    for (int s = 0; s < 4; s++) {
        uint32_t px = sizes[s];
        const char* p = text;
        while (*p) {
            uint32_t glyph = ttf_glyph_index(&font, utf8_next(&p));
            ttf_bitmap box;
            size_t glyph_mark = arena->used;
            bool drawn = ttf_outline_glyph(&font, glyph, px, ws, &box);
            if (drawn && box.width > 0 && box.height > 0) {
                int32_t* acc = (int32_t*) arena_take(arena, (size_t) ttf_accumulator_cells(&box) * 4);
                uint8_t* coverage = (uint8_t*) arena_take(arena, (size_t) box.width * box.height);
                drawn = acc != NULL && coverage != NULL;
                if (drawn) {
                    ttf_rasterize(ws, &box, acc, coverage);
                    for (uint32_t k = 0; k < box.width * box.height; k++) {
                        total_coverage += coverage[k];
                    }
                    all = gfx_hash(coverage, (size_t) box.width * box.height, all);
                }
            }
            uint8_t meta[17];
            meta[0] = (uint8_t) drawn;
            for (int k = 0; k < 4; k++) {
                meta[1 + k] = (uint8_t) (box.width >> (8 * k));
                meta[5 + k] = (uint8_t) (box.height >> (8 * k));
                meta[9 + k] = (uint8_t) ((uint32_t) box.left >> (8 * k));
                meta[13 + k] = (uint8_t) ((uint32_t) box.top >> (8 * k));
            }
            all = gfx_hash(meta, sizeof(meta), all);
            rendered++;
            arena->used = glyph_mark;
        }
        char sz[24];
        size_t n = 0;
        const char* w = "text width at ";
        while (*w) {
            sz[n++] = *w++;
        }
        sz[n++] = (char) ('0' + px / 10);
        sz[n++] = (char) ('0' + px % 10);
        sz[n] = 0;
        label2(label, sizeof(label), name, sz);
        report(ctx, label, ttf_text_width_px(&font, text, px));
    }
    label2(label, sizeof(label), name, "line height at 24");
    report(ctx, label, ttf_line_height_px(&font, 24));
    label2(label, sizeof(label), name, "glyphs rendered");
    report(ctx, label, rendered);
    label2(label, sizeof(label), name, "total coverage");
    report(ctx, label, total_coverage);
    label2(label, sizeof(label), name, "render hash");
    report(ctx, label, all);
    arena->used = mark;
}
