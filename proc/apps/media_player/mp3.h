// MPEG-1 Layer III (MP3) decoder - hand-written from the Layer III
// specification, in fixed point (ring3 apps build -mgeneral-regs-only: no
// FPU). Every table it uses is in mp3_tables.h.
//
// The pipeline per granule and channel is the spec's own: side info,
// scalefactors (with scfsi reuse), Huffman decoding of big_values pairs
// and count1 quadruples, requantization |is|^(4/3) * 2^(q/4), ms/intensity
// stereo, short-block reordering, alias reduction, IMDCT (36- and 12-point)
// with windowing and overlap-add, frequency inversion, and the polyphase
// synthesis filterbank (matrixing + the 512-tap window D[]).
//
// Number formats: spectral and time-domain values are Q24 in int32
// (1.0 = 1 << 24, the output range being -1.0..1.0); cosine/sine factors
// are Q30; D[] is Q16. PCM out is signed 16-bit.
//
// Not supported: MPEG-2/2.5 (LSF) streams, free-format bitrate.

#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "mp3_tables.h"

#pragma GCC visibility push(hidden)

#define MP3_FRAME_SAMPLES 1152   // per channel
#define MP3_RESERVOIR_BYTES 2048  // 511 back + one frame's main data (<= 1441)
#define MP3_POW43_MAX 8206       // 15 + 2^13 - 1: the largest escaped value
#define MP3_HUFF_NODES 1500

typedef struct {
    uint32_t sample_rate;
    uint32_t bitrate;  // kbit/s
    uint32_t frame_bytes;
    uint8_t sr_index;  // 0 44.1k, 1 48k, 2 32k (the tables' order)
    uint8_t channels;
    uint8_t mode;      // 0 stereo, 1 joint stereo, 2 dual channel, 3 mono
    uint8_t mode_ext;
    bool crc;
} mp3_header;

typedef struct {
    uint32_t part2_3_length;
    uint32_t big_values;
    int32_t global_gain;
    uint32_t scalefac_compress;
    uint8_t window_switching;
    uint8_t block_type;
    uint8_t mixed;
    uint8_t table_select[3];
    uint8_t subblock_gain[3];
    uint8_t region0_count;
    uint8_t region1_count;
    uint8_t preflag;
    uint8_t scalefac_scale;
    uint8_t count1table;
} mp3_granule;

typedef struct {
    uint8_t reservoir[MP3_RESERVOIR_BYTES];
    uint32_t reservoir_len;
    uint8_t scalefac_l[2][22];
    uint8_t scalefac_s[2][13][3];
    int32_t is[2][576];       // Huffman-decoded values
    int32_t xr[2][576];       // requantized, then the IMDCT's input
    uint32_t nonzero[2];      // lines past this are all zero
    int32_t overlap[2][576];  // the IMDCT's second halves, per subband
    int32_t v[2][1024];       // synthesis FIFO
    uint32_t v_offset[2];
} mp3_decoder;

typedef struct {
    const uint8_t* data;
    uint32_t pos;  // bits
    uint32_t end;  // bits
} mp3_bits;

static int16_t g_mp3_nodes[MP3_HUFF_NODES][2];  // < 0: leaf -(symbol + 1); 0: empty
static int g_mp3_node_count;
static int16_t g_mp3_root[26];                  // by code table number (24, 25 = count1 A, B)
static uint32_t g_mp3_pow43[MP3_POW43_MAX + 1];  // i^(4/3), Q13
static bool g_mp3_ready;

// ---- bits ----

static uint32_t mp3_bit(mp3_bits* b) {
    uint32_t v = 0;
    if (b->pos < b->end) {
        v = (b->data[b->pos >> 3] >> (7 - (b->pos & 7))) & 1;
    }
    b->pos++;
    return v;
}

static uint32_t mp3_get(mp3_bits* b, uint32_t n) {
    uint32_t v = 0;
    while (n-- > 0) {
        v = (v << 1) | mp3_bit(b);
    }
    return v;
}

// ---- one-time setup ----

static const uint32_t* mp3_huff_codes(int base, uint32_t* count) {
    switch (base) {
    case 1: *count = 4; return mp3_huff_1;
    case 2: *count = 9; return mp3_huff_2;
    case 3: *count = 9; return mp3_huff_3;
    case 5: *count = 16; return mp3_huff_5;
    case 6: *count = 16; return mp3_huff_6;
    case 7: *count = 36; return mp3_huff_7;
    case 8: *count = 36; return mp3_huff_8;
    case 9: *count = 36; return mp3_huff_9;
    case 10: *count = 64; return mp3_huff_10;
    case 11: *count = 64; return mp3_huff_11;
    case 12: *count = 64; return mp3_huff_12;
    case 13: *count = 256; return mp3_huff_13;
    case 15: *count = 256; return mp3_huff_15;
    case 16: *count = 256; return mp3_huff_16;
    case 24: *count = 256; return mp3_huff_24;
    case 25: *count = 16; return mp3_huff_A;
    default: *count = 0; return 0;
    }
}

// A binary tree per code table, built from its (hlen, hcod) list.
static void mp3_build_tree(int base) {
    uint32_t count;
    const uint32_t* codes = mp3_huff_codes(base, &count);
    int root = g_mp3_node_count++;
    g_mp3_nodes[root][0] = 0;
    g_mp3_nodes[root][1] = 0;
    g_mp3_root[base] = (int16_t) root;
    for (uint32_t sym = 0; sym < count; sym++) {
        uint32_t len = codes[sym] >> 20;
        uint32_t code = codes[sym] & 0xFFFFF;
        int node = root;
        for (uint32_t b = len; b > 1; b--) {
            uint32_t bit = (code >> (b - 1)) & 1;
            if (g_mp3_nodes[node][bit] == 0) {
                int n = g_mp3_node_count++;
                g_mp3_nodes[n][0] = 0;
                g_mp3_nodes[n][1] = 0;
                g_mp3_nodes[node][bit] = (int16_t) n;
            }
            node = g_mp3_nodes[node][bit];
        }
        g_mp3_nodes[node][code & 1] = (int16_t) (-(int32_t) sym - 1);
    }
}

// floor(cbrt(n)) by bisection - only multiplies and compares.
static uint64_t mp3_cbrt(uint64_t n) {
    uint64_t lo = 0;
    uint64_t hi = 2097152;  // 2^21: (2^21)^3 = 2^63 > any n here
    while (lo < hi) {
        uint64_t mid = (lo + hi + 1) / 2;
        if (mid * mid * mid <= n) {
            lo = mid;
        } else {
            hi = mid - 1;
        }
    }
    return lo;
}

static void mp3_setup(void) {
    if (g_mp3_ready) {
        return;
    }
    g_mp3_node_count = 0;
    static const uint8_t bases[16] = {1, 2, 3, 5, 6, 7, 8, 9, 10, 11, 12, 13, 15, 16, 24, 25};
    for (int i = 0; i < 16; i++) {
        mp3_build_tree(bases[i]);
    }
    // i^(4/3) = i * cbrt(i); cbrt(i << 48) is cbrt(i) in Q16.
    for (uint32_t i = 0; i <= MP3_POW43_MAX; i++) {
        uint64_t c = mp3_cbrt((uint64_t) i << 48);
        g_mp3_pow43[i] = (uint32_t) ((i * c + 4) >> 3);
    }
    g_mp3_ready = true;
}

// ---- headers ----

// The 4 header bytes at p, if they're an MPEG-1 Layer III frame header.
static bool mp3_parse_header(const uint8_t* p, mp3_header* h) {
    static const uint16_t rates[15] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320};
    static const uint32_t freqs[3] = {44100, 48000, 32000};
    if (p[0] != 0xFF || (p[1] & 0xFE) != 0xFA) {  // sync, MPEG-1, Layer III
        return false;
    }
    uint32_t br = p[2] >> 4;
    uint32_t sr = (p[2] >> 2) & 3;
    if (br == 0 || br == 15 || sr == 3) {
        return false;
    }
    h->crc = (p[1] & 1) == 0;
    h->sr_index = (uint8_t) sr;
    h->sample_rate = freqs[sr];
    h->bitrate = rates[br];
    h->frame_bytes = 144000 * h->bitrate / h->sample_rate + ((p[2] >> 1) & 1);
    h->mode = p[3] >> 6;
    h->mode_ext = (p[3] >> 4) & 3;
    h->channels = h->mode == 3 ? 1 : 2;
    return true;
}

// An MPEG-2/2.5 Layer III header (to say why such a file won't play).
static bool mp3_is_lsf_header(const uint8_t* p) {
    return p[0] == 0xFF && (p[1] & 0xE0) == 0xE0 && ((p[1] >> 3) & 3) != 3 && ((p[1] >> 3) & 3) != 1
           && ((p[1] >> 1) & 3) == 1;
}

// Past a leading ID3v2 tag, if any.
static uint32_t mp3_skip_id3(const uint8_t* d, uint32_t size) {
    if (size < 10 || d[0] != 'I' || d[1] != 'D' || d[2] != '3') {
        return 0;
    }
    uint32_t len = ((uint32_t) (d[6] & 0x7F) << 21) | ((uint32_t) (d[7] & 0x7F) << 14)
                   | ((uint32_t) (d[8] & 0x7F) << 7) | (d[9] & 0x7F);
    len += 10 + ((d[5] & 0x10) ? 10 : 0);
    return len > size ? size : len;
}

// The next frame at or after pos whose header is followed by another
// valid header of the same sample rate (or the end of the data) - so a
// stray 0xFFFx inside a tag or picture isn't taken for a frame.
static bool mp3_find_frame(const uint8_t* d, uint32_t size, uint32_t* pos, mp3_header* h) {
    for (uint32_t p = *pos; p + 4 <= size; p++) {
        if (d[p] != 0xFF || !mp3_parse_header(d + p, h)) {
            continue;
        }
        uint32_t next = p + h->frame_bytes;
        mp3_header n;
        if (next + 4 > size || (mp3_parse_header(d + next, &n) && n.sample_rate == h->sample_rate)) {
            *pos = p;
            return true;
        }
    }
    return false;
}

// A Xing/Info (VBR/LAME) frame: a header frame with no audio in it.
static bool mp3_is_info_frame(const uint8_t* p, const mp3_header* h) {
    uint32_t off = 4 + (h->crc ? 2 : 0) + (h->channels == 1 ? 17 : 32);
    if (off + 4 > h->frame_bytes) {
        return false;
    }
    const uint8_t* t = p + off;
    return (t[0] == 'X' && t[1] == 'i' && t[2] == 'n' && t[3] == 'g') || (t[0] == 'I' && t[1] == 'n' && t[2] == 'f' && t[3] == 'o');
}

// ---- decoding ----

static void mp3_reset(mp3_decoder* d) {
    mp3_setup();
    d->reservoir_len = 0;
    for (int ch = 0; ch < 2; ch++) {
        for (int i = 0; i < 576; i++) {
            d->overlap[ch][i] = 0;
        }
        for (int i = 0; i < 1024; i++) {
            d->v[ch][i] = 0;
        }
        d->v_offset[ch] = 0;
    }
}

static int32_t mp3_mul30(int32_t a, int32_t b) {
    return (int32_t) (((int64_t) a * b + (1 << 29)) >> 30);
}

static void mp3_read_side_info(mp3_bits* b, const mp3_header* h, uint32_t* main_data_begin, uint8_t scfsi[2][4],
                               mp3_granule gr[2][2]) {
    *main_data_begin = mp3_get(b, 9);
    mp3_get(b, h->channels == 1 ? 5 : 3);  // private bits
    for (int ch = 0; ch < h->channels; ch++) {
        for (int band = 0; band < 4; band++) {
            scfsi[ch][band] = (uint8_t) mp3_get(b, 1);
        }
    }
    for (int g = 0; g < 2; g++) {
        for (int ch = 0; ch < h->channels; ch++) {
            mp3_granule* x = &gr[g][ch];
            x->part2_3_length = mp3_get(b, 12);
            x->big_values = mp3_get(b, 9);
            x->global_gain = (int32_t) mp3_get(b, 8);
            x->scalefac_compress = mp3_get(b, 4);
            x->window_switching = (uint8_t) mp3_get(b, 1);
            if (x->window_switching) {
                x->block_type = (uint8_t) mp3_get(b, 2);
                x->mixed = (uint8_t) mp3_get(b, 1);
                for (int r = 0; r < 2; r++) {
                    x->table_select[r] = (uint8_t) mp3_get(b, 5);
                }
                x->table_select[2] = 0;
                for (int w = 0; w < 3; w++) {
                    x->subblock_gain[w] = (uint8_t) mp3_get(b, 3);
                }
                // Implicit region boundaries (region1 starts at line 36).
                x->region0_count = (x->block_type == 2 && !x->mixed) ? 8 : 7;
                x->region1_count = (uint8_t) (20 - x->region0_count);
            } else {
                x->block_type = 0;
                x->mixed = 0;
                for (int r = 0; r < 3; r++) {
                    x->table_select[r] = (uint8_t) mp3_get(b, 5);
                }
                x->subblock_gain[0] = x->subblock_gain[1] = x->subblock_gain[2] = 0;
                x->region0_count = (uint8_t) mp3_get(b, 4);
                x->region1_count = (uint8_t) mp3_get(b, 3);
            }
            x->preflag = (uint8_t) mp3_get(b, 1);
            x->scalefac_scale = (uint8_t) mp3_get(b, 1);
            x->count1table = (uint8_t) mp3_get(b, 1);
        }
    }
}

static void mp3_read_scalefactors(mp3_decoder* d, mp3_bits* b, const mp3_granule* x, int g, int ch,
                                  const uint8_t scfsi[4]) {
    uint32_t slen1 = mp3_slen1[x->scalefac_compress];
    uint32_t slen2 = mp3_slen2[x->scalefac_compress];
    if (x->window_switching && x->block_type == 2) {
        int first_short = 0;
        if (x->mixed) {
            for (int sfb = 0; sfb < 8; sfb++) {
                d->scalefac_l[ch][sfb] = (uint8_t) mp3_get(b, slen1);
            }
            first_short = 3;
        }
        for (int sfb = first_short; sfb < 12; sfb++) {
            for (int w = 0; w < 3; w++) {
                d->scalefac_s[ch][sfb][w] = (uint8_t) mp3_get(b, sfb < 6 ? slen1 : slen2);
            }
        }
        for (int w = 0; w < 3; w++) {
            d->scalefac_s[ch][12][w] = 0;
        }
        return;
    }
    static const uint8_t band_start[5] = {0, 6, 11, 16, 21};
    for (int band = 0; band < 4; band++) {
        if (g == 1 && scfsi[band]) {
            continue;  // the first granule's scalefactors stand
        }
        for (int sfb = band_start[band]; sfb < band_start[band + 1]; sfb++) {
            d->scalefac_l[ch][sfb] = (uint8_t) mp3_get(b, sfb < 11 ? slen1 : slen2);
        }
    }
    d->scalefac_l[ch][21] = 0;
}

static int mp3_huff_symbol(mp3_bits* b, int base) {
    int node = g_mp3_root[base];
    for (int depth = 0; depth < 24; depth++) {
        int next = g_mp3_nodes[node][mp3_bit(b)];
        if (next < 0) {
            return -next - 1;
        }
        if (next == 0) {
            return -1;
        }
        node = next;
    }
    return -1;
}

static void mp3_read_huffman(mp3_decoder* d, mp3_bits* b, const mp3_granule* x, const mp3_header* h, int ch,
                             uint32_t end) {
    int32_t* is = d->is[ch];
    const uint16_t* sfb = mp3_sfb_long[h->sr_index];
    uint32_t region1;
    uint32_t region2;
    if (x->window_switching) {
        region1 = 36;
        region2 = 576;
    } else {
        uint32_t r1 = x->region0_count + 1u;
        uint32_t r2 = x->region0_count + x->region1_count + 2u;
        region1 = r1 < 23 ? sfb[r1] : 576;
        region2 = r2 < 23 ? sfb[r2] : 576;
    }
    uint32_t big = x->big_values * 2;
    big = big > 576 ? 576 : big;
    uint32_t i = 0;
    while (i < big) {
        int t = x->table_select[i < region1 ? 0 : (i < region2 ? 1 : 2)];
        mp3_huff_desc desc = mp3_huff_tables[t];
        int32_t vx = 0;
        int32_t vy = 0;
        if (desc.size != 0) {
            int sym = mp3_huff_symbol(b, desc.base);
            if (sym < 0) {
                break;
            }
            vx = sym / desc.size;
            vy = sym % desc.size;
            if (desc.linbits != 0 && vx == 15) {
                vx += (int32_t) mp3_get(b, desc.linbits);
            }
            if (vx != 0 && mp3_bit(b)) {
                vx = -vx;
            }
            if (desc.linbits != 0 && vy == 15) {
                vy += (int32_t) mp3_get(b, desc.linbits);
            }
            if (vy != 0 && mp3_bit(b)) {
                vy = -vy;
            }
        }
        is[i] = vx;
        is[i + 1] = vy;
        i += 2;
    }
    // count1: quadruples of -1/0/1 until this granule's bits run out.
    while (i + 4 <= 576 && b->pos < end) {
        int sym;
        if (x->count1table) {
            sym = 15 - (int) mp3_get(b, 4);
        } else {
            sym = mp3_huff_symbol(b, 25);
            if (sym < 0) {
                break;
            }
        }
        int32_t q[4];
        for (int k = 0; k < 4; k++) {
            q[k] = (sym >> (3 - k)) & 1;
            if (q[k] != 0 && mp3_bit(b)) {
                q[k] = -1;
            }
        }
        if (b->pos > end) {
            break;  // ran past this granule's part2_3_length: the quad isn't real
        }
        is[i] = q[0];
        is[i + 1] = q[1];
        is[i + 2] = q[2];
        is[i + 3] = q[3];
        i += 4;
    }
    d->nonzero[ch] = i;
    while (i < 576) {
        is[i++] = 0;
    }
}

// sign(v) |v|^(4/3) 2^(q/4), Q24.
static int32_t mp3_requantize(int32_t v, int32_t q) {
    if (v == 0) {
        return 0;
    }
    uint32_t a = (uint32_t) (v < 0 ? -v : v);
    a = a > MP3_POW43_MAX ? MP3_POW43_MAX : a;
    uint64_t m = (uint64_t) g_mp3_pow43[a] * (uint32_t) mp3_pow2_quarter[q & 3];  // Q43
    int32_t shift = 19 - (q >> 2);
    uint64_t r;
    if (shift >= 63) {
        r = 0;
    } else if (shift > 0) {
        r = (m + ((uint64_t) 1 << (shift - 1))) >> shift;
    } else if (shift == 0) {
        r = m;
    } else {
        r = (-shift >= 32 || m > (0x7FFFFFFFull >> -shift)) ? 0x7FFFFFFFull : m << -shift;
    }
    if (r > 0x7FFFFFFF) {
        r = 0x7FFFFFFF;
    }
    return v < 0 ? -(int32_t) r : (int32_t) r;
}

static void mp3_requantize_granule(mp3_decoder* d, const mp3_granule* x, const mp3_header* h, int ch) {
    const int32_t* is = d->is[ch];
    int32_t* xr = d->xr[ch];
    int32_t gain = x->global_gain - 210;
    int32_t mul = x->scalefac_scale ? 4 : 2;  // scalefac_multiplier in quarter steps
    const uint16_t* sl = mp3_sfb_long[h->sr_index];
    const uint16_t* ss = mp3_sfb_short[h->sr_index];
    if (!(x->window_switching && x->block_type == 2)) {
        for (int sfb = 0; sfb < 22; sfb++) {
            int32_t q = gain - mul * (d->scalefac_l[ch][sfb] + (x->preflag ? mp3_pretab[sfb] : 0));
            for (uint32_t i = sl[sfb]; i < sl[sfb + 1]; i++) {
                xr[i] = mp3_requantize(is[i], q);
            }
        }
        return;
    }
    int first_short = 0;
    if (x->mixed) {
        for (int sfb = 0; sfb < 8; sfb++) {  // lines 0..35 are long
            int32_t q = gain - mul * (d->scalefac_l[ch][sfb] + (x->preflag ? mp3_pretab[sfb] : 0));
            for (uint32_t i = sl[sfb]; i < sl[sfb + 1]; i++) {
                xr[i] = mp3_requantize(is[i], q);
            }
        }
        first_short = 3;
    }
    for (int sfb = first_short; sfb < 13; sfb++) {
        uint32_t width = ss[sfb + 1] - ss[sfb];
        for (int w = 0; w < 3; w++) {
            int32_t q = gain - 8 * x->subblock_gain[w] - mul * d->scalefac_s[ch][sfb][w];
            uint32_t base = 3u * ss[sfb] + (uint32_t) w * width;
            for (uint32_t j = 0; j < width; j++) {
                xr[base + j] = mp3_requantize(is[base + j], q);
            }
        }
    }
}

// The last nonzero line of the right channel's values in [from, to) with
// the given stride - -1 if there's none.
static int32_t mp3_last_nonzero(const int32_t* is, uint32_t from, uint32_t to) {
    for (uint32_t i = to; i > from; i--) {
        if (is[i - 1] != 0) {
            return (int32_t) (i - 1);
        }
    }
    return -1;
}

static void mp3_intensity_lines(mp3_decoder* d, uint8_t* done, uint32_t from, uint32_t count, uint32_t is_pos) {
    int32_t kl = mp3_is_left[is_pos];
    int32_t kr = mp3_is_right[is_pos];
    for (uint32_t i = from; i < from + count; i++) {
        int32_t m = d->xr[0][i];
        d->xr[0][i] = mp3_mul30(m, kl);
        d->xr[1][i] = mp3_mul30(m, kr);
        done[i] = 1;
    }
}

static void mp3_stereo(mp3_decoder* d, const mp3_granule* x, const mp3_header* h) {
    bool ms = (h->mode_ext & 2) != 0;
    bool intensity = (h->mode_ext & 1) != 0;
    static uint8_t done[576];  // static: a worker thread has a 4KB stack
    for (int i = 0; i < 576; i++) {
        done[i] = 0;
    }
    if (intensity) {
        const int32_t* right = d->is[1];
        const uint16_t* sl = mp3_sfb_long[h->sr_index];
        const uint16_t* ss = mp3_sfb_short[h->sr_index];
        bool short_blocks = x->window_switching && x->block_type == 2;
        bool long_part = !short_blocks;
        uint32_t long_sfbs = 22;
        if (short_blocks) {
            // Per window: every band above the right channel's last nonzero
            // line in that window carries intensity positions.
            int first = x->mixed ? 3 : 0;
            bool all_from_first = true;
            for (int w = 0; w < 3; w++) {
                int start_sfb = first;
                for (int sfb = 12; sfb >= first; sfb--) {
                    uint32_t width = ss[sfb + 1] - ss[sfb];
                    uint32_t base = 3u * ss[sfb] + (uint32_t) w * width;
                    if (mp3_last_nonzero(right, base, base + width) >= 0) {
                        start_sfb = sfb + 1;
                        break;
                    }
                }
                if (start_sfb != first) {
                    all_from_first = false;
                }
                for (int sfb = start_sfb; sfb < 13; sfb++) {
                    uint32_t width = ss[sfb + 1] - ss[sfb];
                    uint32_t is_pos = sfb < 12 ? d->scalefac_s[1][sfb][w] : (start_sfb < 12 ? d->scalefac_s[1][11][w] : 7);
                    if (is_pos < 7) {
                        mp3_intensity_lines(d, done, 3u * ss[sfb] + (uint32_t) w * width, width, is_pos);
                    }
                }
            }
            // A mixed block's long part counts only if no short window had
            // anything nonzero.
            long_part = x->mixed && all_from_first;
            long_sfbs = 8;
        }
        if (long_part) {
            int32_t last = mp3_last_nonzero(right, 0, sl[long_sfbs]);
            uint32_t start_sfb = 0;
            while (start_sfb < long_sfbs && (int32_t) sl[start_sfb] <= last) {
                start_sfb++;
            }
            for (uint32_t sfb = start_sfb; sfb < long_sfbs; sfb++) {
                uint32_t is_pos = sfb < 21 ? d->scalefac_l[1][sfb] : (start_sfb < 21 ? d->scalefac_l[1][20] : 7);
                if (is_pos < 7) {
                    mp3_intensity_lines(d, done, sl[sfb], sl[sfb + 1] - sl[sfb], is_pos);
                }
            }
        }
    }
    if (ms) {
        uint32_t n = d->nonzero[0] > d->nonzero[1] ? d->nonzero[0] : d->nonzero[1];
        for (uint32_t i = 0; i < n; i++) {
            if (done[i]) {
                continue;
            }
            int32_t m = d->xr[0][i];
            int32_t s = d->xr[1][i];
            d->xr[0][i] = mp3_mul30(m + s, MP3_INV_SQRT2);
            d->xr[1][i] = mp3_mul30(m - s, MP3_INV_SQRT2);
        }
    }
}

// Short blocks arrive band by band, window by window; the IMDCT wants
// each subband's 18 lines as 6 frequencies x 3 windows (index 3f + w).
static void mp3_reorder(mp3_decoder* d, const mp3_granule* x, const mp3_header* h, int ch) {
    const uint16_t* ss = mp3_sfb_short[h->sr_index];
    int32_t* xr = d->xr[ch];
    static int32_t tmp[576];
    int first = x->mixed ? 3 : 0;
    for (int sfb = first; sfb < 13; sfb++) {
        uint32_t start = ss[sfb];
        uint32_t width = ss[sfb + 1] - start;
        for (int w = 0; w < 3; w++) {
            for (uint32_t j = 0; j < width; j++) {
                tmp[3 * (start + j) + w] = xr[3 * start + w * width + j];
            }
        }
    }
    for (uint32_t i = 3u * ss[first]; i < 576; i++) {
        xr[i] = tmp[i];
    }
}

static void mp3_alias_reduce(int32_t* xr, int subbands) {
    for (int sb = 1; sb < subbands; sb++) {
        for (int i = 0; i < 8; i++) {
            int32_t lo = xr[18 * sb - 1 - i];
            int32_t hi = xr[18 * sb + i];
            xr[18 * sb - 1 - i] = mp3_mul30(lo, mp3_alias_cs[i]) - mp3_mul30(hi, mp3_alias_ca[i]);
            xr[18 * sb + i] = mp3_mul30(hi, mp3_alias_cs[i]) + mp3_mul30(lo, mp3_alias_ca[i]);
        }
    }
}

// IMDCT + window + overlap-add of one subband; out gets its 18 samples.
static void mp3_imdct(const int32_t* in, int block_type, int32_t* overlap, int32_t* out) {
    int32_t z[36];
    if (block_type != 2) {
        const int32_t* win = &mp3_imdct_window[block_type * 36];
        for (int i = 0; i < 36; i++) {
            const int32_t* c = &mp3_imdct_long[i * 18];
            int64_t sum = 0;
            for (int k = 0; k < 18; k++) {
                sum += (int64_t) in[k] * c[k];
            }
            z[i] = mp3_mul30((int32_t) (sum >> 30), win[i]);
        }
    } else {
        const int32_t* win = &mp3_imdct_window[2 * 36];
        for (int i = 0; i < 36; i++) {
            z[i] = 0;
        }
        for (int w = 0; w < 3; w++) {
            for (int i = 0; i < 12; i++) {
                const int32_t* c = &mp3_imdct_short[i * 6];
                int64_t sum = 0;
                for (int m = 0; m < 6; m++) {
                    sum += (int64_t) in[3 * m + w] * c[m];
                }
                z[6 + 6 * w + i] += mp3_mul30((int32_t) (sum >> 30), win[i]);
            }
        }
    }
    for (int i = 0; i < 18; i++) {
        out[i] = z[i] + overlap[i];
        overlap[i] = z[18 + i];
    }
}

static int16_t mp3_clip(int32_t q24) {
    int32_t s = (q24 + (1 << 8)) >> 9;
    return (int16_t) (s > 32767 ? 32767 : (s < -32768 ? -32768 : s));
}

// One time slot: 32 subband samples in, 32 PCM samples out (with stride).
static void mp3_synthesis(mp3_decoder* d, int ch, const int32_t* s, int16_t* out, int stride) {
    int32_t* v = d->v[ch];
    uint32_t off = (d->v_offset[ch] + 1024 - 64) & 1023;
    d->v_offset[ch] = off;
    int32_t in[32];
    for (int k = 0; k < 32; k++) {  // +-8.0 keeps the sums below in range
        int32_t x = s[k];
        in[k] = x > (1 << 27) ? (1 << 27) : (x < -(1 << 27) ? -(1 << 27) : x);
    }
    for (int i = 0; i < 64; i++) {
        const int32_t* n = &mp3_synth_cos[i * 32];
        int64_t sum = 0;
        for (int k = 0; k < 32; k++) {
            sum += (int64_t) in[k] * n[k];
        }
        v[(off + i) & 1023] = (int32_t) (sum >> 30);
    }
    for (int j = 0; j < 32; j++) {
        int64_t sum = 0;
        for (int i = 0; i < 8; i++) {
            sum += (int64_t) v[(off + i * 128 + j) & 1023] * mp3_synth_window[i * 64 + j];
            sum += (int64_t) v[(off + i * 128 + 96 + j) & 1023] * mp3_synth_window[i * 64 + 32 + j];
        }
        out[j * stride] = mp3_clip((int32_t) (sum >> 16));
    }
}

// Everything after stereo processing, for one channel of one granule:
// 576 PCM samples into out (interleaved with the given stride).
static void mp3_granule_to_pcm(mp3_decoder* d, const mp3_granule* x, const mp3_header* h, int ch, int16_t* out,
                               int stride) {
    int32_t* xr = d->xr[ch];
    bool short_blocks = x->window_switching && x->block_type == 2;
    if (short_blocks) {
        mp3_reorder(d, x, h, ch);
        if (x->mixed) {
            mp3_alias_reduce(xr, 2);
        }
    } else {
        mp3_alias_reduce(xr, 32);
    }
    static int32_t time[32][18];
    for (int sb = 0; sb < 32; sb++) {
        int bt = (x->window_switching && x->mixed && sb < 2) ? 0 : x->block_type;
        mp3_imdct(&xr[18 * sb], bt, &d->overlap[ch][18 * sb], time[sb]);
        if (sb & 1) {  // frequency inversion of the polyphase filterbank
            for (int t = 1; t < 18; t += 2) {
                time[sb][t] = -time[sb][t];
            }
        }
    }
    for (int t = 0; t < 18; t++) {
        int32_t s[32];
        for (int sb = 0; sb < 32; sb++) {
            s[sb] = time[sb][t];
        }
        mp3_synthesis(d, ch, s, &out[t * 32 * stride], stride);
    }
}

// Decodes the frame at p (whose header is h) into out: 1152 samples per
// channel, interleaved. False when the frame can't be decoded (its
// main data begins in a frame this decoder didn't see - right after a
// seek - or it's damaged); out is silence then, and the bit reservoir
// still takes in this frame's data so the next one can decode.
static bool mp3_decode_frame(mp3_decoder* d, const uint8_t* p, const mp3_header* h, int16_t* out) {
    uint32_t total = MP3_FRAME_SAMPLES * h->channels;
    uint32_t side_off = 4 + (h->crc ? 2 : 0);
    uint32_t side_len = h->channels == 1 ? 17 : 32;
    if (side_off + side_len > h->frame_bytes) {
        for (uint32_t i = 0; i < total; i++) {
            out[i] = 0;
        }
        return false;
    }
    mp3_bits sb = {p + side_off, 0, side_len * 8};
    uint32_t main_data_begin;
    uint8_t scfsi[2][4];
    mp3_granule gr[2][2];
    mp3_read_side_info(&sb, h, &main_data_begin, scfsi, gr);

    // The bit reservoir: keep just the 511 bytes a frame can reach back.
    bool ok = d->reservoir_len >= main_data_begin;
    uint32_t keep = ok ? main_data_begin : (d->reservoir_len < 511 ? d->reservoir_len : 511);
    for (uint32_t i = 0; i < keep; i++) {
        d->reservoir[i] = d->reservoir[d->reservoir_len - keep + i];
    }
    d->reservoir_len = keep;
    uint32_t main_len = h->frame_bytes - side_off - side_len;
    if (d->reservoir_len + main_len > MP3_RESERVOIR_BYTES) {
        main_len = MP3_RESERVOIR_BYTES - d->reservoir_len;
    }
    for (uint32_t i = 0; i < main_len; i++) {
        d->reservoir[d->reservoir_len + i] = p[side_off + side_len + i];
    }
    d->reservoir_len += main_len;
    if (!ok) {
        for (uint32_t i = 0; i < total; i++) {
            out[i] = 0;
        }
        return false;
    }

    mp3_bits b = {d->reservoir, 0, d->reservoir_len * 8};
    for (int g = 0; g < 2; g++) {
        for (int ch = 0; ch < h->channels; ch++) {
            const mp3_granule* x = &gr[g][ch];
            uint32_t start = b.pos;
            uint32_t end = start + x->part2_3_length;
            mp3_read_scalefactors(d, &b, x, g, ch, scfsi[ch]);
            mp3_read_huffman(d, &b, x, h, ch, end);
            b.pos = end;
            mp3_requantize_granule(d, x, h, ch);
        }
        if (h->channels == 2 && h->mode == 1) {
            mp3_stereo(d, &gr[g][0], h);
        }
        for (int ch = 0; ch < h->channels; ch++) {
            mp3_granule_to_pcm(d, &gr[g][ch], h, ch, &out[g * 576 * h->channels + ch], h->channels);
        }
    }
    return true;
}

#pragma GCC visibility pop
