#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "../gif/gif.h"
#include "../jpeg/jpeg.h"
#include "../png/png_core.h"

#pragma GCC visibility push(hidden)

// One front end for the image decoders in proc/lib: recognizes PNG, JPEG
// and GIF by their signature (never by a name or a Content-Type, as
// browsers sniff images) and decodes the first frame upright - the EXIF /
// eXIf orientation applied, as Chrome does (image-orientation: from-image).
//
// Like the decoders it allocates nothing: image_parse() fills in the
// sizes, the caller provides image_scratch_size() bytes of scratch and
// width * height pixels. The caller also decides how big an image it
// accepts (image_pixels()); the decoders' own limits are 64K x 64K.

enum { IMAGE_NONE, IMAGE_PNG, IMAGE_JPEG, IMAGE_GIF };

typedef struct {
    uint8_t format;       // IMAGE_*
    uint8_t orientation;  // 1..8 (1: stored upright)
    uint32_t width;       // as shown: orientation applied
    uint32_t height;
    uint32_t stored_w;    // as stored in the file
    uint32_t stored_h;
    union {
        png_info png;
        jpeg_info jpeg;
        gif_info gif;
    } u;
} image_info;

// The format by signature alone (IMAGE_NONE: none of the three).
uint8_t image_sniff(const uint8_t* data, uint32_t size);
// Parses the headers. False for an unknown format or a malformed header.
bool image_parse(const uint8_t* data, uint32_t size, image_info* info);
static inline uint64_t image_pixels(const image_info* info) {
    return (uint64_t) info->width * info->height;
}
uint64_t image_scratch_size(const image_info* info);
// Decodes the first frame into pixels (width * height, 0xAARRGGBB, not
// premultiplied). False for damaged data; pixels is then undefined.
bool image_decode(const uint8_t* data, uint32_t size, const image_info* info, uint8_t* scratch, uint32_t* pixels);

#pragma GCC visibility pop
