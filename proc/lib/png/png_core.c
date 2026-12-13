// PNG chunk parsing, zlib unwrap, scanline defiltering, pixel unpack -
// see png_core.h for scope. The CRC32 table/polynomial and the zlib
// Adler32 algorithm are both standard, well-known constants/algorithms,
// hand implemented here (not ported code).

#include "png_core.h"
#include "../inflate/inflate.h"

#define PNG_SIG_LEN 8
static const uint8_t PNG_SIGNATURE[PNG_SIG_LEN] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};

static bool chunk_type_is(const uint8_t* type, char a, char b, char c, char d) {
    return type[0] == (uint8_t) a && type[1] == (uint8_t) b && type[2] == (uint8_t) c && type[3] == (uint8_t) d;
}

static uint32_t read_u32be(const uint8_t* p) {
    return ((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16) | ((uint32_t) p[2] << 8) | (uint32_t) p[3];
}

static uint16_t read_u16be(const uint8_t* p) {
    return (uint16_t) (((uint32_t) p[0] << 8) | (uint32_t) p[1]);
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

// The modulo is deferred: 5552 is the longest run for which b cannot
// overflow 32 bits before it's reduced (the standard zlib bound).
static uint32_t adler32_of(const uint8_t* data, uint32_t len) {
    uint32_t a = 1;
    uint32_t b = 0;
    uint32_t i = 0;
    while (i < len) {
        uint32_t run = len - i < 5552 ? len - i : 5552;
        for (uint32_t k = 0; k < run; k = k + 1) {
            a = a + data[i + k];
            b = b + a;
        }
        i = i + run;
        a = a % 65521u;
        b = b % 65521u;
    }
    return (b << 16) | a;
}

// --- header rules (spec 11.2.2) ---

static uint8_t channels_of(uint8_t color_type) {
    if (color_type == 2) return 3;
    if (color_type == 4) return 2;
    if (color_type == 6) return 4;
    return 1;  // 0 grayscale, 3 palette index
}

static bool depth_allowed(uint8_t color_type, uint8_t depth) {
    bool sub_byte = depth == 1 || depth == 2 || depth == 4;
    if (color_type == 0) return sub_byte || depth == 8 || depth == 16;
    if (color_type == 3) return sub_byte || depth == 8;
    if (color_type == 2 || color_type == 4 || color_type == 6) return depth == 8 || depth == 16;
    return false;
}

static uint32_t stride_for(const png_info* info, uint32_t width) {
    return (uint32_t) (((uint64_t) width * info->channels * info->bit_depth + 7) / 8);
}

static uint32_t row_stride(const png_info* info) { return stride_for(info, info->width); }

// Adam7 (spec 8.2): pass origin and spacing.
static const uint8_t ADAM7[7][4] = {{0, 0, 8, 8}, {4, 0, 8, 8}, {0, 4, 4, 8}, {2, 0, 4, 4},
                                    {0, 2, 2, 4}, {1, 0, 2, 2}, {0, 1, 1, 2}};

static uint32_t pass_size(uint32_t full, uint32_t origin, uint32_t step) {
    return full > origin ? (full - origin + step - 1) / step : 0;
}

// Bytes of filtered scanlines: one filter byte per row, per pass.
static uint64_t raw_bytes(const png_info* info) {
    if (!info->interlaced) return (uint64_t) info->height * (1 + (uint64_t) row_stride(info));
    uint64_t total = 0;
    for (uint32_t p = 0; p < 7; p++) {
        uint32_t w = pass_size(info->width, ADAM7[p][0], ADAM7[p][2]);
        uint32_t h = pass_size(info->height, ADAM7[p][1], ADAM7[p][3]);
        if (w && h) total += (uint64_t) h * (1 + (uint64_t) stride_for(info, w));
    }
    return total;
}

// The orientation tag of an eXIf chunk (a TIFF header and IFD0).
static uint8_t exif_orientation(const uint8_t* t, uint32_t n) {
    if (n < 8) return 1;
    bool le;
    if (t[0] == 'I' && t[1] == 'I') le = true;
    else if (t[0] == 'M' && t[1] == 'M') le = false;
    else return 1;
#define RD16(q) (le ? (uint32_t) (q)[0] | ((uint32_t) (q)[1] << 8) : ((uint32_t) (q)[0] << 8) | (q)[1])
#define RD32(q) (le ? RD16(q) | (RD16((q) + 2) << 16) : (RD16(q) << 16) | RD16((q) + 2))
    if (RD16(t + 2) != 42) return 1;
    uint32_t ifd = RD32(t + 4);
    if (ifd > n || n - ifd < 2) return 1;
    uint32_t entries = RD16(t + ifd);
    for (uint32_t i = 0; i < entries; i++) {
        uint32_t off = ifd + 2 + i * 12;
        if (off > n || n - off < 12) break;
        const uint8_t* e = t + off;
        if (RD16(e) == 0x0112 && RD16(e + 2) == 3 && RD32(e + 4) == 1) {
            uint32_t v = RD16(e + 8);
            return v >= 1 && v <= 8 ? (uint8_t) v : 1;
        }
    }
    return 1;
#undef RD16
#undef RD32
}

// Bytes per complete pixel for the filters' "a"/"c" neighbors - at least
// one, even when several pixels share a byte (spec 9.2).
static uint32_t filter_bpp(const png_info* info) {
    uint32_t bits = (uint32_t) info->channels * info->bit_depth;
    return bits < 8 ? 1u : bits / 8;
}

bool png_parse(const uint8_t* data, uint32_t size, png_info* info) {
    if (size < PNG_SIG_LEN) {
        return false;
    }
    for (uint32_t i = 0; i < PNG_SIG_LEN; i = i + 1) {
        if (data[i] != PNG_SIGNATURE[i]) {
            return false;
        }
    }
    info->width = 0;
    info->height = 0;
    info->idat_size = 0;
    info->palette_count = 0;
    info->has_key = false;
    info->interlaced = false;
    info->orientation = 1;
    bool have_ihdr = false;
    bool have_idat = false;
    bool idat_ended = false;
    uint64_t idat_total = 0;

    uint32_t pos = PNG_SIG_LEN;
    while ((uint64_t) pos + 12 <= size) {
        uint32_t clen = read_u32be(&data[pos]);
        const uint8_t* ctype = &data[pos + 4];
        const uint8_t* cdata = &data[pos + 8];
        if ((uint64_t) pos + 12 + clen > size) {
            return false;
        }
        // A bad CRC fails the image in a critical chunk; an ancillary one
        // (lowercase first letter) is dropped, as libpng does by default.
        bool crc_ok = crc32_of(ctype, 4 + clen) == read_u32be(&data[pos + 8 + clen]);
        if (!crc_ok && (ctype[0] & 0x20) == 0) {
            return false;
        }
        if (!have_ihdr && !chunk_type_is(ctype, 'I', 'H', 'D', 'R')) {
            return false;  // IHDR must come first
        }
        if (!crc_ok) {
            if (have_idat) idat_ended = true;
            pos = pos + 12 + clen;
            continue;
        }

        if (chunk_type_is(ctype, 'I', 'H', 'D', 'R')) {
            if (have_ihdr || clen != 13) {
                return false;
            }
            info->width = read_u32be(&cdata[0]);
            info->height = read_u32be(&cdata[4]);
            info->bit_depth = cdata[8];
            info->color_type = cdata[9];
            if (!depth_allowed(info->color_type, info->bit_depth)) return false;
            if (cdata[10] != 0 || cdata[11] != 0) return false;  // compression, filter method
            if (cdata[12] > 1) return false;                     // interlace method
            info->interlaced = cdata[12] == 1;
            if (info->width == 0 || info->height == 0) return false;
            if (info->width > PNG_MAX_DIMENSION || info->height > PNG_MAX_DIMENSION) return false;
            info->channels = channels_of(info->color_type);
            have_ihdr = true;
        } else if (chunk_type_is(ctype, 'P', 'L', 'T', 'E')) {
            if (clen == 0 || clen % 3 != 0 || clen > 768 || have_idat) {
                return false;
            }
            info->palette_count = clen / 3;
            for (uint32_t i = 0; i < info->palette_count; i = i + 1) {
                info->palette[i] = 0xFF000000u | ((uint32_t) cdata[i * 3] << 16) | ((uint32_t) cdata[i * 3 + 1] << 8)
                    | (uint32_t) cdata[i * 3 + 2];
            }
        } else if (chunk_type_is(ctype, 't', 'R', 'N', 'S')) {
            if (info->color_type == 3) {
                if (clen > info->palette_count) {
                    return false;
                }
                for (uint32_t i = 0; i < clen; i = i + 1) {
                    info->palette[i] = (info->palette[i] & 0x00FFFFFFu) | ((uint32_t) cdata[i] << 24);
                }
            } else if (info->color_type == 0 && clen == 2) {
                info->has_key = true;
                info->key[0] = read_u16be(cdata);
            } else if (info->color_type == 2 && clen == 6) {
                info->has_key = true;
                info->key[0] = read_u16be(cdata);
                info->key[1] = read_u16be(cdata + 2);
                info->key[2] = read_u16be(cdata + 4);
            } else {
                return false;  // tRNS is not allowed with an alpha channel
            }
        } else if (chunk_type_is(ctype, 'I', 'D', 'A', 'T')) {
            if (idat_ended) return false;  // IDAT chunks must be consecutive
            have_idat = true;
            idat_total = idat_total + clen;
        } else if (chunk_type_is(ctype, 'I', 'E', 'N', 'D')) {
            break;
        } else if (chunk_type_is(ctype, 'e', 'X', 'I', 'f')) {
            info->orientation = exif_orientation(cdata, clen);
        }
        if (have_idat && !chunk_type_is(ctype, 'I', 'D', 'A', 'T')) idat_ended = true;
        pos = pos + 12 + clen;
    }

    if (!have_ihdr || idat_total < 6) {
        return false;
    }
    if (info->color_type == 3 && info->palette_count == 0) {
        return false;
    }
    uint64_t raw = raw_bytes(info);
    if (idat_total + raw > 0xFFFFFFFFu) {
        return false;
    }
    info->idat_size = (uint32_t) idat_total;
    info->raw_size = (uint32_t) raw;
    return true;
}

uint32_t png_scratch_size(const png_info* info) {
    return info->idat_size + info->raw_size;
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

// One loop per filter type: this runs over every byte of the image.
static bool defilter(uint8_t* raw, uint32_t stride, uint32_t height, uint32_t bpp) {
    for (uint32_t y = 0; y < height; y = y + 1) {
        uint8_t* row = &raw[(uint64_t) y * (1 + stride)];
        uint8_t filter_type = row[0];
        uint8_t* prow = &row[1];
        // The row above; the first row's is all zeros (spec 9.2), which
        // makes Up a no-op and Average/Paeth reduce to their left-only forms.
        const uint8_t* up = y == 0 ? (const uint8_t*) 0 : prow - (1 + stride);
        if (filter_type == 0) {
            continue;
        } else if (filter_type == 1) {
            for (uint32_t x = bpp; x < stride; x = x + 1) {
                prow[x] = (uint8_t) (prow[x] + prow[x - bpp]);
            }
        } else if (filter_type == 2) {
            if (up) {
                for (uint32_t x = 0; x < stride; x = x + 1) {
                    prow[x] = (uint8_t) (prow[x] + up[x]);
                }
            }
        } else if (filter_type == 3) {
            for (uint32_t x = 0; x < stride; x = x + 1) {
                uint32_t a = x >= bpp ? prow[x - bpp] : 0;
                uint32_t b = up ? up[x] : 0;
                prow[x] = (uint8_t) (prow[x] + ((a + b) >> 1));
            }
        } else if (filter_type == 4) {
            for (uint32_t x = 0; x < stride; x = x + 1) {
                uint8_t a = x >= bpp ? prow[x - bpp] : 0;
                uint8_t b = up ? up[x] : 0;
                uint8_t c = (up && x >= bpp) ? up[x - bpp] : 0;
                prow[x] = (uint8_t) (prow[x] + paeth_predictor(a, b, c));
            }
        } else {
            return false;
        }
    }
    return true;
}

// --- pixel unpack ---

// Sample `index` (pixel * channels + channel) of a defiltered row, at the
// image's own bit depth.
static uint32_t sample_at(const uint8_t* prow, uint32_t index, uint8_t depth) {
    if (depth == 8) {
        return prow[index];
    }
    if (depth == 16) {
        return ((uint32_t) prow[index * 2] << 8) | (uint32_t) prow[index * 2 + 1];
    }
    uint32_t bit = index * depth;
    uint32_t shift = 8 - depth - (bit & 7);
    return ((uint32_t) prow[bit >> 3] >> shift) & ((1u << depth) - 1);
}

// Any depth's sample scaled to 0..255 (16-bit keeps its high byte).
static uint32_t to_8bit(uint32_t value, uint8_t depth) {
    if (depth == 8) return value;
    if (depth == 16) return value >> 8;
    return value * 255u / ((1u << depth) - 1);
}

// count pixels of one defiltered row, to out[0], out[step], ...
static void unpack_row(const png_info* info, const uint8_t* prow, uint32_t count, uint32_t* out, uint32_t step) {
    uint8_t depth = info->bit_depth;
    uint8_t type = info->color_type;
    // Fast path for by far the most common files: 8-bit RGB / RGBA
    // without a color key.
    if (depth == 8 && (type == 2 || type == 6) && !info->has_key) {
        uint32_t ch = info->channels;
        for (uint32_t x = 0; x < count; x = x + 1) {
            uint32_t a = ch == 4 ? prow[3] : 255u;
            out[(uint64_t) x * step] = (a << 24) | ((uint32_t) prow[0] << 16) | ((uint32_t) prow[1] << 8) | prow[2];
            prow = prow + ch;
        }
        return;
    }
    for (uint32_t x = 0; x < count; x = x + 1) {
        uint32_t base = x * info->channels;
        uint32_t r;
        uint32_t g;
        uint32_t b;
        uint32_t a = 255;
        uint32_t* o = &out[(uint64_t) x * step];
        if (type == 3) {
            // An index past the palette gets the last entry, tRNS alpha
            // included (Chrome: Skia pads its color table with it).
            uint32_t index = sample_at(prow, x, depth);
            *o = info->palette[index < info->palette_count ? index : info->palette_count - 1];
            continue;
        }
        if (type == 0 || type == 4) {
            uint32_t gray = sample_at(prow, base, depth);
            if (info->has_key && gray == info->key[0]) {
                a = 0;
            }
            r = g = b = to_8bit(gray, depth);
            if (type == 4) {
                a = to_8bit(sample_at(prow, base + 1, depth), depth);
            }
        } else {
            uint32_t sr = sample_at(prow, base, depth);
            uint32_t sg = sample_at(prow, base + 1, depth);
            uint32_t sb = sample_at(prow, base + 2, depth);
            if (info->has_key && sr == info->key[0] && sg == info->key[1] && sb == info->key[2]) {
                a = 0;
            }
            r = to_8bit(sr, depth);
            g = to_8bit(sg, depth);
            b = to_8bit(sb, depth);
            if (type == 6) {
                a = to_8bit(sample_at(prow, base + 3, depth), depth);
            }
        }
        *o = (a << 24) | (r << 16) | (g << 8) | b;
    }
}

bool png_decode_into(const uint8_t* data, uint32_t size, const png_info* info, uint8_t* scratch, uint32_t* pixels) {
    // Concatenate all IDAT chunk bytes (PNG allows the compressed stream
    // to be split across several IDAT chunks).
    uint8_t* idat = scratch;
    uint32_t idat_pos = 0;
    uint32_t pos = PNG_SIG_LEN;
    while ((uint64_t) pos + 12 <= size) {
        uint32_t clen = read_u32be(&data[pos]);
        const uint8_t* ctype = &data[pos + 4];
        const uint8_t* cdata = &data[pos + 8];
        if ((uint64_t) pos + 12 + clen > size) {
            return false;
        }
        if (chunk_type_is(ctype, 'I', 'D', 'A', 'T')) {
            if (idat_pos + (uint64_t) clen > info->idat_size) {
                return false;  // not the file png_parse() measured
            }
            for (uint32_t i = 0; i < clen; i = i + 1) {
                idat[idat_pos + i] = cdata[i];
            }
            idat_pos = idat_pos + clen;
        } else if (chunk_type_is(ctype, 'I', 'E', 'N', 'D')) {
            break;
        }
        pos = pos + 12 + clen;
    }
    if (idat_pos != info->idat_size || idat_pos < 6) {
        return false;
    }

    // zlib header (RFC1950): CMF/FLG. CM must be 8 (deflate), the pair a
    // multiple of 31, and FDICT unset (a preset-dictionary stream never
    // comes out of a plain PNG encoder).
    uint8_t cmf = idat[0];
    uint8_t flg = idat[1];
    if ((cmf & 0x0Fu) != 8 || (flg & 0x20u) != 0 || (((uint32_t) cmf << 8) | flg) % 31 != 0) {
        return false;
    }

    uint8_t* raw = scratch + info->idat_size;
    uint32_t inflated_len = 0;
    if (!inflate(&idat[2], info->idat_size - 2 - 4, raw, info->raw_size, &inflated_len)
        || inflated_len != info->raw_size) {
        return false;
    }
    if (read_u32be(&idat[info->idat_size - 4]) != adler32_of(raw, info->raw_size)) {
        return false;
    }

    if (!info->interlaced) {
        uint32_t stride = row_stride(info);
        if (!defilter(raw, stride, info->height, filter_bpp(info))) return false;
        for (uint32_t y = 0; y < info->height; y = y + 1)
            unpack_row(info, &raw[(uint64_t) y * (1 + stride) + 1], info->width, &pixels[(uint64_t) y * info->width], 1);
        return true;
    }
    // Adam7: seven reduced images, each filtered on its own.
    uint8_t* at = raw;
    for (uint32_t p = 0; p < 7; p++) {
        uint32_t w = pass_size(info->width, ADAM7[p][0], ADAM7[p][2]);
        uint32_t h = pass_size(info->height, ADAM7[p][1], ADAM7[p][3]);
        if (!w || !h) continue;
        uint32_t stride = stride_for(info, w);
        if (!defilter(at, stride, h, filter_bpp(info))) return false;
        for (uint32_t r = 0; r < h; r++) {
            uint64_t y = ADAM7[p][1] + (uint64_t) r * ADAM7[p][3];
            unpack_row(info, &at[(uint64_t) r * (1 + stride) + 1], w, &pixels[y * info->width + ADAM7[p][0]], ADAM7[p][2]);
        }
        at += (uint64_t) h * (1 + stride);
    }
    return true;
}
