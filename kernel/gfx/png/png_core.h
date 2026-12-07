#pragma once

#include <stdbool.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// The allocation-free half of the hand-written PNG decoder: chunk
// parsing, zlib unwrap (kernel/inflate), scanline defiltering and pixel
// unpacking into caller-owned buffers. Shared by two very different
// callers - the kernel (png.c wraps it with kalloc for the built-in
// cursor/icons/wallpaper) and ring3 apps (proc/apps/image_viewer compiles
// this file and inflate.c straight into its own image and hands it
// gt_mem_map'd buffers) - so it assumes neither side's allocator and
// includes nothing but inflate.h.
//
// Scope: every standard color type at every bit depth the spec allows
// for it (grayscale 1/2/4/8/16, truecolor 8/16, palette 1/2/4/8,
// gray+alpha 8/16, truecolor+alpha 8/16), PLTE, and tRNS (palette alpha
// or a gray/truecolor color key). Adam7 interlacing is a deliberate
// rejection. 16-bit samples keep their high byte. Every chunk's CRC32
// and the zlib stream's Adler32 are checked - a corrupted file fails
// cleanly instead of producing garbage pixels.

#define PNG_MAX_DIMENSION 16384

typedef struct {
    uint32_t width;
    uint32_t height;
    uint8_t bit_depth;
    uint8_t color_type;
    uint8_t channels;    // samples per pixel (1 for a palette index)
    uint32_t idat_size;  // all IDAT chunks together: the zlib stream
    uint32_t raw_size;   // inflated scanlines, one filter byte per row included
    uint32_t palette_count;
    uint32_t palette[256];  // 0xAARRGGBB, alpha from tRNS (255 without one)
    bool has_key;           // tRNS color key (gray: key[0]; truecolor: r,g,b)
    uint16_t key[3];
} png_info;

// Validates the signature, every chunk's CRC and the header; fills info.
// Returns false for a malformed or unsupported file.
bool png_parse(const uint8_t* data, uint32_t size, png_info* info);

// Bytes of scratch png_decode_into() needs (idat_size + raw_size).
uint32_t png_scratch_size(const png_info* info);

// Decodes into pixels (width*height, row-major, 0xAARRGGBB) using
// scratch (png_scratch_size() bytes). info must come from png_parse() on
// the same data.
bool png_decode_into(const uint8_t* data, uint32_t size, const png_info* info, uint8_t* scratch, uint32_t* pixels);

#pragma GCC visibility pop
