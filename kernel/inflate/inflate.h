#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Hand-written DEFLATE (RFC 1951) decompressor - the only compression
// primitive in this kernel. Genuinely generic (no PNG knowledge at all);
// kernel/gfx/png/png_core.c is its only caller today (in the kernel
// and, compiled into its own image, in proc/apps/image_viewer), but it lives at this
// top level, alongside isr/sched/fs/gfx/net, because decompression isn't
// a graphics concern.
//
// Decompresses src (src_len bytes of raw DEFLATE-compressed data, e.g. a
// zlib stream with its 2-byte header/4-byte Adler32 trailer already
// stripped by the caller) into dst (caller-owned, dst_cap bytes) and
// writes the real decompressed length to *out_len. Returns false on any
// malformed input - truncated stream, reserved block type, a
// length/distance code the two RFC tables don't cover, a back-reference
// reaching before the start of output, or output that would overflow
// dst_cap - never guesses or silently truncates.
bool inflate(const uint8_t* src, uint32_t src_len, uint8_t* dst, uint32_t dst_cap, uint32_t* out_len);

#pragma GCC visibility pop
