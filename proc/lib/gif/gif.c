#include "gif.h"

#define LZW_TABLE 4096

typedef struct {
    uint16_t prefix[LZW_TABLE];
    uint8_t suffix[LZW_TABLE];
    uint8_t stack[LZW_TABLE];
} lzw_tables;

#define SAVED_OFFSET ((sizeof(lzw_tables) + 63) & ~(uint64_t)63)

static uint32_t le16(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8); }

static void read_palette(const uint8_t* p, uint32_t count, uint32_t* out) {
    for (uint32_t i = 0; i < 256; i++) out[i] = 0xFF000000u;  // missing entries: opaque black
    for (uint32_t i = 0; i < count; i++)
        out[i] = 0xFF000000u | ((uint32_t)p[i * 3] << 16) | ((uint32_t)p[i * 3 + 1] << 8) | p[i * 3 + 2];
}

// Skips a chain of data sub-blocks; false if the data ends first.
static bool skip_sub_blocks(const uint8_t* d, uint32_t size, uint32_t* pos) {
    for (;;) {
        if (*pos >= size) return false;
        uint32_t n = d[(*pos)++];
        if (n == 0) return true;
        if (n > size - *pos) return false;
        *pos += n;
    }
}

typedef struct {
    bool has_gce;
    uint8_t disposal;
    bool transparent;
    uint8_t transparent_index;
    uint32_t delay_cs;
} gce_state;

// Reads one extension block at *pos (just past 0x21). Fills gce for a
// Graphic Control Extension, info's loop count for NETSCAPE2.0.
static bool read_extension(const uint8_t* d, uint32_t size, uint32_t* pos, gce_state* gce, gif_info* info) {
    if (*pos >= size) return false;
    uint8_t label = d[(*pos)++];
    if (label == 0xF9 && *pos < size && d[*pos] >= 4 && size - *pos > 4) {
        const uint8_t* b = d + *pos + 1;
        gce->has_gce = true;
        // Chrome, like Netscape, takes 4 as 3 ("restore previous" was once
        // specified as the third bit); 5-7 mean nothing.
        uint8_t d = (b[0] >> 2) & 7;
        gce->disposal = d == 4 ? 3 : d > 4 ? 0 : d;
        gce->transparent = (b[0] & 1) != 0;
        gce->delay_cs = le16(b + 1);
        gce->transparent_index = b[3];
    } else if (label == 0xFF && info && *pos < size && d[*pos] == 11 && size - *pos > 15) {
        const uint8_t* id = d + *pos + 1;
        const uint8_t* sub = id + 11;
        bool netscape = true, anim = true;
        const char* n1 = "NETSCAPE2.0";
        const char* n2 = "ANIMEXTS1.0";
        for (uint32_t i = 0; i < 11; i++) {
            if (id[i] != (uint8_t)n1[i]) netscape = false;
            if (id[i] != (uint8_t)n2[i]) anim = false;
        }
        if ((netscape || anim) && sub[0] >= 3 && sub[1] == 1) {
            info->has_loop = true;
            info->loop_count = le16(sub + 2);
        }
    }
    return skip_sub_blocks(d, size, pos);
}

bool gif_parse(const uint8_t* data, uint32_t size, gif_info* info) {
    if (!data || !info || size < 13) return false;
    for (uint32_t i = 0; i < sizeof(*info); i++) ((uint8_t*)info)[i] = 0;
    if (data[0] != 'G' || data[1] != 'I' || data[2] != 'F' || data[3] != '8' || (data[4] != '7' && data[4] != '9') ||
        data[5] != 'a')
        return false;
    uint32_t sw = le16(data + 6), sh = le16(data + 8);
    uint8_t flags = data[10];
    uint32_t pos = 13;
    if (flags & 0x80) {
        uint32_t n = 2u << (flags & 7);
        if (size - pos < n * 3) return false;
        info->global_count = n;
        read_palette(data + pos, n, info->global);
        pos += n * 3;
    } else {
        read_palette(data, 0, info->global);
    }
    info->frames_pos = pos;
    info->loop_count = 1;
    gce_state gce = {0};
    for (;;) {
        if (pos >= size) return false;
        uint8_t b = data[pos++];
        if (b == 0x21) {
            if (!read_extension(data, size, &pos, &gce, info)) return false;
        } else if (b == 0x2C) {
            if (size - pos < 9) return false;
            uint32_t x = le16(data + pos), y = le16(data + pos + 2);
            uint32_t w = le16(data + pos + 4), h = le16(data + pos + 6);
            // Wuffs (Chrome): the image is the screen grown to hold frame 0.
            info->width = sw > x + w ? sw : x + w;
            info->height = sh > y + h ? sh : y + h;
            if (info->width > GIF_MAX_DIMENSION || info->height > GIF_MAX_DIMENSION) return false;
            return info->width > 0 && info->height > 0;
        } else {
            return false;  // trailer before any frame, or an unknown block
        }
    }
}

uint64_t gif_scratch_size(const gif_info* info) { return SAVED_OFFSET + (uint64_t)info->width * info->height * 4; }

void gif_rewind(const gif_info* info, gif_cursor* cur, uint32_t* canvas) {
    for (uint32_t i = 0; i < sizeof(*cur); i++) ((uint8_t*)cur)[i] = 0;
    cur->pos = info->frames_pos;
    for (uint64_t i = 0; i < (uint64_t)info->width * info->height; i++) canvas[i] = 0;
}

typedef struct {
    const uint8_t* d;
    uint32_t size;
    uint32_t pos;
    uint32_t block_left;  // bytes left in the current sub-block
    bool ended;           // block terminator or end of data reached
    bool eof;             // the data itself ran out
    uint32_t acc;
    uint32_t bits;
} code_reader;

static bool next_byte(code_reader* r, uint8_t* out) {
    while (r->block_left == 0) {
        if (r->ended) return false;
        if (r->pos >= r->size) {
            r->ended = r->eof = true;
            return false;
        }
        r->block_left = r->d[r->pos++];
        if (r->block_left == 0) {
            r->ended = true;
            return false;
        }
    }
    if (r->pos >= r->size) {
        r->ended = r->eof = true;
        return false;
    }
    *out = r->d[r->pos++];
    r->block_left--;
    return true;
}

// -1 when the data ends.
static int32_t read_code(code_reader* r, uint32_t width) {
    while (r->bits < width) {
        uint8_t b;
        if (!next_byte(r, &b)) return -1;
        r->acc |= (uint32_t)b << r->bits;
        r->bits += 8;
    }
    int32_t code = (int32_t)(r->acc & ((1u << width) - 1));
    r->acc >>= width;
    r->bits -= width;
    return code;
}

static uint32_t interlaced_row(uint32_t n, uint32_t h) {
    // Rows in pass order: 0,8,16.. then 4,12.. then 2,6.. then 1,3..
    uint32_t p1 = (h + 7) / 8, p2 = (h + 3) / 8, p3 = (h + 1) / 4;
    if (n < p1) return n * 8;
    n -= p1;
    if (n < p2) return n * 8 + 4;
    n -= p2;
    if (n < p3) return n * 4 + 2;
    n -= p3;
    return n * 2 + 1;
}

bool gif_next_frame(const uint8_t* data, uint32_t size, const gif_info* info, gif_cursor* cur, uint8_t* scratch,
                    uint32_t* canvas) {
    if (cur->done) return false;
    lzw_tables* t = (lzw_tables*)scratch;
    uint32_t* saved = (uint32_t*)(scratch + SAVED_OFFSET);
    uint32_t W = info->width, H = info->height;
    uint32_t pos = cur->pos;
    gce_state gce = {0};
    for (;;) {
        if (pos >= size) {
            cur->done = true;  // no trailer: the frames so far are the image
            return false;
        }
        uint8_t b = data[pos++];
        if (b == 0x21) {
            if (!read_extension(data, size, &pos, &gce, 0)) {
                cur->done = true;
                return false;
            }
            continue;
        }
        if (b != 0x2C) {  // trailer, or an unknown block: the animation ends
            cur->done = true;
            return false;
        }
        break;
    }
    if (size - pos < 9) {
        cur->done = true;
        return false;
    }
    uint32_t fx = le16(data + pos), fy = le16(data + pos + 2);
    uint32_t fw = le16(data + pos + 4), fh = le16(data + pos + 6);
    uint8_t flags = data[pos + 8];
    pos += 9;
    uint32_t local[256];
    const uint32_t* pal = info->global;
    if (flags & 0x80) {
        uint32_t n = 2u << (flags & 7);
        if (size - pos < n * 3) {
            cur->done = true;
            return false;
        }
        read_palette(data + pos, n, local);
        pal = local;
        pos += n * 3;
    }
    if (pos >= size) {
        cur->done = true;
        return false;
    }
    uint32_t min_size = data[pos++];
    if (min_size < 1 || min_size > 8) {
        cur->done = true;
        return false;
    }

    // The previous frame's disposal.
    if (cur->index > 0) {
        if (cur->disposal == 2) {
            for (uint32_t y = cur->y; y < cur->y + cur->h; y++)
                for (uint32_t x = cur->x; x < cur->x + cur->w; x++) canvas[(uint64_t)y * W + x] = 0;
        } else if (cur->disposal == 3) {
            for (uint32_t y = cur->y; y < cur->y + cur->h; y++)
                for (uint32_t x = cur->x; x < cur->x + cur->w; x++) canvas[(uint64_t)y * W + x] = saved[(uint64_t)y * W + x];
        }
    }
    // This frame's rectangle, clipped to the image.
    uint32_t cx = fx < W ? fx : W, cy = fy < H ? fy : H;
    uint32_t cw = fx < W ? (fw < W - fx ? fw : W - fx) : 0;
    uint32_t ch = fy < H ? (fh < H - fy ? fh : H - fy) : 0;
    if (gce.disposal == 3)
        for (uint32_t y = cy; y < cy + ch; y++)
            for (uint32_t x = cx; x < cx + cw; x++) saved[(uint64_t)y * W + x] = canvas[(uint64_t)y * W + x];

    // LZW, as Wuffs reads it: a full table keeps its 12-bit width, the
    // first code after a clear must be a literal, a code past the next
    // free slot is an error.
    uint32_t clear = 1u << min_size, eoi = clear + 1;
    uint32_t width = min_size + 1, save = eoi + 1;
    int32_t prev = -1;
    uint64_t total = (uint64_t)fw * fh, n = 0;
    bool interlace = (flags & 0x40) != 0;
    bool trans = gce.transparent;
    uint8_t ti = gce.transparent_index;
    code_reader r = {data, size, pos, 0, false, false, 0, 0};
    bool bad = false;
    while (n < total) {
        int32_t code = read_code(&r, width);
        if (code < 0) break;
        if ((uint32_t)code == clear) {
            width = min_size + 1;
            save = eoi + 1;
            prev = -1;
            continue;
        }
        if ((uint32_t)code == eoi) break;
        uint32_t len;
        uint8_t first;
        if (prev < 0) {
            if ((uint32_t)code > clear) {
                bad = true;
                break;
            }
            t->stack[0] = (uint8_t)code;
            len = 1;
            first = (uint8_t)code;
        } else {
            uint32_t c = (uint32_t)code;
            if (c > save || (c == save && save >= LZW_TABLE)) {
                bad = true;
                break;
            }
            uint32_t walk = c == save ? (uint32_t)prev : c;
            len = 0;
            while (walk > eoi) {  // entries; literals end the chain
                t->stack[LZW_TABLE - 1 - len++] = t->suffix[walk];
                walk = t->prefix[walk];
                if (len >= LZW_TABLE - 1) break;
            }
            t->stack[LZW_TABLE - 1 - len++] = (uint8_t)walk;
            first = (uint8_t)walk;
            // The string sits at the top of the stack, first byte lowest.
            for (uint32_t i = 0; i < len; i++) t->stack[i] = t->stack[LZW_TABLE - len + i];
            if (c == save) t->stack[len++] = first;
            if (save < LZW_TABLE) {
                t->prefix[save] = (uint16_t)prev;
                t->suffix[save] = first;
                save++;
            }
        }
        if (prev < 0 && save == (1u << width) && width < 12) width++;  // only for minimum size 1
        if (prev >= 0 && save == (1u << width) && width < 12) width++;
        prev = code;
        for (uint32_t i = 0; i < len && n < total; i++, n++) {
            uint8_t idx = t->stack[i];
            if (trans && idx == ti) continue;
            uint32_t row = interlace ? interlaced_row((uint32_t)(n / fw), fh) : (uint32_t)(n / fw);
            uint32_t col = (uint32_t)(n % fw);
            uint64_t x = (uint64_t)fx + col, y = (uint64_t)fy + row;
            if (x < W && y < H) canvas[y * W + x] = pal[idx];
        }
    }
    // Skip what is left of the image data (extra pixels are ignored).
    pos = r.pos;
    if (!r.ended) {
        pos += r.block_left;
        if (pos > size || !skip_sub_blocks(data, size, &pos)) r.eof = true;
    }
    if (bad || n < total || r.eof) {
        cur->done = true;
        return false;
    }
    cur->pos = pos;
    cur->index++;
    cur->delay_cs = gce.delay_cs;
    cur->disposal = gce.disposal;
    cur->x = cx;
    cur->y = cy;
    cur->w = cw;
    cur->h = ch;
    return true;
}
