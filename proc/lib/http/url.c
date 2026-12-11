// http(s) URLs (RFC 3986). Only what a browser needs from them: the
// scheme, host, port and the request target, plus reference resolution
// for links and redirects. Fragments are dropped (they never go on the
// wire), user:pass@ is refused (a phishing staple, and nothing here
// would send it), and bytes that can't appear raw in a request line are
// %-encoded.

#include "url.h"

typedef struct {
    char* p;
    size_t cap;
    size_t n;
    bool overflow;
} sbuf;

static void put(sbuf* b, char c) {
    if (b->n + 1 >= b->cap) {
        b->overflow = true;
        return;
    }
    b->p[b->n++] = c;
    b->p[b->n] = 0;
}

static void put_n(sbuf* b, const char* s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        put(b, s[i]);
    }
}

static void put_str(sbuf* b, const char* s) {
    while (*s) {
        put(b, *s++);
    }
}

static void put_dec(sbuf* b, uint32_t v) {
    char digits[10];
    int n = 0;
    do {
        digits[n++] = (char) ('0' + v % 10);
        v /= 10;
    } while (v);
    while (n) {
        put(b, digits[--n]);
    }
}

static bool is_alpha(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static bool is_digit(char c) {
    return c >= '0' && c <= '9';
}

static int hex_value(char c) {
    if (is_digit(c)) {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

static char lower(char c) {
    return c >= 'A' && c <= 'Z' ? (char) (c - 'A' + 'a') : c;
}

static size_t str_len(const char* s) {
    size_t n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

// Leading and trailing spaces and control characters (pasted URLs).
static void trim(const char** s, size_t* n) {
    while (*n > 0 && (uint8_t) (*s)[0] <= 0x20) {
        (*s)++;
        (*n)--;
    }
    while (*n > 0 && (uint8_t) (*s)[*n - 1] <= 0x20) {
        (*n)--;
    }
}

static bool prefix_ci(const char* s, size_t n, const char* prefix) {
    size_t i = 0;
    for (; prefix[i]; i++) {
        if (i >= n || lower(s[i]) != prefix[i]) {
            return false;
        }
    }
    return true;
}

// A byte that can't go raw into a request target.
static void put_escaped(sbuf* b, char c) {
    uint8_t u = (uint8_t) c;
    if (u <= 0x20 || u >= 0x7F || c == '"' || c == '<' || c == '>' || c == '`' || c == '{' || c == '}') {
        static const char hex[] = "0123456789ABCDEF";
        put(b, '%');
        put(b, hex[u >> 4]);
        put(b, hex[u & 15]);
    } else {
        put(b, c);
    }
}

// An absolute path (starts with '/') with "." and ".." segments removed
// (RFC 3986 5.2.4), escaped, appended to b.
static void put_path(sbuf* b, const char* path, size_t n) {
    size_t start = b->n;
    size_t i = 1;  // past the leading '/'
    for (;;) {
        size_t end = i;
        while (end < n && path[end] != '/') {
            end++;
        }
        size_t len = end - i;
        bool last = end >= n;
        bool dot = len == 1 && path[i] == '.';
        bool dotdot = len == 2 && path[i] == '.' && path[i + 1] == '.';
        if (dotdot) {
            while (b->n > start && b->p[b->n - 1] != '/') {
                b->n--;
            }
            if (b->n > start) {
                b->n--;
            }
            b->p[b->n] = 0;
        }
        if (dot || dotdot) {
            if (last) {
                put(b, '/');
            }
        } else {
            put(b, '/');
            for (size_t k = i; k < end; k++) {
                put_escaped(b, path[k]);
            }
        }
        if (last) {
            break;
        }
        i = end + 1;
    }
    if (b->n == start) {
        put(b, '/');
    }
}

bool url_parse_ipv4(const char* s, uint32_t* out) {
    uint32_t value = 0;
    for (int part = 0; part < 4; part++) {
        if (!is_digit(*s) || (s[0] == '0' && is_digit(s[1]))) {
            return false;  // no leading zeros: "010" is octal to some parsers
        }
        uint32_t octet = 0;
        int digits = 0;
        while (is_digit(*s) && digits < 3) {
            octet = octet * 10 + (uint32_t) (*s++ - '0');
            digits++;
        }
        if (octet > 255 || is_digit(*s)) {
            return false;
        }
        value = (value << 8) | octet;
        if (part < 3 && *s++ != '.') {
            return false;
        }
    }
    *out = value;
    return *s == 0;
}

bool url_parse_ipv6(const char* s, uint8_t out[16]) {
    uint16_t words[8];
    int n = 0;
    int gap = -1;
    const char* p = s;
    if (p[0] == ':') {
        if (p[1] != ':') {
            return false;
        }
        gap = 0;
        p += 2;
    }
    while (*p) {
        int digits = 0;
        uint32_t v = 0;
        while (digits < 5 && hex_value(p[digits]) >= 0) {
            v = (v << 4) | (uint32_t) hex_value(p[digits]);
            digits++;
        }
        if (p[digits] == '.') {  // an embedded IPv4 address ends it
            uint32_t ip;
            if (n > 6 || !url_parse_ipv4(p, &ip)) {
                return false;
            }
            words[n++] = (uint16_t) (ip >> 16);
            words[n++] = (uint16_t) ip;
            break;
        }
        if (digits == 0 || digits > 4 || n == 8) {
            return false;
        }
        words[n++] = (uint16_t) v;
        p += digits;
        if (*p == ':') {
            p++;
            if (*p == ':') {
                if (gap >= 0) {
                    return false;
                }
                gap = n;
                p++;
            } else if (*p == 0) {
                return false;
            }
        } else if (*p) {
            return false;
        }
    }
    if (gap < 0 ? n != 8 : n > 7) {
        return false;
    }
    int fill = 8 - n;
    int k = 0;
    for (int i = 0; i < n; i++) {
        if (i == gap) {
            for (int z = 0; z < fill; z++) {
                out[k++] = 0;
                out[k++] = 0;
            }
        }
        out[k++] = (uint8_t) (words[i] >> 8);
        out[k++] = (uint8_t) words[i];
    }
    while (k < 16) {  // "::" at the very end
        out[k++] = 0;
    }
    return true;
}

static bool parse_n(const char* s, size_t n, url_t* out) {
    trim(&s, &n);
    size_t i;
    if (prefix_ci(s, n, "http://")) {
        out->https = false;
        i = 7;
    } else if (prefix_ci(s, n, "https://")) {
        out->https = true;
        i = 8;
    } else {
        return false;
    }
    size_t auth = i;
    while (i < n && s[i] != '/' && s[i] != '?' && s[i] != '#') {
        if (s[i] == '@' || s[i] == '\\') {
            return false;
        }
        i++;
    }
    size_t auth_end = i;

    // host
    size_t h = auth;
    size_t host_len = 0;
    out->host_ipv6 = false;
    if (h < auth_end && s[h] == '[') {
        h++;
        while (h < auth_end && s[h] != ']') {
            if (host_len + 1 >= 46) {  // longest IPv6 text form
                return false;
            }
            out->host[host_len++] = lower(s[h++]);
        }
        out->host[host_len] = 0;
        if (h >= auth_end) {
            return false;
        }
        h++;
        uint8_t addr[16];
        if (!url_parse_ipv6(out->host, addr)) {
            return false;
        }
        out->host_ipv6 = true;
    } else {
        while (h < auth_end && s[h] != ':') {
            char c = lower(s[h]);
            if (!(is_alpha(c) || is_digit(c) || c == '-' || c == '.' || c == '_') || host_len + 1 >= 254) {
                return false;
            }
            out->host[host_len++] = c;
            h++;
        }
        out->host[host_len] = 0;
        if (host_len == 0) {
            return false;
        }
    }

    // port
    out->port = out->https ? 443 : 80;
    if (h < auth_end) {
        if (s[h] != ':') {
            return false;
        }
        h++;
        if (h < auth_end) {
            uint32_t port = 0;
            while (h < auth_end) {
                if (!is_digit(s[h]) || port > 65535) {
                    return false;
                }
                port = port * 10 + (uint32_t) (s[h++] - '0');
            }
            if (port == 0 || port > 65535) {
                return false;
            }
            out->port = (uint16_t) port;
        }
    }

    // path and query, up to the fragment
    size_t end = i;
    while (end < n && s[end] != '#') {
        end++;
    }
    size_t q = i;
    while (q < end && s[q] != '?') {
        q++;
    }
    sbuf b = {out->path, sizeof(out->path), 0, false};
    out->path[0] = 0;
    if (q == i) {
        put(&b, '/');
    } else {
        put_path(&b, s + i, q - i);
    }
    for (size_t k = q; k < end; k++) {
        put_escaped(&b, s[k]);
    }
    return !b.overflow;
}

bool url_parse(const char* s, url_t* out) {
    return parse_n(s, str_len(s), out);
}

// host[:port] - the port only if not the scheme's default.
static void put_host(sbuf* b, const url_t* u) {
    if (u->host_ipv6) {
        put(b, '[');
    }
    put_str(b, u->host);
    if (u->host_ipv6) {
        put(b, ']');
    }
    if (u->port != (u->https ? 443 : 80)) {
        put(b, ':');
        put_dec(b, u->port);
    }
}

static void put_origin(sbuf* b, const url_t* u) {
    put_str(b, u->https ? "https://" : "http://");
    put_host(b, u);
}

size_t url_format(const url_t* u, char* out, size_t cap) {
    sbuf b = {out, cap, 0, false};
    if (cap) {
        out[0] = 0;
    }
    put_origin(&b, u);
    put_str(&b, u->path);
    return b.overflow ? 0 : b.n;
}

size_t url_host_header(const url_t* u, char* out, size_t cap) {
    sbuf b = {out, cap, 0, false};
    if (cap) {
        out[0] = 0;
    }
    put_host(&b, u);
    return b.overflow ? 0 : b.n;
}

bool url_resolve(const url_t* base, const char* ref, url_t* out) {
    size_t n = str_len(ref);
    trim(&ref, &n);

    // A scheme: ALPHA *( ALPHA / DIGIT / "+" / "-" / "." ) ":"
    size_t k = 0;
    if (n > 0 && is_alpha(ref[0])) {
        while (k < n && (is_alpha(ref[k]) || is_digit(ref[k]) || ref[k] == '+' || ref[k] == '-' || ref[k] == '.')) {
            k++;
        }
        if (k < n && ref[k] == ':') {
            return parse_n(ref, n, out);  // absolute (only http/https parse)
        }
    }

    char text[8 + URL_HOST_MAX + 8 + URL_PATH_MAX * 2];
    sbuf b = {text, sizeof(text), 0, false};
    text[0] = 0;
    if (n >= 2 && ref[0] == '/' && ref[1] == '/') {
        put_str(&b, base->https ? "https:" : "http:");
        put_n(&b, ref, n);
    } else {
        put_origin(&b, base);
        size_t base_q = 0;
        while (base->path[base_q] && base->path[base_q] != '?') {
            base_q++;
        }
        if (n == 0 || ref[0] == '#') {
            put_str(&b, base->path);
        } else if (ref[0] == '?') {
            put_n(&b, base->path, base_q);
            put_n(&b, ref, n);
        } else if (ref[0] == '/') {
            put_n(&b, ref, n);
        } else {
            size_t dir = base_q;
            while (dir > 0 && base->path[dir - 1] != '/') {
                dir--;
            }
            put_n(&b, base->path, dir);
            put_n(&b, ref, n);
        }
    }
    return !b.overflow && parse_n(text, b.n, out);
}
