// PNG chunk parsing, zlib unwrap, scanline defiltering, pixel unpack -
// see png.h for scope. CRC32 table/polynomial and the zlib Adler32
// algorithm are both standard, well-known constants/algorithms, hand
// implemented here (not ported code).

#include "png.h"
#include "../../inflate/inflate.h"
#include "../../mm/heap/heap.h"

#define PNG_SIG_LEN 8
static const uint8_t PNG_SIGNATURE[PNG_SIG_LEN] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};

static bool chunk_type_is(const uint8_t* type, char a, char b, char c, char d) {
    return type[0] == (uint8_t) a && type[1] == (uint8_t) b && type[2] == (uint8_t) c && type[3] == (uint8_t) d;
}

static uint32_t read_u32be(const uint8_t* p) {
    return ((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16) | ((uint32_t) p[2] << 8) | (uint32_t) p[3];
}

// --- CRC32 (standard reflected CRC-32/PNG, polynomial 0xEDB88320) ---

static uint32_t g_crc_table[256];
static bool g_crc_table_ready;

static void crc32_init(void) {
    if (g_crc_table_ready) {
        return;
    }
    for (uint32_t n = 0; n < 256; n = n + 1) {
        uint32_t c = n;
        for (int k = 0; k < 8; k = k + 1) {
            if (c & 1u) {
                c = 0xEDB88320u ^ (c >> 1);
            } else {
                c = c >> 1;
            }
        }
        g_crc_table[n] = c;
    }
    g_crc_table_ready = true;
}

static uint32_t crc32_of(const uint8_t* data, uint32_t len) {
    crc32_init();
    uint32_t c = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < len; i = i + 1) {
        c = g_crc_table[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
    }
    return c ^ 0xFFFFFFFFu;
}

// --- Adler32 (zlib stream checksum) ---

static uint32_t adler32_of(const uint8_t* data, uint32_t len) {
    uint32_t a = 1;
    uint32_t b = 0;
    for (uint32_t i = 0; i < len; i = i + 1) {
        a = (a + data[i]) % 65521u;
        b = (b + a) % 65521u;
    }
    return (b << 16) | a;
}

// --- PNG scanline defilter (spec 9.2-9.3) ---

static uint8_t paeth_predictor(uint8_t a, uint8_t b, uint8_t c) {
    int p = (int) a + (int) b - (int) c;
    int pa = p - (int) a;
    if (pa < 0) pa = -pa;
    int pb = p - (int) b;
    if (pb < 0) pb = -pb;
    int pc = p - (int) c;
    if (pc < 0) pc = -pc;
    if (pa <= pb && pa <= pc) return a;
    if (pb <= pc) return b;
    return c;
}

static bool defilter(uint8_t* raw, uint32_t width, uint32_t height, uint32_t bpp) {
    uint32_t stride = bpp * width;
    for (uint32_t y = 0; y < height; y = y + 1) {
        uint8_t* row = &raw[y * (1 + stride)];
        uint8_t filter_type = row[0];
        uint8_t* prow = &row[1];
        uint8_t* up_row = (y == 0) ? (uint8_t*) 0 : &raw[(y - 1) * (1 + stride) + 1];
        for (uint32_t x = 0; x < stride; x = x + 1) {
            uint8_t a = (x >= bpp) ? prow[x - bpp] : 0;
            uint8_t b = up_row ? up_row[x] : 0;
            uint8_t c = (up_row && x >= bpp) ? up_row[x - bpp] : 0;
            uint8_t raw_val = prow[x];
            uint8_t recon;
            if (filter_type == 0) {
                recon = raw_val;
            } else if (filter_type == 1) {
                recon = (uint8_t) (raw_val + a);
            } else if (filter_type == 2) {
                recon = (uint8_t) (raw_val + b);
            } else if (filter_type == 3) {
                recon = (uint8_t) (raw_val + (((uint32_t) a + (uint32_t) b) / 2));
            } else if (filter_type == 4) {
                recon = (uint8_t) (raw_val + paeth_predictor(a, b, c));
            } else {
                return false;
            }
            prow[x] = recon;
        }
    }
    return true;
}

// argb: keep the alpha channel (0xAARRGGBB, an RGB image fully opaque)
// instead of image.h's binary IMAGE_TRANSPARENT convention.
static bool decode(const uint8_t* data, uint32_t size, image* out, bool argb) {
    if (size < PNG_SIG_LEN) {
        return false;
    }
    for (uint32_t i = 0; i < PNG_SIG_LEN; i = i + 1) {
        if (data[i] != PNG_SIGNATURE[i]) {
            return false;
        }
    }

    uint32_t width = 0;
    uint32_t height = 0;
    uint8_t color_type = 0;
    bool have_ihdr = false;
    uint32_t idat_total = 0;

    // Pass 1: validate every chunk's CRC, parse IHDR, sum IDAT length.
    uint32_t pos = PNG_SIG_LEN;
    while (pos + 8 <= size) {
        uint32_t clen = read_u32be(&data[pos]);
        const uint8_t* ctype = &data[pos + 4];
        const uint8_t* cdata = &data[pos + 8];
        if (pos + 8 + (uint64_t) clen + 4 > size) {
            return false;
        }
        uint32_t stored_crc = read_u32be(&data[pos + 8 + clen]);
        if (crc32_of(ctype, 4 + clen) != stored_crc) {
            return false;
        }

        if (chunk_type_is(ctype, 'I', 'H', 'D', 'R')) {
            if (clen != 13) {
                return false;
            }
            width = read_u32be(&cdata[0]);
            height = read_u32be(&cdata[4]);
            uint8_t bit_depth = cdata[8];
            color_type = cdata[9];
            uint8_t compression = cdata[10];
            uint8_t filter_method = cdata[11];
            uint8_t interlace = cdata[12];
            if (bit_depth != 8) return false;
            if (color_type != 2 && color_type != 6) return false;
            if (compression != 0 || filter_method != 0 || interlace != 0) return false;
            if (width == 0 || height == 0) return false;
            have_ihdr = true;
        } else if (chunk_type_is(ctype, 'I', 'D', 'A', 'T')) {
            idat_total = idat_total + clen;
        } else if (chunk_type_is(ctype, 'I', 'E', 'N', 'D')) {
            break;
        }
        pos = pos + 8 + clen + 4;
    }

    if (!have_ihdr || idat_total < 6) {
        return false;
    }
    uint32_t bpp = (color_type == 6) ? 4u : 3u;

    // Pass 2: concatenate all IDAT chunk bytes (PNG allows the
    // compressed stream to be split across several IDAT chunks).
    uint8_t* idat = (uint8_t*) kalloc(idat_total);
    if (!idat) {
        return false;
    }
    uint32_t idat_pos = 0;
    pos = PNG_SIG_LEN;
    while (pos + 8 <= size) {
        uint32_t clen = read_u32be(&data[pos]);
        const uint8_t* ctype = &data[pos + 4];
        const uint8_t* cdata = &data[pos + 8];
        if (chunk_type_is(ctype, 'I', 'D', 'A', 'T')) {
            for (uint32_t i = 0; i < clen; i = i + 1) {
                idat[idat_pos + i] = cdata[i];
            }
            idat_pos = idat_pos + clen;
        } else if (chunk_type_is(ctype, 'I', 'E', 'N', 'D')) {
            break;
        }
        pos = pos + 8 + clen + 4;
    }

    // zlib header (RFC1950): CMF/FLG. CM must be 8 (deflate); FDICT must
    // be unset (a preset-dictionary stream never comes out of a plain
    // PNG encoder).
    uint8_t cmf = idat[0];
    uint8_t flg = idat[1];
    if ((cmf & 0x0Fu) != 8 || (flg & 0x20u) != 0) {
        kfree(idat);
        return false;
    }

    uint32_t raw_size = height * (1 + bpp * width);
    uint8_t* raw = (uint8_t*) kalloc(raw_size);
    if (!raw) {
        kfree(idat);
        return false;
    }

    uint32_t inflated_len = 0;
    bool ok = inflate(&idat[2], idat_total - 2 - 4, raw, raw_size, &inflated_len);
    if (!ok || inflated_len != raw_size) {
        kfree(raw);
        kfree(idat);
        return false;
    }

    uint32_t stored_adler = read_u32be(&idat[idat_total - 4]);
    uint32_t computed_adler = adler32_of(raw, raw_size);
    kfree(idat);
    if (stored_adler != computed_adler) {
        kfree(raw);
        return false;
    }

    if (!defilter(raw, width, height, bpp)) {
        kfree(raw);
        return false;
    }

    uint32_t* pixels = (uint32_t*) kalloc(width * height * 4);
    if (!pixels) {
        kfree(raw);
        return false;
    }
    uint32_t stride = bpp * width;
    for (uint32_t y = 0; y < height; y = y + 1) {
        const uint8_t* prow = &raw[y * (1 + stride) + 1];
        for (uint32_t x = 0; x < width; x = x + 1) {
            uint8_t r = prow[x * bpp + 0];
            uint8_t g = prow[x * bpp + 1];
            uint8_t bch = prow[x * bpp + 2];
            uint32_t color;
            uint32_t alpha = bpp == 4 ? prow[x * bpp + 3] : 255;
            if (argb) {
                color = (alpha << 24) | ((uint32_t) r << 16) | ((uint32_t) g << 8) | (uint32_t) bch;
            } else if (alpha == 0) {
                color = IMAGE_TRANSPARENT;
            } else {
                color = ((uint32_t) r << 16) | ((uint32_t) g << 8) | (uint32_t) bch;
            }
            pixels[y * width + x] = color;
        }
    }
    kfree(raw);

    out->width = width;
    out->height = height;
    out->pixels = pixels;
    return true;
}

bool png_decode(const uint8_t* data, uint32_t size, image* out) {
    return decode(data, size, out, false);
}

bool png_decode_argb(const uint8_t* data, uint32_t size, image* out) {
    return decode(data, size, out, true);
}
