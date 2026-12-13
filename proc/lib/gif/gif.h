#pragma once

#include <stdbool.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Hand-written GIF decoder (GIF87a/GIF89a): LZW, interlacing, global and
// local palettes, Graphic Control Extension transparency and disposal, and
// animation frame by frame onto a caller-owned canvas.
//
// It reproduces what Chrome shows (its decoder is Wuffs), checked pixel
// for pixel by tools/image_test: the image is the logical screen grown to
// hold the first frame; everything starts transparent; a frame without a
// palette, and an index past the palette, give opaque black; extra pixel
// data is ignored, a frame with too little fails; LZW minimum code sizes
// 1-8, a code past the table fails, a full table keeps going at 12 bits.
// Disposal 2 clears the frame's rectangle to transparent (never to the
// background color), 3 (and 4, as in Netscape) restores what was under
// it, 5-7 do nothing.
//
// Like png_core it allocates nothing and keeps no global state: the caller
// sizes scratch with gif_scratch_size() and owns the canvas.

#define GIF_MAX_DIMENSION 65535

typedef struct {
    uint32_t width;        // the image: logical screen, grown to hold frame 0
    uint32_t height;
    uint32_t loop_count;   // NETSCAPE2.0: 0 = forever; 1 if absent (play once)
    bool has_loop;
    uint32_t frames_pos;   // first block after the header and global palette
    uint32_t global_count; // global palette entries, 0 if none
    uint32_t global[256];  // 0xFFRRGGBB
} gif_info;

// Where the next frame starts and what the last one left to undo.
typedef struct {
    uint32_t pos;
    uint32_t index;        // frames decoded so far
    uint32_t delay_cs;     // the last frame's delay, 1/100 s
    uint8_t disposal;      // the last frame's, applied before the next one
    uint32_t x, y, w, h;   // the last frame's rectangle, clipped to the image
    bool done;
} gif_cursor;

// Reads the header, logical screen, global palette and the blocks up to the
// first image descriptor (whose rectangle may grow the image). False for
// anything malformed before that.
bool gif_parse(const uint8_t* data, uint32_t size, gif_info* info);

// Scratch for gif_next_frame(): LZW tables plus a copy of the canvas for
// disposal 3.
uint64_t gif_scratch_size(const gif_info* info);

// Starts at the first frame; canvas (width*height 0xAARRGGBB) is cleared.
void gif_rewind(const gif_info* info, gif_cursor* cur, uint32_t* canvas);

// Disposes of the previous frame and draws the next one onto canvas.
// False at the end of the file or for a frame that cannot be decoded (the
// canvas then holds the previous frame's result).
bool gif_next_frame(const uint8_t* data, uint32_t size, const gif_info* info, gif_cursor* cur, uint8_t* scratch,
                    uint32_t* canvas);

#pragma GCC visibility pop
