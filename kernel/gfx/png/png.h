#pragma once

#include "../image/image.h"

#pragma GCC visibility push(hidden)

// Hand-written PNG decoder for the kernel's own built-in images. The
// decoding itself (formats supported, CRC/Adler32 validation) lives in
// png_core.c, shared with ring3 apps; this layer only allocates.
//
// On success, out->pixels is a freshly kalloc'd width*height array,
// never freed (same permanent-global lifetime as any image this decodes
// into, e.g. gfx/cursor_image.c's g_cursor_image) - in the same
// 0x00RRGGBB / IMAGE_TRANSPARENT convention as every other image in this
// codebase (gfx/image.h). RGBA source pixels with alpha==0 become
// IMAGE_TRANSPARENT, any other alpha becomes fully opaque - binary
// transparency only, matching this codebase's existing all-or-nothing
// compositing (no partial alpha blending exists anywhere else either).
bool png_decode(const uint8_t* data, uint32_t size, image* out);
// Same, but pixels are 0xAARRGGBB with the PNG's real alpha (255 for an
// RGB image) - for anti-aliased assets like the icons.
bool png_decode_argb(const uint8_t* data, uint32_t size, image* out);

#pragma GCC visibility pop
