// The third build of proc/demo/gfx_test/gfx_check.c: on the host, from
// the repository's own asset files, printing exactly what the kernel's
// `gfxtest` and the ring3 program print. tools/gfx_test/compare.sh diffs
// the three.

#include <stdio.h>
#include <stdlib.h>
#include "../../proc/demo/gfx_test/gfx_check.h"

static void report(void* ctx, const char* label, uint64_t value) {
    (void) ctx;
    printf("gfx: %s=0x%llx\n", label, (unsigned long long) value);
}

static uint8_t* read_file(const char* path, uint32_t* len) {
    FILE* f = fopen(path, "rb");
    if (!f) {
        perror(path);
        exit(2);
    }
    fseek(f, 0, SEEK_END);
    *len = (uint32_t) ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t* buf = malloc(*len);
    if (fread(buf, 1, *len, f) != *len) {
        exit(2);
    }
    fclose(f);
    return buf;
}

static void png(const char* name, const char* path, gfx_arena* arena) {
    uint32_t len;
    uint8_t* data = read_file(path, &len);
    gfx_check_png(name, data, len, arena, report, NULL);
    free(data);
}

static void font(const char* name, const char* path, gfx_arena* arena) {
    uint32_t len;
    uint8_t* data = read_file(path, &len);
    gfx_check_font(name, data, len, arena, report, NULL);
    free(data);
}

int main(void) {
    gfx_arena arena = {malloc(8u << 20), 8u << 20, 0};
    gfx_check_inflate(&arena, report, NULL);
    png("wallpaper", "assets/wallpaper.png", &arena);
    png("icon", "assets/icon.png", &arena);
    png("cursor", "assets/cursor.png", &arena);
    png("linkedin", "assets/linkedin_banner.png", &arena);
    png("facebook", "assets/facebook_banner.png", &arena);
    font("sans", "assets/fonts/DejaVuSans.ttf", &arena);
    font("mono", "assets/fonts/DejaVuSansMono.ttf", &arena);
    report(NULL, "done", 1);
    free(arena.base);
    return 0;
}
