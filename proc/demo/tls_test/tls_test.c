// The TLS client (proc/lib/tls/) from ring3: spawned by the shell's
// `tlstest`, which passes its arguments in TLS_ARGS:
//
//   host[:port][/path] [12] [test] [name=<host>]
//
// It loads the root store from /ext2/certs/roots.der (plus, with `test`,
// the test PKI's roots from /ext2/certs/test-roots.der - never part of the
// default store), resolves the host through the net service (or takes an
// IPv4 literal), connects over a kernel TCP socket, runs the handshake
// with the wall clock from the time service and a CSPRNG from syscall 176,
// sends a GET and prints what was negotiated, the HTTP status line and
// the byte count - or the exact reason the connection was refused.
// `12` stops at TLS 1.2; name= sets the name for SNI and the certificate
// check when host is an address.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../gui_toolkit.h"
#include "../../lib/tls/tls.h"

#define ROOTS_PATH "/ext2/certs/roots.der"
#define TEST_ROOTS_PATH "/ext2/certs/test-roots.der"
#define ROOTS_MAX (256 * 1024)
#define TEST_ROOTS_MAX (16 * 1024)
#define RECEIVE_RETRIES 8  // GT_SOCKET_TIMEOUTs in a row before giving up

typedef struct {
    int socket;
} io_state;

static int io_send(void* ctx, const uint8_t* data, size_t len) {
    io_state* io = (io_state*) ctx;
    uint16_t n = len > 0xffff ? 0xffff : (uint16_t) len;
    return gt_socket_send(io->socket, data, n);
}

static int io_recv(void* ctx, uint8_t* buf, size_t len) {
    io_state* io = (io_state*) ctx;
    for (int tries = 0; tries < RECEIVE_RETRIES; tries++) {
        int n = gt_socket_receive(io->socket, buf, (uint32_t) len);
        if (n != GT_SOCKET_TIMEOUT) {
            return n;
        }
    }
    return -1;
}

static bool io_random(uint8_t* buf, size_t len) {
    return gt_random(buf, (uint32_t) len);
}

// Days from 1970-01-01 to y-m-d (proleptic Gregorian).
static int64_t days_from_civil(int64_t y, int64_t m, int64_t d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

// The RTC keeps UTC (QEMU's default, and what the time service reads).
static bool unix_now(int64_t* now) {
    uint8_t day, month, hour, minute, second;
    uint16_t year;
    if (!gt_get_date(&day, &month, &year) || !gt_get_time(&hour, &minute, &second)) {
        return false;
    }
    *now = days_from_civil(year, month, day) * 86400 + hour * 3600 + minute * 60 + second;
    return true;
}

static size_t str_len(const char* s) {
    size_t n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

static bool starts_with(const char* s, const char* prefix) {
    while (*prefix) {
        if (*s++ != *prefix++) {
            return false;
        }
    }
    return true;
}

static bool equal(const char* a, const char* b) {
    return starts_with(a, b) && str_len(a) == str_len(b);
}

// "text" + "more" into out (bounded), for one-line messages.
static void join(char* out, size_t cap, const char* a, const char* b, const char* c) {
    size_t n = 0;
    const char* parts[3] = {a, b, c};
    for (int i = 0; i < 3; i++) {
        for (const char* p = parts[i]; p && *p && n + 1 < cap; p++) {
            out[n++] = *p;
        }
    }
    out[n] = 0;
}

static bool parse_ipv4(const char* s, uint32_t* ip) {
    uint32_t value = 0;
    int parts = 0;
    while (parts < 4) {
        uint32_t octet = 0;
        int digits = 0;
        while (*s >= '0' && *s <= '9' && digits < 3) {
            octet = octet * 10 + (uint32_t) (*s++ - '0');
            digits++;
        }
        if (digits == 0 || octet > 255) {
            return false;
        }
        value = (value << 8) | octet;
        parts++;
        if (parts < 4 && *s++ != '.') {
            return false;
        }
    }
    *ip = value;
    return *s == 0;
}

static void print_line(const char* a, const char* b, uint64_t value) {
    char line[160];
    join(line, sizeof(line), "tls: ", a, b);
    gt_debug_print(line, value);
}

__attribute__((noreturn)) static void exit_now(void) {
    gt_syscall(12, 0, 0, 0);
    __builtin_unreachable();
}

static void* map(size_t len) {
    return (void*) gt_mem_map(len, GT_MEM_READ | GT_MEM_WRITE);
}

__attribute__((section(".text.start"))) void _start(void) {
    char args[160];
    if (gt_env_get("TLS_ARGS", args, sizeof(args)) < 0) {
        args[0] = 0;
    }
    // Split args into tokens in place.
    char* tokens[6];
    int count = 0;
    for (char* p = args; *p && count < 6;) {
        while (*p == ' ') {
            *p++ = 0;
        }
        if (!*p) {
            break;
        }
        tokens[count++] = p;
        while (*p && *p != ' ') {
            p++;
        }
    }
    if (count == 0) {
        print_line("usage: tlstest host[:port][/path] [12] [test] [name=host]", "", 0);
        exit_now();
    }
    uint16_t max_version = TLS_VERSION_13;
    bool test_roots = false;
    const char* name = NULL;
    for (int i = 1; i < count; i++) {
        if (equal(tokens[i], "12")) {
            max_version = TLS_VERSION_12;
        } else if (equal(tokens[i], "test")) {
            test_roots = true;
        } else if (starts_with(tokens[i], "name=")) {
            name = tokens[i] + 5;
        }
    }

    // host[:port][/path]
    static char host[80], path[80];
    uint16_t port = 443;
    const char* t = tokens[0];
    size_t h = 0;
    while (*t && *t != ':' && *t != '/' && h + 1 < sizeof(host)) {
        host[h++] = *t++;
    }
    host[h] = 0;
    if (*t == ':') {
        t++;
        uint32_t p = 0;
        while (*t >= '0' && *t <= '9') {
            p = p * 10 + (uint32_t) (*t++ - '0');
        }
        port = (uint16_t) p;
    }
    path[0] = '/';
    path[1] = 0;
    if (*t == '/') {
        size_t n = 0;
        while (*t && n + 1 < sizeof(path)) {
            path[n++] = *t++;
        }
        path[n] = 0;
    }
    if (!name) {
        name = host;
    }

    // Root store.
    static cert_roots roots;
    cert_roots_init(&roots);
    uint8_t* roots_buf = (uint8_t*) map(ROOTS_MAX + TEST_ROOTS_MAX);
    if (!roots_buf) {
        print_line("out of memory", "", 0);
        exit_now();
    }
    int roots_len = gt_vfs_read(ROOTS_PATH, roots_buf, ROOTS_MAX);
    if (roots_len <= 0 || !cert_roots_add(&roots, roots_buf, (size_t) roots_len)) {
        print_line("cannot load ", ROOTS_PATH, 0);
        exit_now();
    }
    print_line("roots loaded=0x", "", roots.count);
    if (test_roots) {
        int n = gt_vfs_read(TEST_ROOTS_PATH, roots_buf + roots_len, TEST_ROOTS_MAX);
        if (n <= 0 || !cert_roots_add(&roots, roots_buf + roots_len, (size_t) n)) {
            print_line("cannot load ", TEST_ROOTS_PATH, 0);
            exit_now();
        }
        print_line("with test roots=0x", "", roots.count);
    }

    int64_t now;
    if (!unix_now(&now)) {
        print_line("no wall clock from the time service", "", 0);
        exit_now();
    }

    uint32_t ip;
    if (!parse_ipv4(host, &ip) && !gt_dns_resolve(host, &ip)) {
        print_line("cannot resolve ", host, 0);
        exit_now();
    }
    io_state io;
    io.socket = gt_socket_create(GT_SOCKET_STREAM);
    if (io.socket < 0 || !gt_socket_connect(io.socket, ip, port)) {
        print_line("cannot connect to ", host, ip);
        exit_now();
    }

    tls_conn* conn = (tls_conn*) map(sizeof(tls_conn));
    if (!conn) {
        print_line("out of memory", "", 0);
        exit_now();
    }
    tls_config cfg;
    cfg.send = io_send;
    cfg.recv = io_recv;
    cfg.io_ctx = &io;
    cfg.random = io_random;
    cfg.roots = &roots;
    cfg.host = name;
    cfg.now = now;
    cfg.max_version = max_version;
    uint64_t start = gt_get_ticks();
    if (!tls_connect(conn, &cfg)) {
        if (conn->error == TLS_ERR_CERTIFICATE) {
            print_line("handshake failed: certificate rejected: ", cert_error_string(conn->cert_error),
                       conn->cert_error);
        } else if (conn->error == TLS_ERR_ALERT) {
            print_line("handshake failed: server sent a fatal alert=0x", "", conn->alert_code);
        } else {
            print_line("handshake failed: ", tls_error_string(conn->error), conn->error);
        }
        gt_socket_close(io.socket);
        exit_now();
    }
    print_line(conn->version == TLS_VERSION_13 ? "version TLS 1.3" : "version TLS 1.2", " code=0x", conn->version);
    char suite[80];
    join(suite, sizeof(suite), "suite ", tls_suite_name(conn->suite), " code=0x");
    print_line(suite, "", conn->suite);
    print_line("group=0x", "", conn->group);
    print_line("signature scheme=0x", "", conn->sig_scheme);
    print_line(conn->alpn_http11 ? "alpn http/1.1" : "alpn none", " ticks=0x", gt_get_ticks() - start);

    char request[256];
    join(request, sizeof(request), "GET ", path, " HTTP/1.1\r\nHost: ");
    size_t n = str_len(request);
    join(request + n, sizeof(request) - n, name, "\r\nConnection: close\r\nUser-Agent: MiniC-OS\r\n\r\n", NULL);
    if (tls_write(conn, (const uint8_t*) request, str_len(request)) < 0) {
        print_line("write failed: ", tls_error_string(conn->error), conn->error);
        exit_now();
    }
    static uint8_t buf[4096];
    static char status[96];
    uint64_t total = 0;
    for (;;) {
        int got = tls_read(conn, buf, sizeof(buf));
        if (got < 0) {
            print_line("read failed: ", tls_error_string(conn->error), conn->error);
            break;
        }
        if (got == 0) {
            break;
        }
        if (total == 0) {
            size_t i = 0;
            while (i < (size_t) got && i + 1 < sizeof(status) && buf[i] != '\r' && buf[i] != '\n') {
                status[i] = (char) buf[i];
                i++;
            }
            status[i] = 0;
        }
        total += (uint64_t) got;
    }
    tls_close(conn);
    gt_socket_close(io.socket);
    print_line("response: ", status, 0);
    print_line("response bytes=0x", "", total);
    exit_now();
}
