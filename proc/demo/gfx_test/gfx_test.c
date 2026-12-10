// The shared graphics libraries checked from ring3: spawned by the
// shell's `gfxtest ring3`. Runs gfx_check.c - the same file the kernel's
// `gfxtest` runs - on the same inputs from /ext2, so the two outputs must
// match line for line (tools/gfx_test/compare.sh diffs them with the
// host build too).

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../gui_toolkit.h"
#include "gfx_check.h"

#define ARENA_SIZE (8u << 20)
#define FILE_MAX (1u << 20)

static void report(void* ctx, const char* label, uint64_t value) {
    (void) ctx;
    char line[96];
    size_t n = 0;
    const char* prefix = "gfx: ";
    while (*prefix) {
        line[n++] = *prefix++;
    }
    while (*label && n + 4 < sizeof(line)) {
        line[n++] = *label++;
    }
    line[n++] = '=';
    line[n++] = '0';
    line[n++] = 'x';
    line[n] = 0;
    gt_debug_print(line, value);
}

static void check_file(const char* name, const char* path, bool font, uint8_t* file, gfx_arena* arena) {
    int n = gt_vfs_read((char*) path, file, FILE_MAX);
    if (n <= 0) {
        report(NULL, "cannot read input", 0);
        return;
    }
    if (font) {
        gfx_check_font(name, file, (uint32_t) n, arena, report, NULL);
    } else {
        gfx_check_png(name, file, (uint32_t) n, arena, report, NULL);
    }
}

__attribute__((section(".text.start"))) void _start(void) {
    gfx_arena arena;
    arena.base = (uint8_t*) gt_mem_map(ARENA_SIZE, GT_MEM_READ | GT_MEM_WRITE);
    arena.size = ARENA_SIZE;
    arena.used = 0;
    uint8_t* file = (uint8_t*) gt_mem_map(FILE_MAX, GT_MEM_READ | GT_MEM_WRITE);
    if (arena.base == NULL || file == NULL) {
        report(NULL, "out of memory", 0);
        gt_syscall(12, 0, 0, 0);
    }
    gfx_check_inflate(&arena, report, NULL);
    check_file("wallpaper", "/ext2/pictures/wallpaper.png", false, file, &arena);
    check_file("icon", "/ext2/pictures/icon.png", false, file, &arena);
    check_file("cursor", "/ext2/pictures/cursor.png", false, file, &arena);
    check_file("linkedin", "/ext2/pictures/linkedin_banner.png", false, file, &arena);
    check_file("facebook", "/ext2/pictures/facebook_banner.png", false, file, &arena);
    check_file("sans", "/ext2/fonts/DejaVuSans.ttf", true, file, &arena);
    check_file("mono", "/ext2/fonts/DejaVuSansMono.ttf", true, file, &arena);
    report(NULL, "done", 1);
    gt_syscall(12, 0, 0, 0);
}
