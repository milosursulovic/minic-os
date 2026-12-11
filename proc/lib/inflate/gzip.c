// gzip (RFC 1952) and zlib (RFC 1950) around inflate(). The CRC-32 is
// computed four bits at a time from a 16-entry table of the reflected
// polynomial's remainders - const data, no global state to set up.

#include "gzip.h"
#include "inflate.h"

#define GZIP_FTEXT 1
#define GZIP_FHCRC 2
#define GZIP_FEXTRA 4
#define GZIP_FNAME 8
#define GZIP_FCOMMENT 16
#define GZIP_RESERVED 0xE0

static const uint32_t crc_nibble[16] = {
    0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu, 0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
    0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu, 0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu,
};

uint32_t crc32_update(uint32_t crc, const uint8_t* data, size_t len) {
    crc = ~crc;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        crc = (crc >> 4) ^ crc_nibble[crc & 15];
        crc = (crc >> 4) ^ crc_nibble[crc & 15];
    }
    return ~crc;
}

uint32_t adler32_update(uint32_t adler, const uint8_t* data, size_t len) {
    uint32_t a = adler & 0xFFFF;
    uint32_t b = adler >> 16;
    while (len > 0) {
        size_t n = len < 5552 ? len : 5552;  // the most bytes before b can overflow 32 bits
        len -= n;
        while (n-- > 0) {
            a += *data++;
            b += a;
        }
        a %= 65521;
        b %= 65521;
    }
    return (b << 16) | a;
}

static uint32_t rd32le(const uint8_t* p) {
    return (uint32_t) p[0] | ((uint32_t) p[1] << 8) | ((uint32_t) p[2] << 16) | ((uint32_t) p[3] << 24);
}

bool gzip_parse(const uint8_t* src, uint32_t len, gzip_member* out) {
    out->name[0] = 0;
    if (len < 18 || src[0] != 0x1F || src[1] != 0x8B || src[2] != 8 || (src[3] & GZIP_RESERVED)) {
        return false;
    }
    uint8_t flags = src[3];
    uint32_t end = len - 8;  // the header must end before the trailer
    uint32_t p = 10;
    if (flags & GZIP_FEXTRA) {
        if (p + 2 > end) {
            return false;
        }
        p += 2 + ((uint32_t) src[p] | ((uint32_t) src[p + 1] << 8));
        if (p > end) {
            return false;
        }
    }
    if (flags & GZIP_FNAME) {
        uint32_t k = 0;
        while (p < end && src[p] != 0) {
            if (k + 1 < sizeof(out->name)) {
                out->name[k++] = (char) src[p];
            }
            p++;
        }
        out->name[k] = 0;
        if (p++ >= end) {
            return false;
        }
    }
    if (flags & GZIP_FCOMMENT) {
        while (p < end && src[p] != 0) {
            p++;
        }
        if (p++ >= end) {
            return false;
        }
    }
    if (flags & GZIP_FHCRC) {
        if (p + 2 > end || (crc32_update(0, src, p) & 0xFFFF) != ((uint32_t) src[p] | ((uint32_t) src[p + 1] << 8))) {
            return false;
        }
        p += 2;
    }
    if (p > end) {
        return false;
    }
    out->data_offset = p;
    out->data_len = end - p;
    out->crc = rd32le(src + end);
    out->size = rd32le(src + end + 4);
    return true;
}

bool gzip_decode(const uint8_t* src, uint32_t len, uint8_t* dst, uint32_t cap, uint32_t* out_len) {
    gzip_member m;
    if (!gzip_parse(src, len, &m)) {
        return false;
    }
    uint32_t n = 0;
    if (!inflate(src + m.data_offset, m.data_len, dst, cap, &n) || n != m.size || crc32_update(0, dst, n) != m.crc) {
        return false;
    }
    *out_len = n;
    return true;
}

bool zlib_decode(const uint8_t* src, uint32_t len, uint8_t* dst, uint32_t cap, uint32_t* out_len) {
    if (len < 6) {
        return false;
    }
    uint8_t cmf = src[0];
    uint8_t flg = src[1];
    if ((cmf & 15) != 8 || (cmf >> 4) > 7 || (flg & 0x20) || (((uint32_t) cmf << 8) | flg) % 31 != 0) {
        return false;
    }
    uint32_t n = 0;
    if (!inflate(src + 2, len - 6, dst, cap, &n)) {
        return false;
    }
    const uint8_t* t = src + len - 4;
    uint32_t want = ((uint32_t) t[0] << 24) | ((uint32_t) t[1] << 16) | ((uint32_t) t[2] << 8) | t[3];
    if (adler32_update(1, dst, n) != want) {
        return false;
    }
    *out_len = n;
    return true;
}
