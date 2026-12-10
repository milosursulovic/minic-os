// `gfxtest` - the shared graphics libraries (proc/lib/inflate, png, ttf)
// checked inside the kernel with proc/demo/gfx_test/gfx_check.c; `gfxtest
// ring3` runs the same check in a ring3 program. P8: both print the same
// lines from the same inputs (the kernel's embedded fonts are the very
// files /ext2/fonts holds - the reported file hashes show it).

#include "gfxtest.h"
#include "process.h"
#include "../../../kernel/drivers/io/io.h"
#include "../../../kernel/lib/strings.h"
#include "../../../kernel/fs/vfs/vfs.h"
#include "../../../kernel/mm/frames/frames.h"
#include "../../../proc/demo/gfx_test/gfx_check.h"

#define ARENA_FRAMES 2048  // 8MB: the biggest picture decodes in ~4.5MB
#define FILE_MAX (64 * 1024)

#pragma GCC visibility push(hidden)
extern uint8_t g_font_ttf_start;
extern uint8_t g_font_ttf_end;
extern uint8_t g_font_mono_ttf_start;
extern uint8_t g_font_mono_ttf_end;
#pragma GCC visibility pop

static void report(void* ctx, const char* label, uint64_t value) {
    (void) ctx;
    serial_print("gfx: ");
    serial_print(label);
    serial_print("=0x");
    serial_print_hex(value);
    serial_print("\n");
}

static void check_png(const char* name, const char* path, uint8_t* file, gfx_arena* arena) {
    int n = vfs_read(path, file, FILE_MAX, 0);
    if (n <= 0) {
        report(NULL, "cannot read input", 0);
        return;
    }
    gfx_check_png(name, file, (uint32_t) n, arena, report, NULL);
}

void cmd_gfxtest(const char* args) {
    if (args[0] == 'r') {  // "ring3"
        cmd_gfxtest_ring3();
        return;
    }
    uint8_t* base = (uint8_t*) alloc_frames_contiguous(ARENA_FRAMES);
    if (base == NULL) {
        serial_print("gfx: no memory for the arena\n");
        return;
    }
    gfx_arena arena;
    arena.base = base + FILE_MAX;
    arena.size = (size_t) ARENA_FRAMES * 4096 - FILE_MAX;
    arena.used = 0;
    gfx_check_inflate(&arena, report, NULL);
    check_png("wallpaper", "/ext2/pictures/wallpaper.png", base, &arena);
    check_png("icon", "/ext2/pictures/icon.png", base, &arena);
    check_png("cursor", "/ext2/pictures/cursor.png", base, &arena);
    check_png("linkedin", "/ext2/pictures/linkedin_banner.png", base, &arena);
    check_png("facebook", "/ext2/pictures/facebook_banner.png", base, &arena);
    gfx_check_font("sans", &g_font_ttf_start, (uint32_t) (&g_font_ttf_end - &g_font_ttf_start), &arena, report, NULL);
    gfx_check_font("mono", &g_font_mono_ttf_start, (uint32_t) (&g_font_mono_ttf_end - &g_font_mono_ttf_start),
                   &arena, report, NULL);
    report(NULL, "done", 1);
    free_frames_contiguous(base, ARENA_FRAMES);
}
