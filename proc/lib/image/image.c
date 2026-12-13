#include "image.h"

// The signatures of the MIME Sniffing Standard, which Chrome uses for
// images: a JPEG needs FF D8 FF, not just the SOI marker.
uint8_t image_sniff(const uint8_t* d, uint32_t n) {
    if (n >= 8 && d[0] == 0x89 && d[1] == 'P' && d[2] == 'N' && d[3] == 'G' && d[4] == 0x0D && d[5] == 0x0A
        && d[6] == 0x1A && d[7] == 0x0A) {
        return IMAGE_PNG;
    }
    if (n >= 3 && d[0] == 0xFF && d[1] == 0xD8 && d[2] == 0xFF) {
        return IMAGE_JPEG;
    }
    if (n >= 6 && d[0] == 'G' && d[1] == 'I' && d[2] == 'F' && d[3] == '8' && (d[4] == '7' || d[4] == '9')
        && d[5] == 'a') {
        return IMAGE_GIF;
    }
    return IMAGE_NONE;
}

bool image_parse(const uint8_t* d, uint32_t n, image_info* info) {
    info->format = image_sniff(d, n);
    info->orientation = 1;
    switch (info->format) {
    case IMAGE_PNG:
        if (!png_parse(d, n, &info->u.png)) {
            return false;
        }
        info->stored_w = info->u.png.width;
        info->stored_h = info->u.png.height;
        info->orientation = info->u.png.orientation;
        break;
    case IMAGE_JPEG:
        if (!jpeg_parse(d, n, &info->u.jpeg)) {
            return false;
        }
        info->stored_w = info->u.jpeg.width;
        info->stored_h = info->u.jpeg.height;
        info->orientation = info->u.jpeg.orientation;
        break;
    case IMAGE_GIF:
        if (!gif_parse(d, n, &info->u.gif)) {
            return false;
        }
        info->stored_w = info->u.gif.width;
        info->stored_h = info->u.gif.height;
        break;
    default:
        return false;
    }
    if (info->orientation < 1 || info->orientation > 8) {
        info->orientation = 1;
    }
    bool swap = info->orientation >= 5;
    info->width = swap ? info->stored_h : info->stored_w;
    info->height = swap ? info->stored_w : info->stored_h;
    return info->width > 0 && info->height > 0;
}

static uint64_t decoder_scratch(const image_info* info) {
    switch (info->format) {
    case IMAGE_PNG:
        return png_scratch_size(&info->u.png);
    case IMAGE_JPEG:
        return jpeg_scratch_size(&info->u.jpeg);
    default:
        return gif_scratch_size(&info->u.gif);
    }
}

// The decoder's scratch, then (an oriented image) the stored pixels.
static uint64_t rotate_offset(const image_info* info) {
    return (decoder_scratch(info) + 63) & ~(uint64_t) 63;
}

uint64_t image_scratch_size(const image_info* info) {
    if (info->orientation == 1) {
        return decoder_scratch(info);
    }
    return rotate_offset(info) + (uint64_t) info->stored_w * info->stored_h * 4;
}

static bool decode_stored(const uint8_t* d, uint32_t n, const image_info* info, uint8_t* scratch, uint32_t* px) {
    switch (info->format) {
    case IMAGE_PNG:
        return png_decode_into(d, n, &info->u.png, scratch, px);
    case IMAGE_JPEG:
        return jpeg_decode_into(d, n, &info->u.jpeg, scratch, px);
    default: {
        gif_cursor cur;
        gif_rewind(&info->u.gif, &cur, px);
        return gif_next_frame(d, n, &info->u.gif, &cur, scratch, px);
    }
    }
}

bool image_decode(const uint8_t* d, uint32_t n, const image_info* info, uint8_t* scratch, uint32_t* px) {
    if (info->orientation == 1) {
        return decode_stored(d, n, info, scratch, px);
    }
    uint32_t* src = (uint32_t*) (scratch + rotate_offset(info));
    if (!decode_stored(d, n, info, scratch, src)) {
        return false;
    }
    // Pixel (x, y) of the upright image comes from (sx, sy) of the stored one.
    uint32_t w = info->stored_w, h = info->stored_h;
    uint32_t ow = info->width, oh = info->height;
    for (uint32_t y = 0; y < oh; y++) {
        for (uint32_t x = 0; x < ow; x++) {
            uint32_t sx, sy;
            switch (info->orientation) {
            case 2:
                sx = w - 1 - x;
                sy = y;
                break;
            case 3:
                sx = w - 1 - x;
                sy = h - 1 - y;
                break;
            case 4:
                sx = x;
                sy = h - 1 - y;
                break;
            case 5:
                sx = y;
                sy = x;
                break;
            case 6:
                sx = y;
                sy = h - 1 - x;
                break;
            case 7:
                sx = w - 1 - y;
                sy = h - 1 - x;
                break;
            default:  // 8
                sx = w - 1 - y;
                sy = x;
                break;
            }
            px[(uint64_t) y * ow + x] = src[(uint64_t) sy * w + sx];
        }
    }
    return true;
}
