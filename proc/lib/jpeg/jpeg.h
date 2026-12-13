#pragma once

#include <stdbool.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Hand-written JPEG decoder: baseline and extended sequential (SOF0/SOF1)
// and progressive (SOF2) Huffman-coded 8-bit images with 1, 3 or 4
// components, any sampling factors from 1 to 4, restart intervals,
// grayscale, YCbCr, RGB, CMYK and YCCK (Adobe APP14), and the EXIF
// orientation tag. Arithmetic coding, 12-bit samples, lossless and
// hierarchical JPEG are rejected (no browser shows them either).
//
// The output aims at what Chrome shows (libjpeg-turbo: the islow integer
// IDCT, "fancy" triangle upsampling for 2x1/2x2/1x2 chroma, JFIF YCbCr
// conversion in 16-bit fixed point, Adobe CMYK taken as inverted), so the
// test against Chrome's own decode stays within a few levels.
//
// Like png_core it allocates nothing and keeps no global state: the caller
// sizes scratch with jpeg_scratch_size() and owns every buffer. Damaged or
// truncated entropy-coded data decodes as zeros from the point of damage
// on (what libjpeg does), so a cut-off image still shows its top part.

#define JPEG_MAX_DIMENSION 65500  // libjpeg's; callers cap the pixel count
#define JPEG_MAX_COMPONENTS 4

typedef struct {
    uint8_t id;
    uint8_t h;            // sampling factors
    uint8_t v;
    uint8_t tq;           // quantization table
    uint32_t bw;          // blocks per row, padded to whole MCUs
    uint32_t bh;          // block rows, padded to whole MCUs
    uint32_t real_bw;     // blocks the component really covers (non-interleaved scans)
    uint32_t real_bh;
    uint32_t samples_w;   // ceil(width * h / hmax): the component's own size
    uint32_t samples_h;
    uint64_t coef_offset;   // into scratch, bytes: bw * bh * 64 int16 coefficients
    uint64_t plane_offset;  // into scratch, bytes: (bw * 8) x (bh * 8) samples
} jpeg_component;

typedef struct {
    uint32_t width;
    uint32_t height;
    uint8_t components;   // 1, 3 or 4
    bool progressive;
    uint8_t color;        // JPEG_COLOR_*
    uint8_t orientation;  // EXIF 1..8 (1 = as stored)
    uint8_t hmax;
    uint8_t vmax;
    uint32_t mcus_x;
    uint32_t mcus_y;
    jpeg_component comp[JPEG_MAX_COMPONENTS];
    uint64_t scratch_size;
} jpeg_info;

#define JPEG_COLOR_GRAY 0
#define JPEG_COLOR_YCBCR 1
#define JPEG_COLOR_RGB 2
#define JPEG_COLOR_CMYK 3
#define JPEG_COLOR_YCCK 4

// Reads the markers up to the first scan: frame header, Adobe and JFIF
// markers, EXIF orientation. False for anything malformed or unsupported.
bool jpeg_parse(const uint8_t* data, uint32_t size, jpeg_info* info);

// Bytes of scratch jpeg_decode_into() needs (also info->scratch_size).
uint64_t jpeg_scratch_size(const jpeg_info* info);

// Decodes into pixels (width*height as stored - orientation is the
// caller's to apply - row-major 0xFFRRGGBB) using scratch. info must come
// from jpeg_parse() on the same data. False only for a malformed table or
// scan header; damaged entropy-coded data still produces an image.
bool jpeg_decode_into(const uint8_t* data, uint32_t size, const jpeg_info* info, uint8_t* scratch, uint32_t* pixels);

#pragma GCC visibility pop
