// The kernel's PNG entry points: png_core.c does the decoding into
// buffers this file kalloc's - see png.h for the pixel conventions.

#include "png.h"
#include "../../../proc/lib/png/png_core.h"
#include "../../mm/heap/heap.h"

// argb: keep the alpha channel (0xAARRGGBB, an opaque image all 0xFF)
// instead of image.h's binary IMAGE_TRANSPARENT convention.
static bool decode(const uint8_t* data, uint32_t size, image* out, bool argb) {
    png_info* info = (png_info*) kalloc(sizeof(png_info));  // ~1KB palette: off the kernel stack
    if (!info) {
        return false;
    }
    if (!png_parse(data, size, info)) {
        kfree(info);
        return false;
    }
    uint8_t* scratch = (uint8_t*) kalloc(png_scratch_size(info));
    uint32_t* pixels = (uint32_t*) kalloc((uint64_t) info->width * info->height * 4);
    bool ok = scratch && pixels && png_decode_into(data, size, info, scratch, pixels);
    if (scratch) {
        kfree(scratch);
    }
    if (!ok) {
        if (pixels) {
            kfree(pixels);
        }
        kfree(info);
        return false;
    }
    uint32_t count = info->width * info->height;
    if (!argb) {
        for (uint32_t i = 0; i < count; i = i + 1) {
            uint32_t p = pixels[i];
            pixels[i] = (p >> 24) == 0 ? IMAGE_TRANSPARENT : (p & 0x00FFFFFFu);
        }
    }
    out->width = info->width;
    out->height = info->height;
    out->pixels = pixels;
    kfree(info);
    return true;
}

bool png_decode(const uint8_t* data, uint32_t size, image* out) {
    return decode(data, size, out, false);
}

bool png_decode_argb(const uint8_t* data, uint32_t size, image* out) {
    return decode(data, size, out, true);
}
