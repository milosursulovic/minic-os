// proc/lib/http (URLs, HTTP/1.1 response parsing and body framing) and
// proc/lib/inflate/gzip.c on the host, under ASan/UBSan: RFC 3986's own
// resolution examples, header and chunked edge cases fed whole and byte
// by byte, and gzip/zlib files made by Python (make_vectors.py).
//
// usage: http_host_test <vector dir>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "proc/lib/http/http.h"
#include "proc/lib/http/url.h"
#include "proc/lib/inflate/gzip.h"

static int g_failures;
static int g_checks;

#define CHECK(cond, ...)                          \
    do {                                          \
        g_checks++;                               \
        if (!(cond)) {                            \
            g_failures++;                         \
            printf("FAIL %s:%d: ", __FILE__, __LINE__); \
            printf(__VA_ARGS__);                  \
            printf("\n");                         \
        }                                         \
    } while (0)

// ---- URLs ----

static void parse_ok(const char* s, int https, const char* host, int port, const char* path) {
    url_t u;
    bool ok = url_parse(s, &u);
    CHECK(ok, "parse %s", s);
    if (!ok) {
        return;
    }
    CHECK(u.https == https && strcmp(u.host, host) == 0 && u.port == port && strcmp(u.path, path) == 0,
          "parse %s -> https=%d host=%s port=%d path=%s", s, u.https, u.host, u.port, u.path);
}

static void parse_bad(const char* s) {
    url_t u;
    CHECK(!url_parse(s, &u), "parse %s should fail", s);
}

static void resolve(const char* base_s, const char* ref, const char* want) {
    url_t base, out;
    CHECK(url_parse(base_s, &base), "base %s", base_s);
    bool ok = url_resolve(&base, ref, &out);
    if (!want) {
        CHECK(!ok, "resolve '%s' should fail", ref);
        return;
    }
    char text[4096];
    CHECK(ok && url_format(&out, text, sizeof(text)) > 0 && strcmp(text, want) == 0, "resolve '%s' -> %s, want %s",
          ref, ok ? text : "(failed)", want);
}

static void test_urls(void) {
    parse_ok("http://Example.COM", 0, "example.com", 80, "/");
    parse_ok("https://example.com:8443/a/b?x=1#frag", 1, "example.com", 8443, "/a/b?x=1");
    parse_ok("  http://h/x  \n", 0, "h", 80, "/x");
    parse_ok("HTTP://h:/", 0, "h", 80, "/");
    parse_ok("http://h?q=1", 0, "h", 80, "/?q=1");
    parse_ok("http://h#top", 0, "h", 80, "/");
    parse_ok("http://[FEC0::2]:8001/x", 0, "fec0::2", 8001, "/x");
    parse_ok("http://h/a/./b/../c", 0, "h", 80, "/a/c");
    parse_ok("http://h/a/b/..", 0, "h", 80, "/a/");
    parse_ok("http://h/../../x", 0, "h", 80, "/x");
    parse_ok("http://h/.", 0, "h", 80, "/");
    parse_ok("http://h//a", 0, "h", 80, "//a");
    parse_ok("http://h/a b\"<>`{}", 0, "h", 80, "/a%20b%22%3C%3E%60%7B%7D");
    parse_ok("http://h/%41?a b", 0, "h", 80, "/%41?a%20b");
    parse_ok("http://h/\xc5\xa1", 0, "h", 80, "/%C5%A1");
    parse_ok("http://h/a?b/../c", 0, "h", 80, "/a?b/../c");  // dots in the query stay
    parse_bad("ftp://h/");
    parse_bad("http://");
    parse_bad("http:///x");
    parse_bad("http://u:p@h/");
    parse_bad("http://h:0/");
    parse_bad("http://h:65536/");
    parse_bad("http://h:99999999999999999999/");
    parse_bad("http://h:12a/");
    parse_bad("http://[zz::]/");
    parse_bad("http://[::1/");
    parse_bad("http://[::1]x/");
    parse_bad("http://h h/");
    parse_bad("http://h\\evil/");
    parse_bad("example.com");

    url_t u;
    char text[256];
    url_parse("https://h:443/x", &u);
    CHECK(url_format(&u, text, sizeof(text)) && strcmp(text, "https://h/x") == 0, "format default port: %s", text);
    url_parse("http://h:8000/", &u);
    CHECK(url_format(&u, text, sizeof(text)) && strcmp(text, "http://h:8000/") == 0, "format port: %s", text);
    CHECK(url_host_header(&u, text, sizeof(text)) && strcmp(text, "h:8000") == 0, "host header: %s", text);
    url_parse("http://[::1]:8001/", &u);
    CHECK(url_host_header(&u, text, sizeof(text)) && strcmp(text, "[::1]:8001") == 0, "host header v6: %s", text);
    CHECK(url_format(&u, text, 5) == 0, "format overflow");

    // A path one byte too long for URL_PATH_MAX is refused, never cut.
    static char longurl[URL_PATH_MAX + 32];
    strcpy(longurl, "http://h/");
    memset(longurl + 9, 'a', URL_PATH_MAX - 2);
    longurl[9 + URL_PATH_MAX - 2] = 0;
    CHECK(url_parse(longurl, &u) && strlen(u.path) == URL_PATH_MAX - 1, "longest path");
    longurl[9 + URL_PATH_MAX - 2] = 'a';
    longurl[9 + URL_PATH_MAX - 1] = 0;
    CHECK(!url_parse(longurl, &u), "path too long");

    // RFC 3986 5.4.1 and 5.4.2.
    const char* base = "http://a/b/c/d;p?q";
    resolve(base, "g:h", NULL);
    resolve(base, "g", "http://a/b/c/g");
    resolve(base, "./g", "http://a/b/c/g");
    resolve(base, "g/", "http://a/b/c/g/");
    resolve(base, "/g", "http://a/g");
    resolve(base, "//g", "http://g/");
    resolve(base, "?y", "http://a/b/c/d;p?y");
    resolve(base, "g?y", "http://a/b/c/g?y");
    resolve(base, "#s", "http://a/b/c/d;p?q");
    resolve(base, "g#s", "http://a/b/c/g");
    resolve(base, "g?y#s", "http://a/b/c/g?y");
    resolve(base, ";x", "http://a/b/c/;x");
    resolve(base, "g;x", "http://a/b/c/g;x");
    resolve(base, "g;x?y#s", "http://a/b/c/g;x?y");
    resolve(base, "", "http://a/b/c/d;p?q");
    resolve(base, ".", "http://a/b/c/");
    resolve(base, "./", "http://a/b/c/");
    resolve(base, "..", "http://a/b/");
    resolve(base, "../", "http://a/b/");
    resolve(base, "../g", "http://a/b/g");
    resolve(base, "../..", "http://a/");
    resolve(base, "../../", "http://a/");
    resolve(base, "../../g", "http://a/g");
    resolve(base, "../../../g", "http://a/g");
    resolve(base, "../../../../g", "http://a/g");
    resolve(base, "/./g", "http://a/g");
    resolve(base, "/../g", "http://a/g");
    resolve(base, "g.", "http://a/b/c/g.");
    resolve(base, ".g", "http://a/b/c/.g");
    resolve(base, "g..", "http://a/b/c/g..");
    resolve(base, "..g", "http://a/b/c/..g");
    resolve(base, "./../g", "http://a/b/g");
    resolve(base, "./g/.", "http://a/b/c/g/");
    resolve(base, "g/./h", "http://a/b/c/g/h");
    resolve(base, "g/../h", "http://a/b/c/h");
    resolve(base, "g;x=1/./y", "http://a/b/c/g;x=1/y");
    resolve(base, "g;x=1/../y", "http://a/b/c/y");
    resolve(base, "g?y/./x", "http://a/b/c/g?y/./x");
    resolve(base, "g?y/../x", "http://a/b/c/g?y/../x");
    resolve(base, "g#s/./x", "http://a/b/c/g");
    resolve(base, "g#s/../x", "http://a/b/c/g");
    resolve(base, "http:g", NULL);  // strict: a scheme makes it absolute
    resolve(base, "https://other:444/z", "https://other:444/z");
    resolve(base, "mailto:x@y", NULL);
    resolve("https://a:8443/x/y", "//b/c", "https://b/c");
    resolve("https://a:8443/x/y", "/z", "https://a:8443/z");
    resolve("http://[::1]:8001/x/y", "z", "http://[::1]:8001/x/z");

    // Literal addresses.
    uint8_t a6[16];
    uint8_t want_fec0[16] = {0xfe, 0xc0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2};
    CHECK(url_parse_ipv6("fec0::2", a6) && memcmp(a6, want_fec0, 16) == 0, "ipv6 fec0::2");
    uint8_t want_mapped[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 1, 2, 3, 4};
    CHECK(url_parse_ipv6("::ffff:1.2.3.4", a6) && memcmp(a6, want_mapped, 16) == 0, "ipv6 mapped");
    uint8_t want_seq[16] = {0, 1, 0, 2, 0, 3, 0, 4, 0, 5, 0, 6, 0, 7, 0, 8};
    CHECK(url_parse_ipv6("1:2:3:4:5:6:7:8", a6) && memcmp(a6, want_seq, 16) == 0, "ipv6 full");
    uint8_t zero[16] = {0};
    CHECK(url_parse_ipv6("::", a6) && memcmp(a6, zero, 16) == 0, "ipv6 ::");
    uint8_t want_1[16] = {0, 1};
    CHECK(url_parse_ipv6("1::", a6) && memcmp(a6, want_1, 16) == 0, "ipv6 1::");
    const char* bad6[] = {"1:2:3:4:5:6:7:8:9", ":1", "1:::2", "12345::", "1::2::3", "1:2:3:4:5:6:7:8::",
                          "1:2:3:4:5:6:7", "g::", "1:", "::1.2.3", "1:2:3:4:5:6:7:1.2.3.4"};
    for (size_t i = 0; i < sizeof(bad6) / sizeof(bad6[0]); i++) {
        CHECK(!url_parse_ipv6(bad6[i], a6), "ipv6 %s should fail", bad6[i]);
    }
    uint32_t ip;
    CHECK(url_parse_ipv4("10.0.2.2", &ip) && ip == 0x0A000202, "ipv4");
    const char* bad4[] = {"256.1.1.1", "1.2.3", "01.2.3.4", "1.2.3.4.5", "1.2.3.4 ", "1..2.3", "1234.1.1.1"};
    for (size_t i = 0; i < sizeof(bad4) / sizeof(bad4[0]); i++) {
        CHECK(!url_parse_ipv4(bad4[i], &ip), "ipv4 %s should fail", bad4[i]);
    }
}

// ---- HTTP ----

static bool parse_text(const char* text, http_head* h, uint8_t* buf) {
    size_t n = strlen(text);
    memcpy(buf, text, n);
    size_t len = http_head_length(buf, n);
    return len > 0 && http_parse_head(buf, len, h);
}

static bool value_eq(const http_field* f, const char* v) {
    return f && f->value_len == strlen(v) && memcmp(f->value, v, f->value_len) == 0;
}

// Feeds `body` (after its head) whole, byte by byte and in place; every
// way must give the same decoded bytes and consumed length.
static void body_case(const char* label, const char* message, bool head_request, http_framing_error want_init,
                      int want_ok, const char* want_body, size_t want_consumed, bool want_finish) {
    for (int mode = 0; mode < 3; mode++) {
        static uint8_t buf[8192];
        static uint8_t out[8192];
        size_t n = strlen(message);
        memcpy(buf, message, n);
        size_t head_len = http_head_length(buf, n);
        http_head h;
        if (!(head_len && http_parse_head(buf, head_len, &h))) {
            CHECK(0, "%s: head", label);
            return;
        }
        http_body b;
        http_framing_error e = http_body_init(&b, &h, head_request);
        CHECK(e == want_init, "%s: init %d want %d", label, e, want_init);
        if (e != HTTP_FRAMING_OK) {
            return;
        }
        uint8_t* in = buf + head_len;
        size_t len = n - head_len;
        size_t total_out = 0, consumed = 0;
        bool ok = true;
        if (mode == 0 || mode == 2) {
            size_t produced;
            uint8_t* dst = mode == 2 ? in : out;
            long r = http_body_feed(&b, in, len, dst, &produced);
            ok = r >= 0;
            if (ok) {
                consumed = (size_t) r;
                total_out = produced;
                if (mode == 2) {
                    memcpy(out, in, produced);
                }
            }
        } else {
            for (size_t i = 0; i < len && ok && !b.done; i++) {
                size_t produced;
                long r = http_body_feed(&b, in + i, 1, out + total_out, &produced);
                ok = r >= 0;
                if (ok) {
                    consumed += (size_t) r;
                    total_out += produced;
                }
            }
        }
        CHECK(ok == want_ok, "%s mode %d: ok=%d", label, mode, ok);
        if (!ok || !want_ok) {
            continue;
        }
        CHECK(total_out == strlen(want_body) && memcmp(out, want_body, total_out) == 0, "%s mode %d: body '%.*s'",
              label, mode, (int) total_out, out);
        CHECK(consumed == want_consumed, "%s mode %d: consumed %zu want %zu", label, mode, consumed, want_consumed);
        CHECK(http_body_finish(&b) == want_finish, "%s mode %d: finish", label, mode);
    }
}

static void test_http(void) {
    char req[256];
    size_t n = http_build_request(req, sizeof(req), "GET", "/x?y", "h:8000", "Accept: */*\r\n");
    CHECK(n && strcmp(req, "GET /x?y HTTP/1.1\r\nHost: h:8000\r\nAccept: */*\r\n\r\n") == 0, "request: %s", req);
    CHECK(http_build_request(req, 20, "GET", "/x", "h", NULL) == 0, "request overflow");

    static uint8_t buf[65536];
    http_head h;
    const char* basic = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nX-Thing:   spaced value \t\r\n\r\nhello";
    memcpy(buf, basic, strlen(basic));
    CHECK(http_head_length(buf, strlen(basic)) == strlen(basic) - 5, "head length");
    CHECK(http_head_length(buf, strlen(basic) - 6) == 0, "head incomplete");
    CHECK(parse_text(basic, &h, buf) && h.status == 200 && h.minor == 1 && h.field_count == 2
              && h.reason_len == 2 && memcmp(h.reason, "OK", 2) == 0,
          "basic head");
    CHECK(value_eq(http_find(&h, "x-thing"), "spaced value"), "trimmed value");
    CHECK(http_find(&h, "missing") == NULL, "missing field");
    CHECK(http_value_is(http_find(&h, "CONTENT-LENGTH"), "5"), "find ci");

    CHECK(parse_text("HTTP/1.0 404 Not Found\nA: b\n\n", &h, buf) && h.status == 404 && h.minor == 0, "LF only");
    CHECK(parse_text("HTTP/1.1 204\r\n\r\n", &h, buf) && h.status == 204 && h.reason_len == 0, "no reason");
    CHECK(parse_text("HTTP/1.1 200 \r\n\r\n", &h, buf) && h.reason_len == 0, "empty reason");
    CHECK(parse_text("HTTP/1.1 200 OK\r\nX: a\r\n  b\r\n\r\n", &h, buf) && value_eq(http_find(&h, "X"), "a    b"),
          "obs-fold");
    CHECK(parse_text("HTTP/1.1 200 OK\r\nEmpty:\r\n\r\n", &h, buf) && value_eq(http_find(&h, "Empty"), ""),
          "empty value");
    const char* bad[] = {
        "HTTP/1.1 200OK\r\n\r\n",       "HTTP/2 200 OK\r\n\r\n",          "HTTP/1.1 20 OK\r\n\r\n",
        "HTTP/1.1 099 Low\r\n\r\n",     "HTTP/1.x 200 OK\r\n\r\n",        "http/1.1 200 OK\r\n\r\n",
        "HTTP/1.1 200 OK\r\nBad Name: x\r\n\r\n", "HTTP/1.1 200 OK\r\n fold-first\r\n\r\n",
        "HTTP/1.1 200 OK\r\nX: a\rb\r\n\r\n", "HTTP/1.1 200 OK\r\nNoColon\r\n\r\n",
        "HTTP/1.1 200 OK\r\n: novalue\r\n\r\n", "HTTP/1.1 200 OK\r\nX : y\r\n\r\n",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        CHECK(!parse_text(bad[i], &h, buf), "bad head %zu", i);
    }
    // A NUL inside a field value.
    const char nul_head[] = "HTTP/1.1 200 OK\r\nX: a\0b\r\n\r\n";
    memcpy(buf, nul_head, sizeof(nul_head) - 1);
    CHECK(!http_parse_head(buf, sizeof(nul_head) - 1, &h), "NUL in value");
    // HTTP_MAX_FIELDS fields parse, one more doesn't.
    for (int extra = 0; extra < 2; extra++) {
        static char many[16384];
        size_t m = (size_t) sprintf(many, "HTTP/1.1 200 OK\r\n");
        for (int i = 0; i < HTTP_MAX_FIELDS + extra; i++) {
            m += (size_t) sprintf(many + m, "F%d: v\r\n", i);
        }
        sprintf(many + m, "\r\n");
        CHECK(parse_text(many, &h, buf) == (extra == 0), "field limit %d", extra);
    }

    // Framing.
    body_case("length", "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhelloEXTRA", false, HTTP_FRAMING_OK, 1, "hello",
              5, true);
    body_case("length same twice", "HTTP/1.1 200 OK\r\nContent-Length: 5, 5\r\nContent-Length: 5\r\n\r\nhello",
              false, HTTP_FRAMING_OK, 1, "hello", 5, true);
    body_case("length short", "HTTP/1.1 200 OK\r\nContent-Length: 9\r\n\r\nhello", false, HTTP_FRAMING_OK, 1, "hello",
              5, false);
    body_case("length zero", "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\nx", false, HTTP_FRAMING_OK, 1, "", 0, true);
    const char* bad_lengths[] = {"5, 6", "-1", "", "1e3", "0x10", "99999999999999999999", "9007199254740993", " , 5"};
    for (size_t i = 0; i < sizeof(bad_lengths) / sizeof(bad_lengths[0]); i++) {
        char msg[128];
        sprintf(msg, "HTTP/1.1 200 OK\r\nContent-Length: %s\r\n\r\n", bad_lengths[i]);
        body_case(bad_lengths[i], msg, false, HTTP_FRAMING_BAD_LENGTH, 0, "", 0, false);
    }
    body_case("conflicting fields", "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nContent-Length: 6\r\n\r\nhello", false,
              HTTP_FRAMING_BAD_LENGTH, 0, "", 0, false);
    body_case("close", "HTTP/1.1 200 OK\r\n\r\nall of it", false, HTTP_FRAMING_OK, 1, "all of it", 9, true);
    body_case("head", "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\n", true, HTTP_FRAMING_OK, 1, "", 0, true);
    body_case("204", "HTTP/1.1 204 No Content\r\nContent-Length: 5\r\n\r\nhello", false, HTTP_FRAMING_OK, 1, "", 0,
              true);
    body_case("304", "HTTP/1.1 304 Not Modified\r\n\r\nx", false, HTTP_FRAMING_OK, 1, "", 0, true);
    body_case("100", "HTTP/1.1 100 Continue\r\n\r\nx", false, HTTP_FRAMING_OK, 1, "", 0, true);

    const char* chunked_msg =
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Length: 3\r\n\r\n"
        "5\r\nhello\r\n6;ext=1;q=\"x\"\r\n world\r\nA \r\n0123456789\r\n0\r\nTrailer: x\r\nMore: y\r\n\r\nEXTRA";
    size_t chunk_wire = strlen("5\r\nhello\r\n6;ext=1;q=\"x\"\r\n world\r\nA \r\n0123456789\r\n0\r\nTrailer: "
                               "x\r\nMore: y\r\n\r\n");
    body_case("chunked", chunked_msg, false, HTTP_FRAMING_OK, 1, "hello world0123456789", chunk_wire, true);
    body_case("chunked LF", "HTTP/1.1 200 OK\nTransfer-Encoding: Chunked\n\n3\nabc\n0\n\n", false, HTTP_FRAMING_OK,
              1, "abc", 9, true);
    body_case("chunked upper hex", "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n00B\r\nhello world\r\n0\r\n\r\n",
              false, HTTP_FRAMING_OK, 1, "hello world", 23, true);
    body_case("chunked truncated", "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhel", false,
              HTTP_FRAMING_OK, 1, "hel", 6, false);
    body_case("chunked no final", "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n", false,
              HTTP_FRAMING_OK, 1, "abc", 8, false);
    const char* bad_chunks[] = {"z\r\n", "5\r\nhelloX\r\n", "1000000000000\r\n", "5x\r\nhello\r\n",
                                "\r\nhello\r\n", "3\r\nabc\r\r\n", "0\r\n\rX"};
    for (size_t i = 0; i < sizeof(bad_chunks) / sizeof(bad_chunks[0]); i++) {
        char msg[256];
        sprintf(msg, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n%s", bad_chunks[i]);
        body_case(bad_chunks[i], msg, false, HTTP_FRAMING_OK, 0, "", 0, false);
    }
    body_case("gzip coding", "HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip, chunked\r\n\r\n", false,
              HTTP_FRAMING_CODING, 0, "", 0, false);
    body_case("chunked twice", "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nTransfer-Encoding: chunked\r\n\r\n",
              false, HTTP_FRAMING_CODING, 0, "", 0, false);
    body_case("empty coding", "HTTP/1.1 200 OK\r\nTransfer-Encoding:\r\n\r\n", false, HTTP_FRAMING_CODING, 0, "", 0,
              false);
    // An over-long chunk extension.
    static char longext[8192];
    int m = sprintf(longext, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n1;");
    memset(longext + m, 'e', 5000);
    strcpy(longext + m + 5000, "\r\nx\r\n0\r\n\r\n");
    body_case("long extension", longext, false, HTTP_FRAMING_OK, 0, "", 0, false);
}

// ---- gzip / zlib ----

static unsigned char* read_file(const char* dir, const char* name, size_t* len) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE* f = fopen(path, "rb");
    if (!f) {
        printf("cannot open %s\n", path);
        exit(2);
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char* p = malloc((size_t) n + 1);
    if (fread(p, 1, (size_t) n, f) != (size_t) n) {
        exit(2);
    }
    fclose(f);
    *len = (size_t) n;
    return p;
}

static void test_gzip(const char* dir) {
    CHECK(crc32_update(0, (const uint8_t*) "123456789", 9) == 0xCBF43926u, "crc32 check value");
    CHECK(crc32_update(crc32_update(0, (const uint8_t*) "1234", 4), (const uint8_t*) "56789", 5) == 0xCBF43926u,
          "crc32 continued");
    CHECK(adler32_update(1, (const uint8_t*) "Wikipedia", 9) == 0x11E60398u, "adler32");

    const char* names[] = {"empty", "hello", "prose", "noise"};
    for (int i = 0; i < 4; i++) {
        char file[64];
        size_t orig_len, gz_len, full_len, z_len;
        snprintf(file, sizeof(file), "%s.orig", names[i]);
        unsigned char* orig = read_file(dir, file, &orig_len);
        snprintf(file, sizeof(file), "%s.gz", names[i]);
        unsigned char* gz = read_file(dir, file, &gz_len);
        snprintf(file, sizeof(file), "%s.gzfull", names[i]);
        unsigned char* full = read_file(dir, file, &full_len);
        snprintf(file, sizeof(file), "%s.zlib", names[i]);
        unsigned char* z = read_file(dir, file, &z_len);
        unsigned char* out = malloc(orig_len + 16);
        uint32_t n = 0;

        CHECK(gzip_decode(gz, (uint32_t) gz_len, out, (uint32_t) orig_len, &n) && n == orig_len
                  && memcmp(out, orig, n) == 0,
              "gzip %s", names[i]);
        gzip_member mem;
        char want_name[64];
        snprintf(want_name, sizeof(want_name), "%s.txt", names[i]);
        CHECK(gzip_parse(full, (uint32_t) full_len, &mem) && strcmp(mem.name, want_name) == 0, "gzip header %s",
              names[i]);
        CHECK(gzip_decode(full, (uint32_t) full_len, out, (uint32_t) orig_len, &n) && n == orig_len
                  && memcmp(out, orig, n) == 0,
              "gzip all fields %s", names[i]);
        CHECK(zlib_decode(z, (uint32_t) z_len, out, (uint32_t) orig_len, &n) && n == orig_len
                  && memcmp(out, orig, n) == 0,
              "zlib %s", names[i]);

        // Every kind of damage is refused.
        if (orig_len > 0) {
            CHECK(!gzip_decode(gz, (uint32_t) gz_len, out, (uint32_t) orig_len - 1, &n), "gzip cap %s", names[i]);
            CHECK(!zlib_decode(z, (uint32_t) z_len, out, (uint32_t) orig_len - 1, &n), "zlib cap %s", names[i]);
        }
        gz[gz_len - 8] ^= 1;  // CRC
        CHECK(!gzip_decode(gz, (uint32_t) gz_len, out, (uint32_t) orig_len, &n), "gzip crc %s", names[i]);
        gz[gz_len - 8] ^= 1;
        gz[gz_len - 4] ^= 1;  // ISIZE
        CHECK(!gzip_decode(gz, (uint32_t) gz_len, out, (uint32_t) orig_len + 1, &n), "gzip size %s", names[i]);
        gz[gz_len - 4] ^= 1;
        z[z_len - 1] ^= 1;  // Adler-32
        CHECK(!zlib_decode(z, (uint32_t) z_len, out, (uint32_t) orig_len, &n), "zlib adler %s", names[i]);
        z[z_len - 1] ^= 1;
        full[10 + 2 + 4 + strlen(want_name) + 1 + 10] ^= 1;  // the header CRC
        CHECK(!gzip_parse(full, (uint32_t) full_len, &mem), "gzip hcrc %s", names[i]);
        for (size_t cut = 0; cut < gz_len; cut += gz_len / 7 + 1) {
            CHECK(!gzip_decode(gz, (uint32_t) cut, out, (uint32_t) orig_len, &n), "gzip truncated %s at %zu",
                  names[i], cut);
        }
        free(orig);
        free(gz);
        free(full);
        free(z);
        free(out);
    }
    uint8_t zbad[8] = {0x78, 0xBB, 0x03, 0x00, 0, 0, 0, 1};  // an empty stream, but FDICT set
    uint8_t tmp[8];
    uint32_t n;
    CHECK(!zlib_decode(zbad, 8, tmp, 8, &n), "zlib fdict");
    uint8_t gbad[20] = {0x1f, 0x8b, 8, 0x20};  // reserved flag
    gzip_member mem;
    CHECK(!gzip_parse(gbad, 20, &mem), "gzip reserved flag");
    uint8_t extra_bad[20] = {0x1f, 0x8b, 8, 4, 0, 0, 0, 0, 0, 3, 0xff, 0xff};  // FEXTRA past the end
    CHECK(!gzip_parse(extra_bad, 20, &mem), "gzip fextra overrun");
}

int main(int argc, char** argv) {
    if (argc < 2) {
        printf("usage: http_host_test <vector dir>\n");
        return 2;
    }
    test_urls();
    test_http();
    test_gzip(argv[1]);
    printf("http host test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
