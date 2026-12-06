// `fonttest` - checks the TrueType engine (kernel/gfx/ttf, Faza II point
// 20) against numbers a host script computes independently from the same
// font file: table values, glyph indices and advances, and - the real
// rasterizer check - each glyph's total coverage, which for an exact-area
// rasterizer must equal 255 x the outline's area in pixels.

#include "fonttest.h"
#include "../../../kernel/drivers/io/io.h"
#include "../../../kernel/lib/strings.h"
#include "../../../kernel/gfx/ttf/ttf.h"
#include "../../../kernel/mm/heap/heap.h"

static void out_hex(const char* label, uint64_t value) {
    serial_print(label);
    serial_print("0x");
    print_hex(value);
}

void cmd_fonttest(void) {
    const ttf_font* f = ttf_system_font();
    if (f == NULL) {
        serial_print("font: system font failed to parse\n");
        return;
    }
    out_hex("font: upem=", f->units_per_em);
    out_hex(" glyphs=", f->num_glyphs);
    out_hex(" ascender=", (uint16_t) f->ascender);
    out_hex(" descender=", (uint16_t) f->descender);
    out_hex(" line_gap=", (uint16_t) f->line_gap);
    out_hex(" cmap_format=", f->cmap_format);
    serial_print("\n");

    static const uint32_t codepoints[] = { 0x41, 0x67, 0x107, 0x402, 0x20AC, 0x1F600 };
    uint32_t i = 0;
    while (i < sizeof(codepoints) / sizeof(codepoints[0])) {
        uint32_t g = ttf_glyph_index(f, codepoints[i]);
        out_hex("font: cp=", codepoints[i]);
        out_hex(" glyph=", g);
        out_hex(" advance=", ttf_advance_width(f, g));
        serial_print("\n");
        i = i + 1;
    }

    static const uint32_t rendered[] = { 'O', 'A', 'g', '&', 0x107, 0x402 };
    i = 0;
    while (i < sizeof(rendered) / sizeof(rendered[0])) {
        ttf_bitmap bm;
        bool ok = ttf_render_glyph(f, ttf_glyph_index(f, rendered[i]), 48, &bm);
        uint64_t sum = 0;
        uint32_t k = 0;
        while (ok && k < bm.width * bm.height) {
            sum = sum + bm.coverage[k];
            k = k + 1;
        }
        out_hex("font: render48 cp=", rendered[i]);
        out_hex(" ok=", ok);
        out_hex(" w=", bm.width);
        out_hex(" h=", bm.height);
        out_hex(" left=", (uint64_t) (int64_t) bm.left);
        out_hex(" top=", (uint64_t) (int64_t) bm.top);
        out_hex(" coverage_sum=", sum);
        serial_print("\n");
        if (bm.coverage != NULL) {
            kfree(bm.coverage);
        }
        i = i + 1;
    }
    // "Zdravo, svete! ćčšđž" in UTF-8.
    const char* text = "Zdravo, svete! \xC4\x87\xC4\x8D\xC5\xA1\xC4\x91\xC5\xBE";
    out_hex("font: text_width24=", ttf_text_width(text, 24));
    out_hex(" line_height24=", ttf_line_height(24));
    serial_print("\n");
}

#include "../../../kernel/gfx/window/window.h"

// `fontdemo` - a window of anti-aliased text at several sizes, for a
// visual check (QEMU screendump).
void cmd_fontdemo(void) {
    int id = window_create(60, 60, 640, 360, 0xFFFFFF, 0x3050A0);
    if (id < 0) {
        serial_print("fontdemo: window_create failed\n");
        return;
    }
    window_fill_content_rect(id, 0, 0, 640, 360, 0xFFFFFF);
    uint32_t sizes[] = { 12, 16, 24, 32, 48 };
    int32_t y = 6;
    uint32_t i = 0;
    while (i < 5) {
        // "Zdravo, svete! ćčšđž Ђурђевдан €"
        window_draw_text_ttf(id, 10, y, sizes[i], 0x202020,
                             "Zdravo, svete! \xC4\x87\xC4\x8D\xC5\xA1\xC4\x91\xC5\xBE "
                             "\xD0\x82\xD1\x83\xD1\x80\xD1\x92\xD0\xB5\xD0\xB2\xD0\xB4\xD0\xB0\xD0\xBD \xE2\x82\xAC");
        y = y + (int32_t) ttf_line_height(sizes[i]) + 4;
        i = i + 1;
    }
    window_fill_content_rect(id, 10, 300, 300, 50, 0x3050A0);
    window_draw_text_ttf(id, 20, 306, 28, 0xFFFFFF, "Bela na plavoj");
    compositor_redraw();
    serial_print("fontdemo: drawn\n");
}
