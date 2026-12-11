// HTTP/1.1 client-side message parsing (RFC 9112). Strict where a
// mistake would change what the body is (Content-Length, chunk sizes,
// transfer codings, header syntax), lenient only where RFC 9112 itself
// allows a recipient to be (bare LF line ends, a missing reason phrase).

#include "http.h"

#define CHUNK_LINE_MAX 4096        // a chunk-size line, extensions included
#define TRAILER_MAX (64 * 1024)    // all trailer lines together
#define LENGTH_MAX (1ull << 53)

enum {
    CH_SIZE,         // hex digits of the chunk size
    CH_EXT,          // after them: extensions up to the line end
    CH_DATA,
    CH_DATA_CR,      // the CRLF after a chunk's data
    CH_DATA_LF,
    CH_TRAILER,      // at the start of a trailer line (or the final empty line)
    CH_TRAILER_LINE, // inside a trailer line
    CH_END_LF,       // the CR of the final empty line was seen
};

static size_t str_len(const char* s) {
    size_t n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

static char lower(char c) {
    return c >= 'A' && c <= 'Z' ? (char) (c - 'A' + 'a') : c;
}

static bool same_ci(const char* a, size_t a_len, const char* b, size_t b_len) {
    if (a_len != b_len) {
        return false;
    }
    for (size_t i = 0; i < a_len; i++) {
        if (lower(a[i]) != lower(b[i])) {
            return false;
        }
    }
    return true;
}

static bool is_tchar(uint8_t c) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
        return true;
    }
    switch (c) {
    case '!': case '#': case '$': case '%': case '&': case '\'': case '*': case '+':
    case '-': case '.': case '^': case '_': case '`': case '|': case '~':
        return true;
    default:
        return false;
    }
}

static int hex_value(uint8_t c) {
    if (c >= '0' && c <= '9') {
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

static bool append(char* out, size_t cap, size_t* n, const char* s) {
    while (*s) {
        if (*n + 1 >= cap) {
            return false;
        }
        out[(*n)++] = *s++;
    }
    out[*n] = 0;
    return true;
}

size_t http_build_request(char* out, size_t cap, const char* method, const char* target, const char* host,
                          const char* extra) {
    size_t n = 0;
    if (cap == 0) {
        return 0;
    }
    out[0] = 0;
    bool ok = append(out, cap, &n, method) && append(out, cap, &n, " ") && append(out, cap, &n, target)
              && append(out, cap, &n, " HTTP/1.1\r\nHost: ") && append(out, cap, &n, host)
              && append(out, cap, &n, "\r\n") && (!extra || append(out, cap, &n, extra))
              && append(out, cap, &n, "\r\n");
    return ok ? n : 0;
}

size_t http_head_length(const uint8_t* buf, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (buf[i] != '\n') {
            continue;
        }
        if (i + 1 < len && buf[i + 1] == '\n') {
            return i + 2;
        }
        if (i + 2 < len && buf[i + 1] == '\r' && buf[i + 2] == '\n') {
            return i + 3;
        }
    }
    return 0;
}

// One line of buf starting at *pos: [start, end) without its CR LF / LF.
// False if no line end is left, or a CR appears anywhere but before LF.
static bool next_line(const uint8_t* buf, size_t len, size_t* pos, size_t* start, size_t* end) {
    size_t i = *pos;
    *start = i;
    while (i < len && buf[i] != '\n') {
        if (buf[i] == '\r' && !(i + 1 < len && buf[i + 1] == '\n')) {
            return false;
        }
        if (buf[i] == 0) {
            return false;
        }
        i++;
    }
    if (i >= len) {
        return false;
    }
    *end = i > *start && buf[i - 1] == '\r' ? i - 1 : i;
    *pos = i + 1;
    return true;
}

static void trim_value(const uint8_t* buf, size_t* start, size_t* end) {
    while (*start < *end && (buf[*start] == ' ' || buf[*start] == '\t')) {
        (*start)++;
    }
    while (*end > *start && (buf[*end - 1] == ' ' || buf[*end - 1] == '\t')) {
        (*end)--;
    }
}

bool http_parse_head(uint8_t* buf, size_t len, http_head* out) {
    out->field_count = 0;
    size_t pos = 0, s, e;
    if (!next_line(buf, len, &pos, &s, &e)) {
        return false;
    }
    // HTTP/1.x SP 3DIGIT [SP reason-phrase]
    const uint8_t* l = buf + s;
    size_t n = e - s;
    if (n < 12 || l[0] != 'H' || l[1] != 'T' || l[2] != 'T' || l[3] != 'P' || l[4] != '/' || l[5] != '1'
        || l[6] != '.' || l[7] < '0' || l[7] > '9' || l[8] != ' ') {
        return false;
    }
    for (int i = 9; i < 12; i++) {
        if (l[i] < '0' || l[i] > '9') {
            return false;
        }
    }
    if (n > 12 && l[12] != ' ') {
        return false;
    }
    out->minor = l[7] - '0';
    out->status = (l[9] - '0') * 100 + (l[10] - '0') * 10 + (l[11] - '0');
    if (out->status < 100) {
        return false;
    }
    out->reason = (const char*) l + (n > 12 ? 13 : 12);
    out->reason_len = n > 12 ? n - 13 : 0;

    for (;;) {
        if (!next_line(buf, len, &pos, &s, &e)) {
            return false;
        }
        if (s == e) {
            return pos == len;  // the empty line ends the block
        }
        if (buf[s] == ' ' || buf[s] == '\t') {
            // obs-fold: the previous field's value continues; the line
            // break becomes spaces.
            if (out->field_count == 0) {
                return false;
            }
            http_field* f = &out->fields[out->field_count - 1];
            size_t value_start = (size_t) ((const uint8_t*) f->value - buf);
            for (size_t k = value_start + f->value_len; k < s; k++) {
                buf[k] = ' ';
            }
            size_t vs = value_start, ve = e;
            trim_value(buf, &vs, &ve);
            f->value_len = ve - vs;
            continue;
        }
        size_t colon = s;
        while (colon < e && is_tchar(buf[colon])) {
            colon++;
        }
        if (colon == s || colon >= e || buf[colon] != ':' || out->field_count == HTTP_MAX_FIELDS) {
            return false;
        }
        size_t vs = colon + 1, ve = e;
        trim_value(buf, &vs, &ve);
        http_field* f = &out->fields[out->field_count++];
        f->name = (const char*) buf + s;
        f->name_len = colon - s;
        f->value = (const char*) buf + vs;
        f->value_len = ve - vs;
    }
}

const http_field* http_find(const http_head* h, const char* name) {
    size_t n = str_len(name);
    for (int i = 0; i < h->field_count; i++) {
        if (same_ci(h->fields[i].name, h->fields[i].name_len, name, n)) {
            return &h->fields[i];
        }
    }
    return NULL;
}

bool http_value_is(const http_field* f, const char* value) {
    return f && same_ci(f->value, f->value_len, value, str_len(value));
}

// Every element of every `name` field's comma-separated list, trimmed:
// callback per element; false stops with false.
typedef bool (*element_fn)(const char* s, size_t n, void* ctx);

static bool each_element(const http_head* h, const char* name, element_fn fn, void* ctx) {
    size_t name_len = str_len(name);
    for (int i = 0; i < h->field_count; i++) {
        const http_field* f = &h->fields[i];
        if (!same_ci(f->name, f->name_len, name, name_len)) {
            continue;
        }
        size_t k = 0;
        for (;;) {
            size_t start = k;
            while (k < f->value_len && f->value[k] != ',') {
                k++;
            }
            size_t a = start, b = k;
            while (a < b && (f->value[a] == ' ' || f->value[a] == '\t')) {
                a++;
            }
            while (b > a && (f->value[b - 1] == ' ' || f->value[b - 1] == '\t')) {
                b--;
            }
            if (!fn(f->value + a, b - a, ctx)) {
                return false;
            }
            if (k >= f->value_len) {
                break;
            }
            k++;
        }
    }
    return true;
}

typedef struct {
    int count;
    bool chunked_last;
} coding_state;

static bool coding_element(const char* s, size_t n, void* ctx) {
    coding_state* st = (coding_state*) ctx;
    if (n == 0) {
        return true;  // empty list elements are allowed and ignored
    }
    st->count++;
    st->chunked_last = same_ci(s, n, "chunked", 7);
    return true;
}

typedef struct {
    bool seen;
    uint64_t value;
} length_state;

static bool length_element(const char* s, size_t n, void* ctx) {
    length_state* st = (length_state*) ctx;
    if (n == 0) {
        return false;
    }
    uint64_t v = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9' || v > LENGTH_MAX / 10) {
            return false;
        }
        v = v * 10 + (uint64_t) (s[i] - '0');
    }
    if (v > LENGTH_MAX || (st->seen && v != st->value)) {
        return false;
    }
    st->seen = true;
    st->value = v;
    return true;
}

http_framing_error http_body_init(http_body* b, const http_head* h, bool head_request) {
    b->remaining = 0;
    b->state = CH_SIZE;
    b->line_len = 0;
    b->size_digits = 0;
    b->done = false;
    if (head_request || h->status / 100 == 1 || h->status == 204 || h->status == 304) {
        b->framing = HTTP_BODY_NONE;
        b->done = true;
        return HTTP_FRAMING_OK;
    }
    coding_state codings = {0, false};
    each_element(h, "Transfer-Encoding", coding_element, &codings);
    if (codings.count > 0 || http_find(h, "Transfer-Encoding")) {
        if (codings.count != 1 || !codings.chunked_last) {
            return HTTP_FRAMING_CODING;
        }
        b->framing = HTTP_BODY_CHUNKED;  // overrides any Content-Length (RFC 9112 6.3)
        return HTTP_FRAMING_OK;
    }
    length_state length = {false, 0};
    if (!each_element(h, "Content-Length", length_element, &length)) {
        return HTTP_FRAMING_BAD_LENGTH;
    }
    if (length.seen) {
        b->framing = HTTP_BODY_LENGTH;
        b->remaining = length.value;
        b->done = length.value == 0;
        return HTTP_FRAMING_OK;
    }
    b->framing = HTTP_BODY_CLOSE;
    return HTTP_FRAMING_OK;
}

static size_t copy_out(uint8_t* out, size_t* produced, const uint8_t* in, size_t n) {
    for (size_t i = 0; i < n; i++) {  // forward: out may be in, never ahead of it
        out[*produced + i] = in[i];
    }
    *produced += n;
    return n;
}

long http_body_feed(http_body* b, const uint8_t* in, size_t len, uint8_t* out, size_t* produced) {
    *produced = 0;
    if (b->done) {
        return 0;
    }
    if (b->framing == HTTP_BODY_CLOSE) {
        return (long) copy_out(out, produced, in, len);
    }
    if (b->framing == HTTP_BODY_LENGTH) {
        size_t n = len < b->remaining ? len : (size_t) b->remaining;
        copy_out(out, produced, in, n);
        b->remaining -= n;
        b->done = b->remaining == 0;
        return (long) n;
    }
    size_t i = 0;
    while (i < len && !b->done) {
        uint8_t c = in[i];
        switch (b->state) {
        case CH_SIZE: {
            int v = hex_value(c);
            if (v >= 0) {
                if (++b->size_digits > 12) {  // 2^48: far beyond any real chunk
                    return -1;
                }
                b->remaining = (b->remaining << 4) | (uint64_t) v;
                i++;
                break;
            }
            if (b->size_digits == 0) {
                return -1;
            }
            b->state = CH_EXT;
            b->line_len = 0;
            break;  // c is looked at again as part of the extension
        }
        case CH_EXT:
            i++;
            if (++b->line_len > CHUNK_LINE_MAX) {
                return -1;
            }
            if (c == '\n') {
                b->line_len = 0;
                b->size_digits = 0;
                b->state = b->remaining == 0 ? CH_TRAILER : CH_DATA;
            } else if (c != ';' && c != ' ' && c != '\t' && c != '\r' && b->line_len == 1) {
                return -1;  // something other than an extension right after the size
            }
            break;
        case CH_DATA: {
            size_t avail = len - i;
            size_t n = avail < b->remaining ? avail : (size_t) b->remaining;
            copy_out(out, produced, in + i, n);
            i += n;
            b->remaining -= n;
            if (b->remaining == 0) {
                b->state = CH_DATA_CR;
            }
            break;
        }
        case CH_DATA_CR:
            i++;
            if (c == '\r') {
                b->state = CH_DATA_LF;
            } else if (c == '\n') {
                b->state = CH_SIZE;
            } else {
                return -1;
            }
            break;
        case CH_DATA_LF:
            i++;
            if (c != '\n') {
                return -1;
            }
            b->state = CH_SIZE;
            break;
        case CH_TRAILER:
            i++;
            if (c == '\n') {
                b->done = true;
            } else if (c == '\r') {
                b->state = CH_END_LF;
            } else {
                b->state = CH_TRAILER_LINE;
            }
            if (++b->line_len > TRAILER_MAX) {
                return -1;
            }
            break;
        case CH_TRAILER_LINE:
            i++;
            if (++b->line_len > TRAILER_MAX) {
                return -1;
            }
            if (c == '\n') {
                b->state = CH_TRAILER;
            }
            break;
        case CH_END_LF:
            i++;
            if (c != '\n') {
                return -1;
            }
            b->done = true;
            break;
        }
    }
    return (long) i;
}

bool http_body_finish(http_body* b) {
    if (b->framing == HTTP_BODY_CLOSE) {
        b->done = true;
    }
    return b->done;
}
