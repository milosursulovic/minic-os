#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Real hand-written HTTP/1.1 request/response layer (RFC 7230) - built on
// top of kernel/net/tcp/tcp.h's tcp_stream_* and, for https://,
// kernel/net/tls/ktls.h (proc/lib/tls with full certificate validation). Replaces the
// old "hardcoded request string + first 4 response bytes == HTTP" checks
// shell/shell/commands/net.c's cmd_tcp/cmd_tlsfetch used before this item.

#include "../../../proc/lib/http/http.h"

#define HTTP_MAX_HEADERS 16

// One header field (proc/lib/http/http.h's): name/value point into the
// response buffer.
typedef http_field http_header_t;

typedef struct {
    int status_code;
    http_header_t headers[HTTP_MAX_HEADERS];  // the first 16 fields
    int header_count;
    const uint8_t* body;
    int body_len;
} http_response_t;

// Parses a complete HTTP response sitting in raw[0..raw_len) - all the
// server sent - with proc/lib/http: skips interim 1xx responses, frames the
// body by Content-Length / chunked / connection close and decodes it IN
// PLACE (out->body points into raw). False if the head is malformed or the
// body was cut short.
bool http_parse_response(uint8_t* raw, int raw_len, http_response_t* out);

// Real lookup, case-insensitive per RFC 7230 3.2 - returns NULL if absent.
const http_header_t* http_find_header(const http_response_t* resp, const char* name);

// Parses "http://host[:port]/path" or "https://host[:port]/path", resolves
// the host (literal IP or DNS), opens a real TCP or TLS connection
// (dispatched by scheme), sends a real GET request, reads until the peer
// closes, and parses the result into `out`. `response_buf`/`max_len` is
// the caller-owned scratch buffer `out`'s pointers end up pointing into -
// it must outlive `out`.
bool http_fetch(const char* url, uint8_t* response_buf, uint32_t max_len, http_response_t* out);
// Same; test_roots also trusts the test PKI (tlsfetch ... test) for https.
bool http_fetch_with_roots(const char* url, uint8_t* response_buf, uint32_t max_len, http_response_t* out,
                           bool test_roots);

// --- Server side ---

// Given a connection slot already returned by tcp_accept(), reads one real
// HTTP/1.1 request, real-parses its request line, and sends a real
// response: "/" -> 200 with a small live status body, anything else ->
// 404. Closes the connection itself either way. Returns false only on a
// genuine I/O failure (timeout/malformed request still get a real HTTP
// error response, not a dropped connection).
bool http_serve_request(int conn_slot);

#pragma GCC visibility pop
