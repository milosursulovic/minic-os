// One page load on the browser's network thread (loader.h). The socket is
// non-blocking and every wait is a short gt_socket_poll() slice, so Stop
// takes effect within a few ticks even in the middle of a TLS handshake.
// Everything big lives in mapped memory or in this file's statics - only
// the network thread runs this code, one load at a time.

#include "loader.h"
#include "../../gui_toolkit.h"
#include "../../lib/http/http.h"
#include "../../lib/http/url.h"
#include "../../lib/inflate/gzip.h"
#include "../../lib/inflate/inflate.h"
#include "../../lib/tls/tls.h"

void* memcpy(void* dst, const void* src, size_t n);

#define ROOTS_PATH "/ext2/certs/roots.der"
#define TEST_ROOTS_PATH "/ext2/certs/test-roots.der"
#define ROOTS_MAX (256 * 1024)
#define TEST_ROOTS_MAX (16 * 1024)
#define CONNECT_TICKS 3000   // a connect that hasn't finished by then fails
#define IDLE_TICKS 3000      // nor may the server go quiet for longer mid-response
#define POLL_SLICE 5         // ticks between looks at the cancel flag
#define RECV_CHUNK 16384
#define MAX_CODINGS 4

#define USER_AGENT "MiniC-OS-Browser/0.1"

static volatile uint64_t g_progress;
static bool g_want_test_roots;
static bool g_test_roots_loaded;
static cert_roots* g_roots;
static uint8_t* g_roots_buf;
static uint32_t g_roots_len;
static tls_conn* g_tls;

// The network thread's working set (one load at a time).
static url_t g_url;
static url_t g_next;
static http_head g_head;
static uint8_t g_chunk[RECV_CHUNK];
static char g_request[URL_PATH_MAX + URL_HOST_MAX + 512];
static char g_location[LOAD_URL_MAX];

// ---- text ----

static size_t text_len(const char* s) {
    size_t n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

static void text_append(char* out, size_t cap, const char* s) {
    size_t n = text_len(out);
    while (s && *s && n + 1 < cap) {
        out[n++] = *s++;
    }
    out[n] = 0;
}

static void text_append_n(char* out, size_t cap, const char* s, size_t len) {
    size_t n = text_len(out);
    for (size_t i = 0; i < len && n + 1 < cap; i++) {
        out[n++] = s[i];
    }
    out[n] = 0;
}

static void text_append_dec(char* out, size_t cap, uint64_t v) {
    char digits[21];
    int n = 0;
    do {
        digits[n++] = (char) ('0' + v % 10);
        v /= 10;
    } while (v);
    char text[21];
    for (int i = 0; i < n; i++) {
        text[i] = digits[n - 1 - i];
    }
    text[n] = 0;
    text_append(out, cap, text);
}

static bool same_ci(const char* a, size_t n, const char* b) {
    size_t i = 0;
    for (; i < n && b[i]; i++) {
        char x = a[i] >= 'A' && a[i] <= 'Z' ? (char) (a[i] + 32) : a[i];
        if (x != b[i]) {
            return false;
        }
    }
    return i == n && b[i] == 0;
}

static load_error fail(load_result* r, load_error e, const char* a, const char* b, const char* c) {
    r->detail[0] = 0;
    text_append(r->detail, sizeof(r->detail), a);
    text_append(r->detail, sizeof(r->detail), b);
    text_append(r->detail, sizeof(r->detail), c);
    return e;
}

const char* load_error_name(load_error e) {
    switch (e) {
    case LOAD_OK: return "ok";
    case LOAD_ERR_URL: return "url";
    case LOAD_ERR_DNS: return "dns";
    case LOAD_ERR_CONNECT: return "connect";
    case LOAD_ERR_TIMEOUT: return "timeout";
    case LOAD_ERR_TLS: return "tls";
    case LOAD_ERR_CERT: return "cert";
    case LOAD_ERR_PROTOCOL: return "protocol";
    case LOAD_ERR_TRUNCATED: return "truncated";
    case LOAD_ERR_TOO_LARGE: return "too-large";
    case LOAD_ERR_REDIRECTS: return "redirects";
    case LOAD_ERR_ENCODING: return "encoding";
    case LOAD_ERR_STOPPED: return "stopped";
    case LOAD_ERR_MEMORY: return "memory";
    case LOAD_ERR_ROOTS: return "roots";
    }
    return "?";
}

uint64_t loader_progress(void) {
    return g_progress;
}

void loader_use_test_roots(void) {
    g_want_test_roots = true;
}

// ---- memory ----

static void* map(size_t n) {
    return (void*) gt_mem_map(n == 0 ? 1 : n, GT_MEM_READ | GT_MEM_WRITE);
}

static void buffer_free(load_buffer* b) {
    if (b->cap) {
        gt_mem_unmap((uint64_t) b->p, b->cap);
    }
    b->p = NULL;
    b->len = 0;
    b->cap = 0;
}

// Room for need bytes in total (doubling, like a vector).
static bool buffer_reserve(load_buffer* b, size_t need) {
    if (need <= b->cap) {
        return true;
    }
    size_t cap = b->cap ? b->cap : 64 * 1024;
    while (cap < need) {
        cap *= 2;
    }
    uint8_t* p = (uint8_t*) map(cap);
    if (!p) {
        return false;
    }
    if (b->len) {
        memcpy(p, b->p, b->len);
    }
    size_t len = b->len;
    buffer_free(b);
    b->p = p;
    b->len = len;
    b->cap = cap;
    return true;
}

void load_result_free(load_result* r) {
    buffer_free(&r->head);
    buffer_free(&r->body);
}

// ---- trust anchors and the clock ----

static bool load_roots(void) {
    if (!g_roots) {
        g_roots = (cert_roots*) map(sizeof(cert_roots));
        g_roots_buf = (uint8_t*) map(ROOTS_MAX + TEST_ROOTS_MAX);
        if (!g_roots || !g_roots_buf) {
            return false;
        }
        cert_roots_init(g_roots);
        int n = gt_vfs_read(ROOTS_PATH, g_roots_buf, ROOTS_MAX);
        if (n <= 0 || !cert_roots_add(g_roots, g_roots_buf, (size_t) n)) {
            cert_roots_init(g_roots);
            return false;
        }
        g_roots_len = (uint32_t) n;
    }
    if (g_want_test_roots && !g_test_roots_loaded) {
        int n = gt_vfs_read(TEST_ROOTS_PATH, g_roots_buf + g_roots_len, TEST_ROOTS_MAX);
        if (n <= 0 || !cert_roots_add(g_roots, g_roots_buf + g_roots_len, (size_t) n)) {
            return false;
        }
        g_test_roots_loaded = true;
    }
    return g_roots->count > 0;
}

// The RTC keeps UTC.
bool loader_unix_now(int64_t* now) {
    uint8_t day, month, hour, minute, second;
    uint16_t year;
    if (!gt_get_date(&day, &month, &year) || !gt_get_time(&hour, &minute, &second)) {
        return false;
    }
    *now = gt_days_from_civil(year, month, day) * 86400 + hour * 3600 + minute * 60 + second;
    return true;
}

static bool random_bytes(uint8_t* buf, size_t len) {
    return gt_random(buf, (uint32_t) len);
}

// ---- the connection ----

typedef struct {
    int sock;
    bool tls;
    volatile bool* cancel;
    bool stopped;    // a wait ended because of the cancel flag
    bool timed_out;  // ... or because nothing happened in time
} conn;

// Waits for events on the socket: the revents, or 0 if cancelled or
// timed out (the flags say which).
static int wait_for(conn* c, uint16_t events, uint64_t timeout) {
    uint64_t start = gt_get_ticks();
    for (;;) {
        if (*c->cancel) {
            c->stopped = true;
            return 0;
        }
        gt_poll_entry e;
        e.handle = c->sock;
        e.events = events;
        e.revents = 0;
        int n = gt_socket_poll(&e, 1, POLL_SLICE);
        if (n < 0) {
            return GT_POLL_ERR;
        }
        if (n > 0 && e.revents) {
            return e.revents;
        }
        if (gt_get_ticks() - start >= timeout) {
            c->timed_out = true;
            return 0;
        }
    }
}

static int raw_send(void* ctx, const uint8_t* data, size_t len) {
    conn* c = (conn*) ctx;
    size_t done = 0;
    while (done < len) {
        size_t n = len - done > 0xFFFF ? 0xFFFF : len - done;
        int r = gt_socket_send(c->sock, data + done, (uint16_t) n);
        if (r > 0) {
            done += (size_t) r;
            continue;
        }
        if (r != GT_SOCKET_WOULD_BLOCK) {
            return -1;
        }
        int ev = wait_for(c, GT_POLL_OUT, IDLE_TICKS);
        if (!ev || (ev & (GT_POLL_ERR | GT_POLL_NVAL))) {
            return -1;
        }
    }
    return (int) len;
}

// > 0 bytes, 0 when the server closed, -1 on error, timeout or cancel.
static int raw_recv(void* ctx, uint8_t* buf, size_t len) {
    conn* c = (conn*) ctx;
    for (;;) {
        int r = gt_socket_receive(c->sock, buf, (uint32_t) len);
        if (r >= 0) {
            return r;
        }
        if (r != GT_SOCKET_WOULD_BLOCK && r != GT_SOCKET_TIMEOUT) {
            return -1;
        }
        int ev = wait_for(c, GT_POLL_IN, IDLE_TICKS);
        if (!ev || (ev & GT_POLL_NVAL)) {
            return -1;
        }
    }
}

static int conn_send(conn* c, const uint8_t* data, size_t len) {
    return c->tls ? tls_write(g_tls, data, len) : raw_send(c, data, len);
}

static int conn_recv(conn* c, uint8_t* buf, size_t len) {
    return c->tls ? tls_read(g_tls, buf, len) : raw_recv(c, buf, len);
}

static load_error wait_error(load_result* r, const conn* c, const char* what) {
    if (c->stopped) {
        return fail(r, LOAD_ERR_STOPPED, "Stopped.", NULL, NULL);
    }
    if (c->timed_out) {
        return fail(r, LOAD_ERR_TIMEOUT, "The server didn't answer in time (", what, ").");
    }
    return LOAD_OK;
}

// ---- one request ----

// Resolves, connects and (for https) runs the handshake.
static load_error open_connection(const url_t* u, load_result* r, conn* c) {
    uint64_t t0 = gt_get_ticks();
    uint32_t ip4 = 0;
    uint8_t ip6[16];
    bool v6 = false;
    if (u->host_ipv6) {
        v6 = url_parse_ipv6(u->host, ip6);
    } else if (url_parse_ipv4(u->host, &ip4) || gt_dns_resolve(u->host, &ip4)) {
        v6 = false;
    } else if (gt_dns_resolve6(u->host, ip6)) {
        v6 = true;
    } else {
        return fail(r, LOAD_ERR_DNS, "Can't find the server \"", u->host, "\".");
    }
    if (*c->cancel) {
        return fail(r, LOAD_ERR_STOPPED, "Stopped.", NULL, NULL);
    }

    c->sock = gt_socket_create(GT_SOCKET_STREAM);
    if (c->sock < 0) {
        return fail(r, LOAD_ERR_CONNECT, "No free socket for a new connection.", NULL, NULL);
    }
    gt_socket_set_nonblocking(c->sock, true);
    int rc = v6 ? gt_socket_connect6(c->sock, ip6, u->port) : gt_socket_connect_start(c->sock, ip4, u->port);
    if (rc == GT_SOCKET_WOULD_BLOCK) {
        int ev = wait_for(c, GT_POLL_OUT, CONNECT_TICKS);
        load_error e = wait_error(r, c, "connecting");
        if (e != LOAD_OK) {
            return e;
        }
        rc = ev & (GT_POLL_ERR | GT_POLL_HUP | GT_POLL_NVAL) ? -1 : 0;
    }
    if (rc != 0) {
        char port[8] = "";
        text_append_dec(port, sizeof(port), u->port);
        fail(r, LOAD_ERR_CONNECT, "Can't connect to \"", u->host, "\" on port ");
        text_append(r->detail, sizeof(r->detail), port);
        text_append(r->detail, sizeof(r->detail), ".");
        return LOAD_ERR_CONNECT;
    }

    uint64_t t1 = gt_get_ticks();
    r->ticks_connect += t1 - t0;
    if (!u->https) {
        return LOAD_OK;
    }
    if (!load_roots()) {
        return fail(r, LOAD_ERR_ROOTS, "Can't load the root certificates (", ROOTS_PATH, ").");
    }
    if (!g_tls) {
        g_tls = (tls_conn*) map(sizeof(tls_conn));
        if (!g_tls) {
            return fail(r, LOAD_ERR_MEMORY, "Out of memory.", NULL, NULL);
        }
    }
    tls_config cfg;
    cfg.send = raw_send;
    cfg.recv = raw_recv;
    cfg.io_ctx = c;
    cfg.random = random_bytes;
    cfg.roots = g_roots;
    cfg.host = u->host;
    cfg.max_version = TLS_VERSION_13;
    if (!loader_unix_now(&cfg.now)) {
        return fail(r, LOAD_ERR_TLS, "No wall clock to check certificates against.", NULL, NULL);
    }
    if (!tls_connect(g_tls, &cfg)) {
        load_error e = wait_error(r, c, "secure connection");
        if (e != LOAD_OK) {
            return e;
        }
        if (g_tls->error == TLS_ERR_CERTIFICATE) {
            return fail(r, LOAD_ERR_CERT, "The server's certificate isn't trusted: ",
                        cert_error_string(g_tls->cert_error), ".");
        }
        if (g_tls->error == TLS_ERR_ALERT) {
            char code[8] = "";
            text_append_dec(code, sizeof(code), g_tls->alert_code);
            return fail(r, LOAD_ERR_TLS, "The server refused the secure connection (TLS alert ", code, ").");
        }
        return fail(r, LOAD_ERR_TLS, "Secure connection failed: ", tls_error_string(g_tls->error), ".");
    }
    c->tls = true;
    r->ticks_tls += gt_get_ticks() - t1;
    r->tls_version = g_tls->version;
    r->tls_suite = g_tls->suite;
    return LOAD_OK;
}

static void close_connection(conn* c) {
    if (c->tls) {
        tls_close(g_tls);
        c->tls = false;
    }
    if (c->sock >= 0) {
        gt_socket_close(c->sock);
        c->sock = -1;
    }
}

static bool is_redirect(int status) {
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

// Reads one response: its final (non-1xx) header block into r->head,
// g_head parsed from it, its body with the transfer coding undone into
// r->body.
static load_error read_response(load_result* r, conn* c) {
    if (!buffer_reserve(&r->head, HTTP_HEAD_MAX)) {
        return fail(r, LOAD_ERR_MEMORY, "Out of memory.", NULL, NULL);
    }
    r->head.len = 0;
    r->body.len = 0;
    bool head_done = false;
    bool finished = false;
    http_body body;
    uint64_t sent = gt_get_ticks();
    bool first = true;
    while (!finished) {
        int n = conn_recv(c, g_chunk, sizeof(g_chunk));
        if (first) {
            r->ticks_wait += gt_get_ticks() - sent;
            first = false;
        }
        if (n < 0) {
            load_error e = wait_error(r, c, "reading the response");
            if (e != LOAD_OK) {
                return e;
            }
            if (c->tls) {
                return fail(r, LOAD_ERR_TLS, "Secure connection failed: ", tls_error_string(g_tls->error), ".");
            }
            return fail(r, LOAD_ERR_TRUNCATED, "The connection failed while reading the response.", NULL, NULL);
        }
        if (n == 0) {
            if (!head_done) {
                return r->head.len == 0
                           ? fail(r, LOAD_ERR_PROTOCOL, "The server closed the connection without a response.", NULL,
                                  NULL)
                           : fail(r, LOAD_ERR_TRUNCATED, "The connection closed in the middle of the header block.",
                                  NULL, NULL);
            }
            if (!http_body_finish(&body)) {
                return fail(r, LOAD_ERR_TRUNCATED, "The connection closed before the whole body arrived.", NULL,
                            NULL);
            }
            break;
        }
        size_t off = 0;
        while (off < (size_t) n && !finished) {
            if (!head_done) {
                size_t room = r->head.cap - r->head.len;
                size_t take = (size_t) n - off < room ? (size_t) n - off : room;
                memcpy(r->head.p + r->head.len, g_chunk + off, take);
                r->head.len += take;
                off += take;
                size_t head_len = http_head_length(r->head.p, r->head.len);
                if (head_len == 0) {
                    if (r->head.len >= HTTP_HEAD_MAX) {
                        return fail(r, LOAD_ERR_TOO_LARGE, "The response's header block is too long.", NULL, NULL);
                    }
                    continue;
                }
                off -= r->head.len - head_len;  // what follows the block is looked at again
                r->head.len = head_len;
                if (!http_parse_head(r->head.p, head_len, &g_head)) {
                    return fail(r, LOAD_ERR_PROTOCOL, "The server sent a malformed header block.", NULL, NULL);
                }
                if (g_head.status / 100 == 1 && g_head.status != 101) {
                    r->head.len = 0;  // an interim response: the real one follows
                    continue;
                }
                http_framing_error fe = http_body_init(&body, &g_head, false);
                if (fe == HTTP_FRAMING_BAD_LENGTH) {
                    return fail(r, LOAD_ERR_PROTOCOL, "The server sent an invalid Content-Length.", NULL, NULL);
                }
                if (fe == HTTP_FRAMING_CODING) {
                    return fail(r, LOAD_ERR_PROTOCOL, "The server used a transfer coding the browser doesn't know.",
                                NULL, NULL);
                }
                head_done = true;
                r->status = g_head.status;
                finished = body.done;
            } else {
                size_t avail = (size_t) n - off;
                if (r->body.len + avail > LOAD_BODY_MAX) {
                    return fail(r, LOAD_ERR_TOO_LARGE, "The response is larger than 64 MB.", NULL, NULL);
                }
                if (!buffer_reserve(&r->body, r->body.len + avail)) {
                    return fail(r, LOAD_ERR_MEMORY, "Out of memory.", NULL, NULL);
                }
                size_t produced = 0;
                long used = http_body_feed(&body, g_chunk + off, avail, r->body.p + r->body.len, &produced);
                if (used < 0) {
                    return fail(r, LOAD_ERR_PROTOCOL, "The server sent malformed chunked data.", NULL, NULL);
                }
                r->body.len += produced;
                off += (size_t) used;
                g_progress = r->body.len;
                finished = body.done;
            }
        }
    }
    return LOAD_OK;
}

static load_error fetch_once(const url_t* u, load_result* r, volatile bool* cancel, bool* redirect) {
    *redirect = false;
    conn c;
    c.sock = -1;
    c.tls = false;
    c.cancel = cancel;
    c.stopped = false;
    c.timed_out = false;
    load_error e = open_connection(u, r, &c);
    if (e == LOAD_OK) {
        char host[URL_HOST_MAX + 8];
        size_t n = url_host_header(u, host, sizeof(host)) ? http_build_request(
                       g_request, sizeof(g_request), "GET", u->path, host,
                       "User-Agent: " USER_AGENT "\r\nAccept: */*\r\nAccept-Encoding: gzip, deflate\r\n"
                       "Connection: close\r\n")
                                                          : 0;
        if (n == 0) {
            e = fail(r, LOAD_ERR_URL, "The address is too long.", NULL, NULL);
        } else if (conn_send(&c, (const uint8_t*) g_request, n) < 0) {
            e = wait_error(r, &c, "sending the request");
            if (e == LOAD_OK) {
                e = fail(r, LOAD_ERR_CONNECT, "The connection failed while sending the request.", NULL, NULL);
            }
        } else {
            e = read_response(r, &c);
        }
    }
    close_connection(&c);
    if (e != LOAD_OK) {
        return e;
    }
    const http_field* loc = http_find(&g_head, "Location");
    if (is_redirect(r->status) && loc) {
        if (loc->value_len + 1 > sizeof(g_location)) {
            return fail(r, LOAD_ERR_URL, "The server redirected to an address that is too long.", NULL, NULL);
        }
        memcpy(g_location, loc->value, loc->value_len);
        g_location[loc->value_len] = 0;
        *redirect = true;
    }
    return LOAD_OK;
}

// ---- content coding ----

// Replaces r->body with its decoding under one coding.
static load_error decode_one(load_result* r, const char* coding, size_t coding_len) {
    if (coding_len == 0 || same_ci(coding, coding_len, "identity") || r->body.len == 0) {
        return LOAD_OK;
    }
    if (r->body.len > 0xFFFFFFFFu) {
        return fail(r, LOAD_ERR_TOO_LARGE, "The response is too large.", NULL, NULL);
    }
    uint32_t len = (uint32_t) r->body.len;
    load_buffer out = {NULL, 0, 0};
    if (same_ci(coding, coding_len, "gzip") || same_ci(coding, coding_len, "x-gzip")) {
        gzip_member m;
        if (!gzip_parse(r->body.p, len, &m)) {
            return fail(r, LOAD_ERR_ENCODING, "The server sent corrupt gzip data.", NULL, NULL);
        }
        if (m.size > LOAD_BODY_MAX) {
            return fail(r, LOAD_ERR_TOO_LARGE, "The response is larger than 64 MB.", NULL, NULL);
        }
        uint32_t got = 0;
        if (!buffer_reserve(&out, (size_t) m.size + 1)) {
            return fail(r, LOAD_ERR_MEMORY, "Out of memory.", NULL, NULL);
        }
        if (!gzip_decode(r->body.p, len, out.p, m.size, &got)) {
            buffer_free(&out);
            return fail(r, LOAD_ERR_ENCODING, "The server sent corrupt gzip data.", NULL, NULL);
        }
        out.len = got;
    } else if (same_ci(coding, coding_len, "deflate")) {
        // zlib-wrapped as RFC 9110 says, or raw DEFLATE as some servers
        // send it. No size up front: grow until it fits.
        size_t cap = (size_t) len * 4 < 65536 ? 65536 : (size_t) len * 4;
        for (;;) {
            if (!buffer_reserve(&out, cap)) {
                return fail(r, LOAD_ERR_MEMORY, "Out of memory.", NULL, NULL);
            }
            uint32_t got = 0;
            uint32_t room = (uint32_t) (cap > LOAD_BODY_MAX ? LOAD_BODY_MAX : cap);
            if (zlib_decode(r->body.p, len, out.p, room, &got) || inflate(r->body.p, len, out.p, room, &got)) {
                out.len = got;
                break;
            }
            if (cap >= LOAD_BODY_MAX) {
                buffer_free(&out);
                return fail(r, LOAD_ERR_ENCODING, "The server sent corrupt deflate data.", NULL, NULL);
            }
            cap *= 2;
        }
    } else {
        char name[32] = "";
        text_append_n(name, sizeof(name), coding, coding_len);
        return fail(r, LOAD_ERR_ENCODING, "The server used a content coding the browser doesn't know: ", name, ".");
    }
    buffer_free(&r->body);
    r->body = out;
    return LOAD_OK;
}

// Content-Encoding lists the codings in the order they were applied:
// undo them last to first.
static load_error decode_content(load_result* r) {
    const char* coding[MAX_CODINGS];
    size_t coding_len[MAX_CODINGS];
    int count = 0;
    for (int i = 0; i < g_head.field_count; i++) {
        const http_field* f = &g_head.fields[i];
        if (!same_ci(f->name, f->name_len, "content-encoding")) {
            continue;
        }
        size_t k = 0;
        while (k <= f->value_len) {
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
            if (b > a) {
                if (count == MAX_CODINGS) {
                    return fail(r, LOAD_ERR_ENCODING, "The server applied too many content codings.", NULL, NULL);
                }
                coding[count] = f->value + a;
                coding_len[count++] = b - a;
            }
            k++;
        }
    }
    for (int i = count - 1; i >= 0; i--) {
        load_error e = decode_one(r, coding[i], coding_len[i]);
        if (e != LOAD_OK) {
            return e;
        }
    }
    return LOAD_OK;
}

// ---- the whole load ----

void loader_run(const char* url, load_result* r, volatile bool* cancel) {
    uint64_t start = gt_get_ticks();
    g_progress = 0;
    r->error = LOAD_OK;
    r->detail[0] = 0;
    r->status = 0;
    r->redirects = 0;
    r->https = false;
    r->tls_version = 0;
    r->tls_suite = 0;
    r->wire_body_len = 0;
    r->ticks_connect = 0;
    r->ticks_tls = 0;
    r->ticks_wait = 0;
    r->url[0] = 0;
    text_append(r->url, sizeof(r->url), url);

    load_error e;
    if (!url_parse(url, &g_url)) {
        e = fail(r, LOAD_ERR_URL, "Not an address the browser can open (only http:// and https://).", NULL, NULL);
    } else {
        for (;;) {
            url_format(&g_url, r->url, sizeof(r->url));
            r->https = g_url.https;
            r->tls_version = 0;
            r->tls_suite = 0;
            bool redirect = false;
            e = fetch_once(&g_url, r, cancel, &redirect);
            if (e != LOAD_OK || !redirect) {
                break;
            }
            if (r->redirects == LOAD_MAX_REDIRECTS) {
                e = fail(r, LOAD_ERR_REDIRECTS, "Too many redirects - the server keeps sending the browser elsewhere.",
                         NULL, NULL);
                break;
            }
            if (!url_resolve(&g_url, g_location, &g_next)) {
                e = fail(r, LOAD_ERR_URL, "The server redirected to an address the browser can't open: ", g_location,
                         NULL);
                break;
            }
            g_url = g_next;
            r->redirects++;
        }
    }
    if (e == LOAD_OK) {
        r->wire_body_len = r->body.len;
        e = decode_content(r);
    }
    r->error = e;
    r->ticks = gt_get_ticks() - start;
}
