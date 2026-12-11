#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// The two wrappers around a DEFLATE stream (inflate.h): gzip (RFC 1952)
// and zlib (RFC 1950), with their checksums. Shared like the rest of
// proc/lib/: the Archive Manager opens .gz/.tar.gz with it, the browser
// decodes Content-Encoding: gzip / deflate.

// CRC-32 (reflected polynomial 0xEDB88320) of data, continuing from crc
// (start with 0).
uint32_t crc32_update(uint32_t crc, const uint8_t* data, size_t len);
// Adler-32 continuing from adler (start with 1).
uint32_t adler32_update(uint32_t adler, const uint8_t* data, size_t len);

typedef struct {
    uint32_t data_offset;  // where the DEFLATE stream starts
    uint32_t data_len;     // up to the 8-byte trailer
    uint32_t crc;          // the trailer's CRC-32 of the uncompressed data
    uint32_t size;         // the trailer's ISIZE: uncompressed size mod 2^32
    char name[64];         // FNAME (truncated), "" if absent
} gzip_member;

// Parses the header and trailer of a single-member gzip file. False if
// it isn't one (magic, method, reserved flags, truncated header).
bool gzip_parse(const uint8_t* src, uint32_t len, gzip_member* out);

// Decompresses a single-member gzip file into dst (cap bytes) and checks
// the trailer's CRC-32 and size. *out_len is the uncompressed length.
bool gzip_decode(const uint8_t* src, uint32_t len, uint8_t* dst, uint32_t cap, uint32_t* out_len);

// A zlib stream (2-byte header, DEFLATE, Adler-32). A preset dictionary
// (FDICT) is refused - nothing here could supply it.
bool zlib_decode(const uint8_t* src, uint32_t len, uint8_t* dst, uint32_t cap, uint32_t* out_len);

#pragma GCC visibility pop
