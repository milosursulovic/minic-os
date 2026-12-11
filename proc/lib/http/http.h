#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// HTTP/1.1 messages on the client side (RFC 9112): building a request,
// parsing a response's header block, and the body framing - Content-Length,
// chunked, or up to the end of the connection - decoded incrementally as
// bytes arrive. No I/O and no allocation: the caller owns every buffer.
// The browser and the kernel's http_fetch() share it.

#define HTTP_MAX_FIELDS 100
#define HTTP_HEAD_MAX (64 * 1024)  // a longer header block is refused

typedef struct {
    const char* name;
    size_t name_len;
    const char* value;  // without surrounding whitespace
    size_t value_len;
} http_field;

typedef struct {
    int minor;  // HTTP/1.<minor>
    int status;
    const char* reason;
    size_t reason_len;
    http_field fields[HTTP_MAX_FIELDS];
    int field_count;
} http_head;

// "METHOD target HTTP/1.1\r\nHost: host\r\n" + extra (complete lines,
// may be NULL) + "\r\n". The length, or 0 if it doesn't fit in cap.
size_t http_build_request(char* out, size_t cap, const char* method, const char* target, const char* host,
                          const char* extra);

// The length of the header block at the start of buf - status line
// through the empty line, CRLF or bare LF line ends - or 0 if its end
// hasn't arrived yet.
size_t http_head_length(const uint8_t* buf, size_t len);

// Parses a complete header block (buf[0..len), as http_head_length()
// measured it). Field pointers point into buf; an obsolete line fold is
// replaced by spaces in place (RFC 9112 5.2). False if malformed.
bool http_parse_head(uint8_t* buf, size_t len, http_head* out);

// The first field called name (case-insensitive), or NULL.
const http_field* http_find(const http_head* h, const char* name);
// Case-insensitive comparison of a field's whole value.
bool http_value_is(const http_field* f, const char* value);

typedef enum {
    HTTP_BODY_NONE,     // HEAD, 1xx, 204, 304
    HTTP_BODY_LENGTH,   // Content-Length
    HTTP_BODY_CHUNKED,  // Transfer-Encoding: chunked
    HTTP_BODY_CLOSE,    // until the server closes the connection
} http_framing;

typedef enum {
    HTTP_FRAMING_OK,
    HTTP_FRAMING_BAD_LENGTH,  // malformed or conflicting Content-Length
    HTTP_FRAMING_CODING,      // a transfer coding other than chunked
} http_framing_error;

typedef struct {
    http_framing framing;
    uint64_t remaining;   // LENGTH: body bytes left; CHUNKED: of this chunk
    int state;            // the chunked decoder's position
    uint32_t line_len;    // chunk-size line / trailer bytes seen, bounded
    int size_digits;
    bool done;            // the whole body has been read
} http_body;

// Picks the framing for a response to a request with this method (RFC
// 9112 6.3).
http_framing_error http_body_init(http_body* b, const http_head* h, bool head_request);

// Decodes in[0..len): the body's bytes go to out (out may be in itself -
// it never runs ahead of the input). Returns the input consumed - less
// than len once the body ends (b->done) - and the bytes written in
// *produced, or -1 on malformed chunked framing.
long http_body_feed(http_body* b, const uint8_t* in, size_t len, uint8_t* out, size_t* produced);

// The server closed the connection: true if that ends the body properly
// (read-until-close, or the body was already complete).
bool http_body_finish(http_body* b);

#pragma GCC visibility pop
