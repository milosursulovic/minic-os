#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// http:// and https:// URLs: parsing, formatting and resolving a
// reference against a base (RFC 3986 section 5.2 - links and Location
// headers). Portable like the rest of proc/lib/: the browser and the
// kernel's http_fetch() share it, and so does the host test.

#define URL_HOST_MAX 256
#define URL_PATH_MAX 2048

typedef struct {
    bool https;
    bool host_ipv6;            // host is an IPv6 literal (written in [] in a URL)
    char host[URL_HOST_MAX];   // lowercased, without the brackets
    uint16_t port;             // explicit, or 80 / 443
    char path[URL_PATH_MAX];   // "/path?query": never empty, no fragment,
                               // dot segments removed, unsafe bytes %-encoded
} url_t;

// An absolute http:// or https:// URL. Refuses other schemes, user:pass@,
// a bad port, an empty or malformed host, and anything that doesn't fit.
bool url_parse(const char* s, url_t* out);

// ref (absolute, //host..., /path, path, ?query, #fragment or "")
// resolved against base.
bool url_resolve(const url_t* base, const char* ref, url_t* out);

// "scheme://host[:port]/path" (the port only if not the scheme's default)
// into out; the length, or 0 if cap is too small.
size_t url_format(const url_t* u, char* out, size_t cap);

// The Host header's value: host[:port], an IPv6 literal in brackets.
size_t url_host_header(const url_t* u, char* out, size_t cap);

// An IPv6 literal ("fec0::2", "::ffff:1.2.3.4") into 16 bytes.
bool url_parse_ipv6(const char* s, uint8_t out[16]);
// A dotted-quad IPv4 address; the first octet in the top byte.
bool url_parse_ipv4(const char* s, uint32_t* out);

#pragma GCC visibility pop
