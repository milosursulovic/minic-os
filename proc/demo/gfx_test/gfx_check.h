#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// One check of the shared graphics libraries (proc/lib/inflate, png,
// ttf), compiled three times: into the kernel (shell `gfxtest`), into a
// ring3 program (shell `gfxtest ring3`, proc/demo/gfx_test) and on the
// host (tools/gfx_test/host.c). Each prints the same "label value" lines
// from the same input files; P8's criterion is that all three agree
// byte for byte - one source, the same results everywhere.
//
// Portable C like the libraries: no libc, memory from the caller's arena.

typedef void (*gfx_report)(void* ctx, const char* label, uint64_t value);

typedef struct {
    uint8_t* base;
    size_t size;
    size_t used;
} gfx_arena;

// The inflate vectors (Python zlib streams): each line is the result
// against the expected length and hash, plus a pass count.
void gfx_check_inflate(gfx_arena* arena, gfx_report report, void* ctx);
// Decodes one PNG: size and an FNV-1a 64 hash of the pixels.
void gfx_check_png(const char* name, const uint8_t* data, uint32_t len, gfx_arena* arena, gfx_report report,
                   void* ctx);
// Parses a font and renders a fixed text at several sizes: metrics, a
// hash of every glyph's coverage, total coverage, text widths.
void gfx_check_font(const char* name, const uint8_t* data, uint32_t len, gfx_arena* arena, gfx_report report,
                    void* ctx);

// FNV-1a 64 over data (inputs are reported with it, so equal inputs show).
uint64_t gfx_hash(const uint8_t* data, size_t len, uint64_t h);
#define GFX_HASH_INIT 0xcbf29ce484222325ull

#pragma GCC visibility pop
