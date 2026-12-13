#include "jpeg.h"

// Written against ITU-T T.81 and the behavior of libjpeg-turbo (what
// Chrome uses), so the same file gives the same pixels: the islow IDCT and
// its range-limit table, the fancy upsamplers, the 16-bit color conversion
// tables, zero-filling after a damaged or truncated segment, restart marker
// resynchronization, the default Huffman tables for files without DHT
// (Motion-JPEG frames), quantization tables latched at a component's first
// scan.

#define MARKER_SOF0 0xC0
#define MARKER_SOF1 0xC1
#define MARKER_SOF2 0xC2
#define MARKER_DHT 0xC4
#define MARKER_DAC 0xCC
#define MARKER_RST0 0xD0
#define MARKER_RST7 0xD7
#define MARKER_SOI 0xD8
#define MARKER_EOI 0xD9
#define MARKER_SOS 0xDA
#define MARKER_DQT 0xDB
#define MARKER_DNL 0xDC
#define MARKER_DRI 0xDD
#define MARKER_APP0 0xE0
#define MARKER_APP1 0xE1
#define MARKER_APP14 0xEE
#define MARKER_COM 0xFE
#define MARKER_TEM 0x01

#define MAX_SCANS 1000   // a hostile file could repeat tiny scans forever
#define MAX_BLOCKS_IN_MCU 10

// Zigzag position -> natural (row-major) position; the 16 extra entries
// catch a run that overshoots coefficient 63, as libjpeg's table does.
static const uint8_t natural_order[80] = {
    0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6,  7,  14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
    63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63,
};

// T.81 Annex K.3 tables, loaded into slots 0 and 1 before any DHT.
static const uint8_t std_dc_luma_bits[16] = {0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0};
static const uint8_t std_dc_chroma_bits[16] = {0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0};
static const uint8_t std_dc_vals[12] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
static const uint8_t std_ac_luma_bits[16] = {0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d};
static const uint8_t std_ac_luma_vals[162] = {
    0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07,
    0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0,
    0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28,
    0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
    0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
    0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89,
    0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
    0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5,
    0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2,
    0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
    0xf9, 0xfa,
};
static const uint8_t std_ac_chroma_bits[16] = {0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77};
static const uint8_t std_ac_chroma_vals[162] = {
    0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71,
    0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0,
    0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26,
    0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48,
    0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68,
    0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87,
    0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5,
    0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3,
    0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda,
    0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
    0xf9, 0xfa,
};

typedef struct {
    bool defined;
    bool valid;             // libjpeg only rejects a bad table once a scan uses it
    uint8_t look_len[256];  // 8-bit lookahead: code length, 0 = longer than 8
    uint8_t look_val[256];
    int32_t maxcode[18];
    int32_t valoffset[18];
    uint8_t vals[256];
} huff_table;

typedef struct {
    const uint8_t* data;
    uint32_t size;
    uint32_t pos;
    uint64_t buf;       // MSB-aligned
    uint32_t bits;
    uint8_t marker;     // marker that stopped the reader, 0 if none
    bool insufficient;  // ran past the segment: zeros until the next restart
    bool eof;           // wanted a byte past the end of the data
    bool corrupt;       // a bad Huffman code (see jpeg_decode_into)
} bit_reader;

typedef struct {
    uint8_t count;
    uint8_t comp[4];  // index into info->comp
    uint8_t td[4];
    uint8_t ta[4];
    uint8_t ss, se, ah, al;
} scan_header;

typedef struct {
    huff_table dc[4];
    huff_table ac[4];
    bool qt_defined[4];
    uint16_t qt[4][64];       // natural order
    bool latched[JPEG_MAX_COMPONENTS];
    bool dc_seen[JPEG_MAX_COMPONENTS];  // progressive: a DC first scan covered it
    uint16_t comp_qt[JPEG_MAX_COMPONENTS][64];
    uint32_t restart_interval;
    int32_t pred[JPEG_MAX_COMPONENTS];
    uint32_t eobrun;
    uint32_t restarts_to_go;
    uint8_t next_restart;
} jpeg_state;

#define STATE_SIZE ((sizeof(jpeg_state) + 63) & ~(uint64_t)63)

static uint32_t be16(const uint8_t* p) { return ((uint32_t)p[0] << 8) | p[1]; }

// ---- Huffman tables -------------------------------------------------------

static void build_huff(huff_table* t, const uint8_t bits[16], const uint8_t* vals, uint32_t count, bool dc) {
    t->defined = true;
    t->valid = true;
    for (uint32_t i = 0; i < 256; i++) {
        t->vals[i] = i < count ? vals[i] : 0;
        t->look_len[i] = 0;
        t->look_val[i] = 0;
    }
    if (dc)
        for (uint32_t i = 0; i < count; i++)
            if (vals[i] > 15) t->valid = false;
    // Canonical codes (Figure C.2); like libjpeg, refuse a length whose
    // codes overflow it - which also rules out the all-ones code.
    int32_t code = 0;
    uint32_t p = 0;
    uint32_t last = 0;
    for (uint32_t l = 1; l <= 16; l++)
        if (bits[l - 1]) last = l;
    for (uint32_t l = 1; l <= 16; l++) {
        uint32_t n = bits[l - 1];
        t->valoffset[l] = (int32_t)p - code;
        if (n) {
            for (uint32_t i = 0; i < n; i++) {
                if (l <= 8) {
                    uint32_t shift = 8 - l;
                    uint32_t base = ((uint32_t)(code + (int32_t)i) << shift) & 0xFF;
                    for (uint32_t j = 0; j < (1u << shift); j++) {
                        t->look_len[base + j] = (uint8_t)l;
                        t->look_val[base + j] = t->vals[(p + i) & 0xFF];
                    }
                }
            }
            p += n;
            code += (int32_t)n;
            t->maxcode[l] = code - 1;
        } else {
            t->maxcode[l] = -1;
        }
        if (l <= last && code >= (1 << l)) t->valid = false;
        code <<= 1;
    }
    t->maxcode[17] = 0x7FFFFFFF;
}

static void load_std_tables(jpeg_state* st) {
    build_huff(&st->dc[0], std_dc_luma_bits, std_dc_vals, 12, true);
    build_huff(&st->dc[1], std_dc_chroma_bits, std_dc_vals, 12, true);
    build_huff(&st->ac[0], std_ac_luma_bits, std_ac_luma_vals, 162, false);
    build_huff(&st->ac[1], std_ac_chroma_bits, std_ac_chroma_vals, 162, false);
}

// ---- Bit reader -----------------------------------------------------------

static void br_fill(bit_reader* br) {
    while (br->bits <= 56 && br->marker == 0) {
        if (br->pos >= br->size) {
            br->marker = MARKER_EOI;
            br->eof = true;
            break;
        }
        uint32_t c = br->data[br->pos++];
        if (c == 0xFF) {
            do {
                if (br->pos >= br->size) {
                    br->marker = MARKER_EOI;
                    br->eof = true;
                    return;
                }
                c = br->data[br->pos++];
            } while (c == 0xFF);
            if (c != 0) {
                br->marker = (uint8_t)c;
                return;
            }
            c = 0xFF;
        }
        br->buf |= (uint64_t)c << (56 - br->bits);
        br->bits += 8;
    }
}

static uint32_t br_bits(bit_reader* br, uint32_t n) {
    if (n == 0) return 0;
    if (br->bits < n) {
        br_fill(br);
        if (br->bits < n) {
            // Past the segment: libjpeg goes on with zero bits for this
            // MCU and skips the rest of the segment.
            br->insufficient = true;
            br->bits = 57;
        }
    }
    uint32_t v = (uint32_t)(br->buf >> (64 - n));
    br->buf <<= n;
    br->bits -= n;
    return v;
}

static uint32_t huff_decode(bit_reader* br, const huff_table* t) {
    uint32_t l;
    int32_t code;
    if (br->bits < 8) br_fill(br);
    if (br->bits >= 8) {
        uint32_t idx = (uint32_t)(br->buf >> 56);
        uint32_t len = t->look_len[idx];
        if (len) {
            br->buf <<= len;
            br->bits -= len;
            return t->look_val[idx];
        }
        l = 9;
        code = (int32_t)br_bits(br, 9);
    } else {
        l = 1;
        code = (int32_t)br_bits(br, 1);
    }
    while (l <= 16 && code > t->maxcode[l]) {
        code = (code << 1) | (int32_t)br_bits(br, 1);
        l++;
    }
    if (l > 16) {
        br->corrupt = true;  // "bad Huffman code"; libjpeg fakes a zero
        return 0;
    }
    return t->vals[(uint32_t)(code + t->valoffset[l]) & 0xFF];
}

static int32_t extend(uint32_t v, uint32_t s) {
    if (s == 0) return 0;
    if (v < (1u << (s - 1))) return (int32_t)v - (int32_t)(1u << s) + 1;
    return (int32_t)v;
}

// ---- Markers --------------------------------------------------------------

// libjpeg's next_marker(): skip garbage up to 0xFF, then fill bytes; FF00
// is not a marker. 0 at the end of the data.
static uint8_t next_marker(const uint8_t* d, uint32_t size, uint32_t* pos) {
    for (;;) {
        while (*pos < size && d[*pos] != 0xFF) (*pos)++;
        while (*pos < size && d[*pos] == 0xFF) (*pos)++;
        if (*pos >= size) return 0;
        uint8_t c = d[(*pos)++];
        if (c != 0) return c;
    }
}

static bool read_dqt(jpeg_state* st, const uint8_t* p, uint32_t len) {
    while (len > 0) {
        uint32_t n = p[0] & 15;
        uint32_t prec = p[0] >> 4;
        p++;
        len--;
        if (n >= 4) return false;
        uint32_t count = 64;
        uint16_t q[64];
        if (len < (prec ? 128u : 64u)) {
            for (uint32_t i = 0; i < 64; i++) q[i] = 1;
            count = prec ? len >> 1 : len;
        }
        for (uint32_t i = 0; i < 64; i++) q[i] = 1;
        for (uint32_t i = 0; i < count; i++) {
            uint32_t v = prec ? be16(p + 2 * i) : p[i];
            q[natural_order[i]] = (uint16_t)v;
        }
        uint32_t used = prec ? count * 2 : count;
        p += used;
        len -= used;
        if (st) {
            st->qt_defined[n] = true;
            for (uint32_t i = 0; i < 64; i++) st->qt[n][i] = q[i];
        }
    }
    return true;
}

static bool read_dht(jpeg_state* st, const uint8_t* p, uint32_t len) {
    while (len > 16) {
        uint32_t index = p[0];
        uint32_t count = 0;
        for (uint32_t i = 0; i < 16; i++) count += p[1 + i];
        len -= 17;
        if (count > 256 || count > len) return false;
        const uint8_t* bits = p + 1;
        const uint8_t* vals = p + 17;
        p += 17 + count;
        len -= count;
        bool ac = (index & 0x10) != 0;
        if (ac) index -= 0x10;
        if (index >= 4) return false;
        if (st) build_huff(ac ? &st->ac[index] : &st->dc[index], bits, vals, count, !ac);
    }
    return len == 0;
}

static void read_exif(const uint8_t* p, uint32_t n, jpeg_info* info) {
    if (n < 14 || p[0] != 'E' || p[1] != 'x' || p[2] != 'i' || p[3] != 'f' || p[4] != 0 || p[5] != 0) return;
    const uint8_t* t = p + 6;
    uint32_t tn = n - 6;
    bool le;
    if (t[0] == 'I' && t[1] == 'I') le = true;
    else if (t[0] == 'M' && t[1] == 'M') le = false;
    else return;
#define RD16(q) (le ? (uint32_t)(q)[0] | ((uint32_t)(q)[1] << 8) : ((uint32_t)(q)[0] << 8) | (q)[1])
#define RD32(q) (le ? RD16(q) | (RD16((q) + 2) << 16) : (RD16(q) << 16) | RD16((q) + 2))
    if (RD16(t + 2) != 42) return;
    uint32_t ifd = RD32(t + 4);
    if (ifd > tn || tn - ifd < 2) return;
    uint32_t entries = RD16(t + ifd);
    for (uint32_t i = 0; i < entries; i++) {
        uint32_t off = ifd + 2 + i * 12;
        if (off > tn || tn - off < 12) break;
        const uint8_t* e = t + off;
        if (RD16(e) == 0x0112 && RD16(e + 2) == 3 && RD32(e + 4) == 1) {
            uint32_t v = RD16(e + 8);
            if (v >= 1 && v <= 8) info->orientation = (uint8_t)v;
            break;
        }
    }
#undef RD16
#undef RD32
}

static bool read_sof(const uint8_t* p, uint32_t len, uint8_t marker, jpeg_info* info) {
    if (len < 6) return false;
    if (p[0] != 8) return false;  // 12-bit samples: not in any browser
    info->height = be16(p + 1);
    info->width = be16(p + 3);
    uint32_t n = p[5];
    if (info->width == 0 || info->height == 0 || n == 0) return false;
    if (len - 6 != n * 3) return false;
    if (n != 1 && n != 3 && n != 4) return false;
    if (info->width > JPEG_MAX_DIMENSION || info->height > JPEG_MAX_DIMENSION) return false;
    info->components = (uint8_t)n;
    info->progressive = marker == MARKER_SOF2;
    info->hmax = 1;
    info->vmax = 1;
    for (uint32_t i = 0; i < n; i++) {
        jpeg_component* c = &info->comp[i];
        c->id = p[6 + i * 3];
        // libjpeg-turbo: a repeated id becomes one past the largest so far.
        for (uint32_t j = 0; j < i; j++) {
            if (c->id == info->comp[j].id) {
                uint32_t m = info->comp[0].id;
                for (uint32_t k = 1; k < i; k++)
                    if (info->comp[k].id > m) m = info->comp[k].id;
                c->id = (uint8_t)(m + 1);
                break;
            }
        }
        c->h = p[7 + i * 3] >> 4;
        c->v = p[7 + i * 3] & 15;
        c->tq = p[8 + i * 3];
        if (c->h < 1 || c->h > 4 || c->v < 1 || c->v > 4) return false;
        if (c->h > info->hmax) info->hmax = c->h;
        if (c->v > info->vmax) info->vmax = c->v;
    }
    for (uint32_t i = 0; i < n; i++)  // fractional ratios: libjpeg has no upsampler for them
        if (info->hmax % info->comp[i].h || info->vmax % info->comp[i].v) return false;
    info->mcus_x = (info->width + 8u * info->hmax - 1) / (8u * info->hmax);
    info->mcus_y = (info->height + 8u * info->vmax - 1) / (8u * info->vmax);
    uint64_t off = STATE_SIZE;
    for (uint32_t i = 0; i < n; i++) {
        jpeg_component* c = &info->comp[i];
        c->bw = info->mcus_x * c->h;
        c->bh = info->mcus_y * c->v;
        c->samples_w = (uint32_t)(((uint64_t)info->width * c->h + info->hmax - 1) / info->hmax);
        c->samples_h = (uint32_t)(((uint64_t)info->height * c->v + info->vmax - 1) / info->vmax);
        c->real_bw = (c->samples_w + 7) / 8;
        c->real_bh = (c->samples_h + 7) / 8;
        c->plane_offset = off;
        off += ((uint64_t)c->bw * 8 * c->bh * 8 + 63) & ~(uint64_t)63;
    }
    for (uint32_t i = 0; i < n; i++) {
        jpeg_component* c = &info->comp[i];
        c->coef_offset = off;
        if (info->progressive) off += (uint64_t)c->bw * c->bh * 64 * 2;
    }
    // Upsampled rows, one per component.
    off += (uint64_t)n * info->mcus_x * info->hmax * 8;
    info->scratch_size = off;
    return true;
}

static void set_color(jpeg_info* info, bool jfif, bool adobe, uint8_t transform) {
    if (info->components == 1) {
        info->color = JPEG_COLOR_GRAY;
    } else if (info->components == 3) {
        if (jfif) info->color = JPEG_COLOR_YCBCR;
        else if (adobe) info->color = transform == 0 ? JPEG_COLOR_RGB : JPEG_COLOR_YCBCR;
        else if (info->comp[0].id == 'R' && info->comp[1].id == 'G' && info->comp[2].id == 'B') info->color = JPEG_COLOR_RGB;
        else info->color = JPEG_COLOR_YCBCR;
    } else {
        if (adobe) info->color = transform == 0 ? JPEG_COLOR_CMYK : JPEG_COLOR_YCCK;
        else info->color = JPEG_COLOR_CMYK;
    }
}

// Reads one marker segment's length and bounds. False if it runs past the
// data.
static bool segment(const uint8_t* d, uint32_t size, uint32_t* pos, const uint8_t** p, uint32_t* len) {
    if (*pos > size || size - *pos < 2) return false;
    uint32_t l = be16(d + *pos);
    if (l < 2 || l > size - *pos) return false;
    *p = d + *pos + 2;
    *len = l - 2;
    *pos += l;
    return true;
}

bool jpeg_parse(const uint8_t* data, uint32_t size, jpeg_info* info) {
    if (!data || !info || size < 4 || data[0] != 0xFF || data[1] != MARKER_SOI) return false;
    for (uint32_t i = 0; i < sizeof(*info); i++) ((uint8_t*)info)[i] = 0;
    info->orientation = 1;
    bool sof = false, jfif = false, adobe = false, exif = false;
    uint8_t transform = 0;
    uint32_t pos = 2;
    for (;;) {
        uint8_t m = next_marker(data, size, &pos);
        if (m == MARKER_EOI || m == 0) return false;  // no scan
        if ((m >= MARKER_RST0 && m <= MARKER_RST7) || m == MARKER_TEM) continue;
        const uint8_t* p;
        uint32_t len;
        if (!segment(data, size, &pos, &p, &len)) return false;
        if (m == MARKER_SOF0 || m == MARKER_SOF1 || m == MARKER_SOF2) {
            if (sof || !read_sof(p, len, m, info)) return false;
            sof = true;
        } else if ((m >= 0xC3 && m <= 0xCF && m != MARKER_DHT && m != 0xC8 && m != MARKER_DAC)) {
            return false;  // lossless, hierarchical, arithmetic
        } else if (m == MARKER_DHT) {
            if (!read_dht(0, p, len)) return false;
        } else if (m == MARKER_DQT) {
            if (!read_dqt(0, p, len)) return false;
        } else if (m == MARKER_DRI) {
            if (len != 2) return false;
        } else if (m == MARKER_SOS) {
            if (!sof) return false;
            set_color(info, jfif, adobe, transform);
            return true;
        } else if (m == MARKER_APP0) {
            if (len >= 14 && p[0] == 'J' && p[1] == 'F' && p[2] == 'I' && p[3] == 'F' && p[4] == 0) jfif = true;
        } else if (m == MARKER_APP14) {
            if (len >= 12 && p[0] == 'A' && p[1] == 'd' && p[2] == 'o' && p[3] == 'b' && p[4] == 'e') {
                adobe = true;
                transform = p[11];
            }
        } else if (m == MARKER_APP1) {
            if (!exif && len >= 6 && p[0] == 'E' && p[1] == 'x' && p[2] == 'i' && p[3] == 'f') {
                exif = true;
                read_exif(p, len, info);
            }
        } else if ((m >= 0xE0 && m <= 0xEF) || m == MARKER_COM || m == MARKER_DNL || m == MARKER_DAC) {
            // skipped
        } else {
            return false;  // JPG, JPGn, reserved: libjpeg's "unknown marker"
        }
    }
}

uint64_t jpeg_scratch_size(const jpeg_info* info) { return info->scratch_size; }

// ---- IDCT: libjpeg's jpeg_idct_islow --------------------------------------

#define CONST_BITS 13
#define PASS1_BITS 2
#define FIX_0_298631336 2446
#define FIX_0_390180644 3196
#define FIX_0_541196100 4433
#define FIX_0_765366865 6270
#define FIX_0_899976223 7373
#define FIX_1_175875602 9633
#define FIX_1_501321110 12299
#define FIX_1_847759065 15137
#define FIX_1_961570560 16069
#define FIX_2_053119869 16819
#define FIX_2_562915447 20995
#define FIX_3_072711026 25172

static inline int64_t descale(int64_t x, uint32_t n) { return (x + ((int64_t)1 << (n - 1))) >> n; }

// libjpeg's post-IDCT range limit: the value is taken modulo 1024 as a
// signed 10-bit number, then shifted by 128 and clamped.
static inline uint8_t idct_limit(int64_t v) {
    int32_t s = (int32_t)(((uint32_t)v & 1023) ^ 512) - 512 + 128;
    return (uint8_t)(s < 0 ? 0 : s > 255 ? 255 : s);
}

static void idct_islow(const int16_t* in, const uint16_t* q, uint8_t* out, uint32_t stride) {
    int32_t ws[64];
    for (uint32_t c = 0; c < 8; c++) {
        const int16_t* ip = in + c;
        const uint16_t* qp = q + c;
        int32_t* wp = ws + c;
        if (!ip[8] && !ip[16] && !ip[24] && !ip[32] && !ip[40] && !ip[48] && !ip[56]) {
            int32_t dc = (int32_t)((uint32_t)((int32_t)ip[0] * (int32_t)qp[0]) << PASS1_BITS);
            for (uint32_t r = 0; r < 8; r++) wp[r * 8] = dc;
            continue;
        }
        int64_t z1, z2, z3, z4, z5, t0, t1, t2, t3, t10, t11, t12, t13;
        z2 = (int64_t)ip[16] * qp[16];
        z3 = (int64_t)ip[48] * qp[48];
        z1 = (z2 + z3) * FIX_0_541196100;
        t2 = z1 + z3 * -FIX_1_847759065;
        t3 = z1 + z2 * FIX_0_765366865;
        z2 = (int64_t)ip[0] * qp[0];
        z3 = (int64_t)ip[32] * qp[32];
        t0 = (z2 + z3) * (1 << CONST_BITS);
        t1 = (z2 - z3) * (1 << CONST_BITS);
        t10 = t0 + t3;
        t13 = t0 - t3;
        t11 = t1 + t2;
        t12 = t1 - t2;
        t0 = (int64_t)ip[56] * qp[56];
        t1 = (int64_t)ip[40] * qp[40];
        t2 = (int64_t)ip[24] * qp[24];
        t3 = (int64_t)ip[8] * qp[8];
        z1 = t0 + t3;
        z2 = t1 + t2;
        z3 = t0 + t2;
        z4 = t1 + t3;
        z5 = (z3 + z4) * FIX_1_175875602;
        t0 *= FIX_0_298631336;
        t1 *= FIX_2_053119869;
        t2 *= FIX_3_072711026;
        t3 *= FIX_1_501321110;
        z1 *= -FIX_0_899976223;
        z2 *= -FIX_2_562915447;
        z3 *= -FIX_1_961570560;
        z4 *= -FIX_0_390180644;
        z3 += z5;
        z4 += z5;
        t0 += z1 + z3;
        t1 += z2 + z4;
        t2 += z2 + z3;
        t3 += z1 + z4;
        wp[0] = (int32_t)descale(t10 + t3, CONST_BITS - PASS1_BITS);
        wp[56] = (int32_t)descale(t10 - t3, CONST_BITS - PASS1_BITS);
        wp[8] = (int32_t)descale(t11 + t2, CONST_BITS - PASS1_BITS);
        wp[48] = (int32_t)descale(t11 - t2, CONST_BITS - PASS1_BITS);
        wp[16] = (int32_t)descale(t12 + t1, CONST_BITS - PASS1_BITS);
        wp[40] = (int32_t)descale(t12 - t1, CONST_BITS - PASS1_BITS);
        wp[24] = (int32_t)descale(t13 + t0, CONST_BITS - PASS1_BITS);
        wp[32] = (int32_t)descale(t13 - t0, CONST_BITS - PASS1_BITS);
    }
    for (uint32_t r = 0; r < 8; r++) {
        const int32_t* wp = ws + r * 8;
        uint8_t* op = out + r * stride;
        if (!wp[1] && !wp[2] && !wp[3] && !wp[4] && !wp[5] && !wp[6] && !wp[7]) {
            uint8_t v = idct_limit(descale(wp[0], PASS1_BITS + 3));
            for (uint32_t i = 0; i < 8; i++) op[i] = v;
            continue;
        }
        int64_t z1, z2, z3, z4, z5, t0, t1, t2, t3, t10, t11, t12, t13;
        z2 = wp[2];
        z3 = wp[6];
        z1 = (z2 + z3) * FIX_0_541196100;
        t2 = z1 + z3 * -FIX_1_847759065;
        t3 = z1 + z2 * FIX_0_765366865;
        t0 = ((int64_t)wp[0] + wp[4]) * (1 << CONST_BITS);
        t1 = ((int64_t)wp[0] - wp[4]) * (1 << CONST_BITS);
        t10 = t0 + t3;
        t13 = t0 - t3;
        t11 = t1 + t2;
        t12 = t1 - t2;
        t0 = wp[7];
        t1 = wp[5];
        t2 = wp[3];
        t3 = wp[1];
        z1 = t0 + t3;
        z2 = t1 + t2;
        z3 = t0 + t2;
        z4 = t1 + t3;
        z5 = (z3 + z4) * FIX_1_175875602;
        t0 *= FIX_0_298631336;
        t1 *= FIX_2_053119869;
        t2 *= FIX_3_072711026;
        t3 *= FIX_1_501321110;
        z1 *= -FIX_0_899976223;
        z2 *= -FIX_2_562915447;
        z3 *= -FIX_1_961570560;
        z4 *= -FIX_0_390180644;
        z3 += z5;
        z4 += z5;
        t0 += z1 + z3;
        t1 += z2 + z4;
        t2 += z2 + z3;
        t3 += z1 + z4;
        const uint32_t n = CONST_BITS + PASS1_BITS + 3;
        op[0] = idct_limit(descale(t10 + t3, n));
        op[7] = idct_limit(descale(t10 - t3, n));
        op[1] = idct_limit(descale(t11 + t2, n));
        op[6] = idct_limit(descale(t11 - t2, n));
        op[2] = idct_limit(descale(t12 + t1, n));
        op[5] = idct_limit(descale(t12 - t1, n));
        op[3] = idct_limit(descale(t13 + t0, n));
        op[4] = idct_limit(descale(t13 - t0, n));
    }
}

// ---- Scans ----------------------------------------------------------------

static bool read_sos(const uint8_t* p, uint32_t len, const jpeg_info* info, scan_header* s) {
    if (len < 1) return false;
    uint32_t n = p[0];
    if (len != n * 2 + 4 || n < 1 || n > 4) return false;
    s->count = (uint8_t)n;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t id = p[1 + i * 2];
        for (uint32_t j = 0; j < i; j++) {
            if (id == info->comp[s->comp[j]].id) {
                uint32_t m = info->comp[s->comp[0]].id;
                for (uint32_t k = 1; k < i; k++)
                    if (info->comp[s->comp[k]].id > m) m = info->comp[s->comp[k]].id;
                id = m + 1;
                break;
            }
        }
        uint32_t c = 0;
        while (c < info->components && info->comp[c].id != id) c++;
        if (c == info->components) return false;
        s->comp[i] = (uint8_t)c;
        s->td[i] = p[2 + i * 2] >> 4;
        s->ta[i] = p[2 + i * 2] & 15;
    }
    s->ss = p[1 + n * 2];
    s->se = p[2 + n * 2];
    s->ah = p[3 + n * 2] >> 4;
    s->al = p[3 + n * 2] & 15;
    if (n > 1) {
        uint32_t blocks = 0;
        for (uint32_t i = 0; i < n; i++) blocks += (uint32_t)info->comp[s->comp[i]].h * info->comp[s->comp[i]].v;
        if (blocks > MAX_BLOCKS_IN_MCU) return false;
    }
    if (info->progressive) {
        bool bad = false;
        if (s->ss == 0) {
            if (s->se != 0) bad = true;
        } else {
            if (s->ss > s->se || s->se > 63 || n != 1) bad = true;
        }
        if (s->ah != 0 && s->al != s->ah - 1) bad = true;
        if (s->al > 13) bad = true;
        if (bad) return false;
    }
    return true;
}

static bool table_ok(const huff_table* t, uint32_t index) { return index < 4 && t[index].defined && t[index].valid; }

static void decode_block_seq(bit_reader* br, jpeg_state* st, uint32_t ci, const huff_table* dc, const huff_table* ac, int16_t* blk) {
    uint32_t s = huff_decode(br, dc);
    int32_t diff = s ? extend(br_bits(br, s), s) : 0;
    st->pred[ci] = (int32_t)((uint32_t)st->pred[ci] + (uint32_t)diff);
    blk[0] = (int16_t)st->pred[ci];
    for (uint32_t k = 1; k < 64; k++) {
        uint32_t rs = huff_decode(br, ac);
        uint32_t r = rs >> 4;
        s = rs & 15;
        if (s) {
            k += r;
            int32_t v = extend(br_bits(br, s), s);
            blk[natural_order[k < 80 ? k : 79]] = (int16_t)v;
        } else {
            if (r != 15) break;
            k += 15;
        }
    }
}

static void decode_dc_first(bit_reader* br, jpeg_state* st, uint32_t ci, const huff_table* dc, int16_t* blk, uint32_t al) {
    uint32_t s = huff_decode(br, dc);
    int32_t diff = s ? extend(br_bits(br, s), s) : 0;
    st->pred[ci] = (int32_t)((uint32_t)st->pred[ci] + (uint32_t)diff);
    blk[0] = (int16_t)(uint32_t)((uint32_t)st->pred[ci] << al);
}

static void decode_ac_first(bit_reader* br, jpeg_state* st, const huff_table* ac, int16_t* blk, uint32_t ss, uint32_t se, uint32_t al) {
    if (st->eobrun > 0) {
        st->eobrun--;
        return;
    }
    for (uint32_t k = ss; k <= se; k++) {
        uint32_t rs = huff_decode(br, ac);
        uint32_t r = rs >> 4;
        uint32_t s = rs & 15;
        if (s) {
            k += r;
            int32_t v = extend(br_bits(br, s), s);
            blk[natural_order[k < 80 ? k : 79]] = (int16_t)(uint32_t)((uint32_t)v << al);
        } else if (r == 15) {
            k += 15;
        } else {
            st->eobrun = 1u << r;
            if (r) st->eobrun += br_bits(br, r);
            st->eobrun--;
            break;
        }
    }
}

static void refine_coef(bit_reader* br, int16_t* c, int32_t p1, int32_t m1) {
    if (br_bits(br, 1) && (*c & p1) == 0) *c = (int16_t)(*c >= 0 ? *c + p1 : *c + m1);
}

static void decode_ac_refine(bit_reader* br, jpeg_state* st, const huff_table* ac, int16_t* blk, uint32_t ss, uint32_t se, uint32_t al) {
    int32_t p1 = 1 << al;
    int32_t m1 = -p1;
    uint32_t k = ss;
    if (st->eobrun == 0) {
        for (; k <= se; k++) {
            uint32_t rs = huff_decode(br, ac);
            int32_t r = (int32_t)(rs >> 4);
            uint32_t s = rs & 15;
            int32_t value = 0;
            if (s) {
                if (s != 1) br->corrupt = true;  // a bad code, decoded on anyway
                value = br_bits(br, 1) ? p1 : m1;
            } else if (r != 15) {
                st->eobrun = 1u << r;
                if (r) st->eobrun += br_bits(br, (uint32_t)r);
                break;
            }
            do {
                int16_t* c = &blk[natural_order[k < 80 ? k : 79]];
                if (*c != 0) {
                    refine_coef(br, c, p1, m1);
                } else {
                    if (--r < 0) break;
                }
                k++;
            } while (k <= se);
            if (s) blk[natural_order[k < 80 ? k : 79]] = (int16_t)value;
        }
    }
    if (st->eobrun > 0) {
        for (; k <= se; k++) {
            int16_t* c = &blk[natural_order[k]];
            if (*c != 0) refine_coef(br, c, p1, m1);
        }
        st->eobrun--;
    }
}

// libjpeg's process_restart() and jpeg_resync_to_restart().
static void process_restart(bit_reader* br, jpeg_state* st, uint32_t ncomp) {
    br->buf = 0;
    br->bits = 0;
    uint8_t m = br->marker;
    if (m == 0) m = next_marker(br->data, br->size, &br->pos);
    if (m == 0) {
        br->eof = true;
        m = MARKER_EOI;
    }
    uint8_t want = (uint8_t)(MARKER_RST0 + st->next_restart);
    if (m == want) {
        m = 0;
    } else {
        for (;;) {
            int action;
            if (m < 0xC0) action = 2;
            else if (m < MARKER_RST0 || m > MARKER_RST7) action = 3;
            else if (m == MARKER_RST0 + ((st->next_restart + 1) & 7) || m == MARKER_RST0 + ((st->next_restart + 2) & 7)) action = 3;
            else if (m == MARKER_RST0 + ((st->next_restart - 1) & 7) || m == MARKER_RST0 + ((st->next_restart - 2) & 7)) action = 2;
            else action = 1;
            if (action == 1) {
                m = 0;
                break;
            }
            if (action == 3) break;
            if (br->eof) break;  // nothing left to scan
            m = next_marker(br->data, br->size, &br->pos);
            if (m == 0) {
                br->eof = true;
                m = MARKER_EOI;
            }
        }
    }
    br->marker = m;
    st->next_restart = (st->next_restart + 1) & 7;
    for (uint32_t i = 0; i < ncomp; i++) st->pred[i] = 0;
    st->eobrun = 0;
    st->restarts_to_go = st->restart_interval;
    if (br->marker == 0) br->insufficient = false;
}

static int16_t* coef_block(uint8_t* scratch, const jpeg_component* c, uint32_t bx, uint32_t by) {
    return (int16_t*)(scratch + c->coef_offset) + ((uint64_t)by * c->bw + bx) * 64;
}

static void decode_scan(bit_reader* br, jpeg_state* st, const jpeg_info* info, const scan_header* s, uint8_t* scratch) {
    for (uint32_t i = 0; i < JPEG_MAX_COMPONENTS; i++) st->pred[i] = 0;
    st->eobrun = 0;
    st->next_restart = 0;
    st->restarts_to_go = st->restart_interval;
    uint32_t mx, my;
    if (s->count == 1) {
        mx = info->comp[s->comp[0]].real_bw;
        my = info->comp[s->comp[0]].real_bh;
    } else {
        mx = info->mcus_x;
        my = info->mcus_y;
    }
    uint32_t kind = 0;  // 0 sequential, 1 DC first, 2 DC refine, 3 AC first, 4 AC refine
    if (info->progressive) kind = s->ss == 0 ? (s->ah == 0 ? 1 : 2) : (s->ah == 0 ? 3 : 4);
    for (uint32_t y = 0; y < my; y++) {
        for (uint32_t x = 0; x < mx; x++) {
            if (st->restart_interval) {
                if (st->restarts_to_go == 0) process_restart(br, st, JPEG_MAX_COMPONENTS);
                st->restarts_to_go--;
            }
            for (uint32_t i = 0; i < s->count; i++) {
                uint32_t ci = s->comp[i];
                const jpeg_component* c = &info->comp[ci];
                uint32_t bh = s->count == 1 ? 1 : c->h;
                uint32_t bv = s->count == 1 ? 1 : c->v;
                for (uint32_t v = 0; v < bv; v++) {
                    for (uint32_t h = 0; h < bh; h++) {
                        uint32_t bx = s->count == 1 ? x : x * c->h + h;
                        uint32_t by = s->count == 1 ? y : y * c->v + v;
                        if (kind == 0) {
                            int16_t blk[64];
                            for (uint32_t k = 0; k < 64; k++) blk[k] = 0;
                            if (!br->insufficient) decode_block_seq(br, st, ci, &st->dc[s->td[i]], &st->ac[s->ta[i]], blk);
                            uint32_t stride = c->bw * 8;
                            idct_islow(blk, st->comp_qt[ci], scratch + c->plane_offset + (uint64_t)by * 8 * stride + bx * 8, stride);
                            continue;
                        }
                        if (br->insufficient) continue;
                        int16_t* blk = coef_block(scratch, c, bx, by);
                        if (kind == 1) decode_dc_first(br, st, ci, &st->dc[s->td[i]], blk, s->al);
                        else if (kind == 2) {
                            if (br_bits(br, 1)) blk[0] = (int16_t)(blk[0] | (1 << s->al));
                        } else if (kind == 3) decode_ac_first(br, st, &st->ac[s->ta[i]], blk, s->ss, s->se, s->al);
                        else decode_ac_refine(br, st, &st->ac[s->ta[i]], blk, s->ss, s->se, s->al);
                    }
                }
            }
            if (br->eof) return;  // the image fails anyway
        }
    }
}

// ---- Upsampling and color conversion --------------------------------------

static const uint8_t* plane_row(uint8_t* scratch, const jpeg_component* c, int64_t y) {
    if (y < 0) y = 0;
    if (y >= (int64_t)c->samples_h) y = (int64_t)c->samples_h - 1;
    return scratch + c->plane_offset + (uint64_t)y * c->bw * 8;
}

// One output row of component c at full resolution, as libjpeg's
// upsamplers produce it (fancy triangle filters for 2:1 ratios).
static const uint8_t* upsample_row(uint8_t* scratch, const jpeg_info* info, const jpeg_component* c, uint32_t y, uint8_t* out) {
    uint32_t hr = info->hmax / c->h;
    uint32_t vr = info->vmax / c->v;
    uint32_t n = c->samples_w;
    uint32_t w = info->width;
    if (hr == 1 && vr == 1) return plane_row(scratch, c, y);
    if (hr == 2 && vr == 1 && n > 2) {
        const uint8_t* in = plane_row(scratch, c, y);
        out[0] = in[0];
        out[1] = (uint8_t)((in[0] * 3 + in[1] + 2) >> 2);
        for (uint32_t i = 1; i + 1 < n; i++) {
            uint32_t t = in[i] * 3u;
            out[2 * i] = (uint8_t)((t + in[i - 1] + 1) >> 2);
            out[2 * i + 1] = (uint8_t)((t + in[i + 1] + 2) >> 2);
        }
        out[2 * n - 2] = (uint8_t)((in[n - 1] * 3 + in[n - 2] + 1) >> 2);
        out[2 * n - 1] = in[n - 1];
        return out;
    }
    if (hr == 1 && vr == 2) {
        uint32_t row = y >> 1;
        bool below = y & 1;
        const uint8_t* a = plane_row(scratch, c, row);
        const uint8_t* b = plane_row(scratch, c, below ? (int64_t)row + 1 : (int64_t)row - 1);
        uint32_t bias = below ? 2 : 1;
        for (uint32_t x = 0; x < n; x++) out[x] = (uint8_t)((a[x] * 3u + b[x] + bias) >> 2);
        return out;
    }
    if (hr == 2 && vr == 2 && n > 2) {
        uint32_t row = y >> 1;
        bool below = y & 1;
        const uint8_t* a = plane_row(scratch, c, row);
        const uint8_t* b = plane_row(scratch, c, below ? (int64_t)row + 1 : (int64_t)row - 1);
        uint32_t last = a[0] * 3u + b[0];
        uint32_t cur = last;
        uint32_t next = a[1] * 3u + b[1];
        out[0] = (uint8_t)((cur * 4 + 8) >> 4);
        out[1] = (uint8_t)((cur * 3 + next + 7) >> 4);
        for (uint32_t i = 1; i + 1 < n; i++) {
            last = cur;
            cur = next;
            next = a[i + 1] * 3u + b[i + 1];
            out[2 * i] = (uint8_t)((cur * 3 + last + 8) >> 4);
            out[2 * i + 1] = (uint8_t)((cur * 3 + next + 7) >> 4);
        }
        last = cur;
        cur = next;
        out[2 * n - 2] = (uint8_t)((cur * 3 + last + 8) >> 4);
        out[2 * n - 1] = (uint8_t)((cur * 4 + 7) >> 4);
        return out;
    }
    const uint8_t* in = plane_row(scratch, c, y / vr);
    for (uint32_t x = 0; x < w; x++) out[x] = in[x / hr];
    return out;
}

static inline uint8_t clamp255(int32_t v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }

// libjpeg's ycc_rgb_convert tables, computed on the fly: FIX(1.40200),
// FIX(1.77200), FIX(0.71414), FIX(0.34414) at 16 fraction bits.
static inline void ycc_to_rgb(int32_t y, int32_t cb, int32_t cr, int32_t* r, int32_t* g, int32_t* b) {
    cb -= 128;
    cr -= 128;
    *r = y + ((91881 * cr + 32768) >> 16);
    *g = y + ((-22554 * cb + 32768 - 46802 * cr) >> 16);
    *b = y + ((116130 * cb + 32768) >> 16);
}

bool jpeg_decode_into(const uint8_t* data, uint32_t size, const jpeg_info* info, uint8_t* scratch, uint32_t* pixels) {
    if (!data || !info || !scratch || !pixels || size < 4) return false;
    jpeg_state* st = (jpeg_state*)scratch;
    for (uint64_t i = 0; i < sizeof(jpeg_state); i++) scratch[i] = 0;
    load_std_tables(st);
    for (uint32_t i = 0; i < info->components; i++) {
        const jpeg_component* c = &info->comp[i];
        uint64_t n = (uint64_t)c->bw * 8 * c->bh * 8;
        uint8_t* p = scratch + c->plane_offset;
        for (uint64_t j = 0; j < n; j++) p[j] = 128;  // a component no scan covers stays mid-gray
        if (info->progressive) {
            uint8_t* q = scratch + c->coef_offset;
            uint64_t m = (uint64_t)c->bw * c->bh * 128;
            for (uint64_t j = 0; j < m; j++) q[j] = 0;
        }
    }

    // A file that ends before its EOI marker - in a scan, in a marker
    // segment, or right after its last scan - fails. Chrome feeds libjpeg
    // through a suspending source, and once all the data is there a decoder
    // that still wants more fails the image; what it showed of truncated
    // files on jpeg-decoder's corpus followed no rule simpler than "refuse"
    // matches better.
    uint32_t pos = 2;
    uint32_t scans = 0;
    uint8_t pending = 0;
    bool sof = false;
    for (;;) {
        uint8_t m = pending ? pending : next_marker(data, size, &pos);
        pending = 0;
        if (m == 0) return false;  // no EOI
        if (m == MARKER_EOI) break;
        if ((m >= MARKER_RST0 && m <= MARKER_RST7) || m == MARKER_TEM) continue;
        const uint8_t* p;
        uint32_t len;
        if (!segment(data, size, &pos, &p, &len)) return false;
        if (m == MARKER_SOF0 || m == MARKER_SOF1 || m == MARKER_SOF2) {
            if (sof) return false;
            sof = true;
        } else if (m == MARKER_DHT) {
            if (!read_dht(st, p, len)) return false;
        } else if (m == MARKER_DQT) {
            if (!read_dqt(st, p, len)) return false;
        } else if (m == MARKER_DRI) {
            if (len != 2) return false;
            st->restart_interval = be16(p);
        } else if (m == MARKER_SOS) {
            if (!sof) return false;
            scan_header s;
            if (!read_sos(p, len, info, &s)) return false;
            for (uint32_t i = 0; i < s.count; i++) {
                uint32_t ci = s.comp[i];
                if (!st->latched[ci]) {
                    uint32_t tq = info->comp[ci].tq;
                    if (tq >= 4 || !st->qt_defined[tq]) return false;
                    for (uint32_t k = 0; k < 64; k++) st->comp_qt[ci][k] = st->qt[tq][k];
                    st->latched[ci] = true;
                }
                bool need_dc = !info->progressive || (s.ss == 0 && s.ah == 0);
                bool need_ac = !info->progressive || s.ss != 0;
                if (need_dc && !table_ok(st->dc, s.td[i])) return false;
                if (need_ac && !table_ok(st->ac, s.ta[i])) return false;
            }
            if (info->progressive && s.ss == 0 && s.ah == 0)
                for (uint32_t i = 0; i < s.count; i++) st->dc_seen[s.comp[i]] = true;
            bit_reader br = {data, size, pos, 0, 0, 0, false, false, false};
            decode_scan(&br, st, info, &s, scratch);
            if (br.eof) return false;
            // Chrome also refuses a progressive JPEG with a bad Huffman code
            // in it (Blink stops reading a progressive JPEG at a "Corrupt
            // JPEG data" warning, codereview 1180013006). Of libjpeg's other
            // corrupt-data warnings - premature end of a segment, skipped
            // bytes, a wrong restart marker - none made a difference against
            // Chrome on the jpeg-decoder corpus, so they stay tolerated.
            if (br.corrupt && info->progressive) return false;
            pos = br.pos;
            pending = br.marker;
            if (++scans >= MAX_SCANS) break;
        } else if ((m >= 0xE0 && m <= 0xEF) || m == MARKER_COM || m == MARKER_DNL || m == MARKER_DAC) {
            // skipped
        } else {
            return false;
        }
    }
    if (scans == 0) return false;

    if (info->progressive) {
        // Chrome refuses a progressive image with a component that never got
        // a DC scan (libjpeg only warns; observed on
        // jpeg-decoder's progressive-missing-dc.jpg).
        for (uint32_t i = 0; i < info->components; i++)
            if (!st->dc_seen[i]) return false;
        for (uint32_t i = 0; i < info->components; i++) {
            const jpeg_component* c = &info->comp[i];
            if (!st->latched[i]) continue;  // never scanned: stays mid-gray
            uint32_t stride = c->bw * 8;
            for (uint32_t by = 0; by < c->bh; by++)
                for (uint32_t bx = 0; bx < c->bw; bx++)
                    idct_islow(coef_block(scratch, c, bx, by), st->comp_qt[i],
                               scratch + c->plane_offset + (uint64_t)by * 8 * stride + bx * 8, stride);
        }
    }

    uint32_t row_w = info->mcus_x * info->hmax * 8;
    uint8_t* rows = scratch + info->scratch_size - (uint64_t)info->components * row_w;
    for (uint32_t y = 0; y < info->height; y++) {
        const uint8_t* r[JPEG_MAX_COMPONENTS];
        for (uint32_t i = 0; i < info->components; i++) r[i] = upsample_row(scratch, info, &info->comp[i], y, rows + (uint64_t)i * row_w);
        uint32_t* out = pixels + (uint64_t)y * info->width;
        for (uint32_t x = 0; x < info->width; x++) {
            int32_t R, G, B;
            switch (info->color) {
            case JPEG_COLOR_GRAY:
                R = G = B = r[0][x];
                break;
            case JPEG_COLOR_RGB:
                R = r[0][x];
                G = r[1][x];
                B = r[2][x];
                break;
            case JPEG_COLOR_YCBCR:
                ycc_to_rgb(r[0][x], r[1][x], r[2][x], &R, &G, &B);
                break;
            default: {
                int32_t c0 = r[0][x], c1 = r[1][x], c2 = r[2][x];
                uint32_t k = r[3][x];
                if (info->color == JPEG_COLOR_YCCK) {
                    // libjpeg's ycck_cmyk_convert: YCC to RGB, inverted, K kept.
                    int32_t rr, gg, bb;
                    ycc_to_rgb(c0, c1, c2, &rr, &gg, &bb);
                    c0 = clamp255(255 - rr);
                    c1 = clamp255(255 - gg);
                    c2 = clamp255(255 - bb);
                }
                // Adobe CMYK is stored inverted; Blink: R = C * K / 255.
                R = (int32_t)((uint32_t)c0 * k / 255);
                G = (int32_t)((uint32_t)c1 * k / 255);
                B = (int32_t)((uint32_t)c2 * k / 255);
                break;
            }
            }
            out[x] = 0xFF000000u | ((uint32_t)clamp255(R) << 16) | ((uint32_t)clamp255(G) << 8) | clamp255(B);
        }
    }
    return true;
}
