// Network stack checks from ring3: spawned by the shell's `nettest`, which
// passes its arguments in NET_ARGS.
//
//   get <ip>:<port>/<path>    one HTTP/1.0 download over a blocking
//                             socket: body bytes, SHA-256 of the body,
//                             ticks taken (throughput = bytes / ticks)
//   par <ip>:<port>/<prefix>  <prefix>1.bin .. <prefix>8.bin at once over
//                             non-blocking sockets and one poll() loop
//   get6 <ip6|name> <port> <path>   the same over TCP/IPv6
//   dns <name>                A and AAAA through the net service
//   dnsfake <ip>:<port> <n>   proc/lib/dns against tools/dns_test/fake_dns.py
//   clock                     ticks per 5 RTC seconds (calibrates the above)

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../gui_toolkit.h"
#include "../../lib/crypto/hash.h"
#include "../../lib/dns/dns.h"

#define RECV_CHUNK 16384

__attribute__((noreturn)) static void exit_now(void) {
    gt_syscall(12, 0, 0, 0);
    __builtin_unreachable();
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

static void print_line(const char* a, const char* b, uint64_t value) {
    char line[160];
    join(line, sizeof(line), "net: ", a, b);
    gt_debug_print(line, value);
}

// "a.b.c.d:port/path" -> ip, port, path (path keeps its leading '/').
static bool parse_target(const char* s, uint32_t* ip, uint16_t* port, const char** path) {
    uint32_t value = 0;
    for (int part = 0; part < 4; part++) {
        uint32_t octet = 0;
        int digits = 0;
        while (*s >= '0' && *s <= '9' && digits < 3) {
            octet = octet * 10 + (uint32_t) (*s++ - '0');
            digits++;
        }
        if (digits == 0 || octet > 255 || *s++ != (part < 3 ? '.' : ':')) {
            return false;
        }
        value = (value << 8) | octet;
    }
    uint32_t p = 0;
    while (*s >= '0' && *s <= '9') {
        p = p * 10 + (uint32_t) (*s++ - '0');
    }
    if (p == 0 || p > 65535 || *s != '/') {
        return false;
    }
    *ip = value;
    *port = (uint16_t) p;
    *path = s;
    return true;
}

// Tracks an HTTP response as it streams in: skips the header, hashes and
// counts the body.
typedef struct {
    hash_ctx body_hash;
    uint64_t body_bytes;
    uint64_t total_bytes;
    uint32_t header_match;  // how much of "\r\n\r\n" was seen
    bool in_body;
    char status[48];
    uint32_t status_len;
    bool status_done;
} http_progress;

static void http_init(http_progress* h) {
    hash_init(&h->body_hash, HASH_SHA256);
    h->body_bytes = 0;
    h->total_bytes = 0;
    h->header_match = 0;
    h->in_body = false;
    h->status_len = 0;
    h->status_done = false;
}

static void http_feed(http_progress* h, const uint8_t* data, size_t len) {
    h->total_bytes += len;
    size_t i = 0;
    while (!h->in_body && i < len) {
        uint8_t c = data[i++];
        if (!h->status_done) {
            if (c == '\r' || c == '\n' || h->status_len + 1 >= sizeof(h->status)) {
                h->status_done = true;
            } else {
                h->status[h->status_len++] = (char) c;
            }
        }
        static const char END[4] = {'\r', '\n', '\r', '\n'};
        h->header_match = c == (uint8_t) END[h->header_match] ? h->header_match + 1 : (c == '\r' ? 1 : 0);
        if (h->header_match == 4) {
            h->in_body = true;
        }
    }
    if (h->in_body && i < len) {
        hash_update(&h->body_hash, data + i, len - i);
        h->body_bytes += len - i;
    }
}

static void http_report(http_progress* h, const char* tag, uint64_t ticks) {
    h->status[h->status_len] = 0;
    uint8_t digest[32];
    hash_final(&h->body_hash, digest);
    uint64_t first8 = 0;
    for (int i = 0; i < 8; i++) {
        first8 = (first8 << 8) | digest[i];
    }
    print_line(tag, " status ok=0x", starts_with(h->status, "HTTP/1.0 200") || starts_with(h->status, "HTTP/1.1 200"));
    print_line(tag, " body bytes=0x", h->body_bytes);
    print_line(tag, " body sha256[0..8]=0x", first8);
    print_line(tag, " ticks=0x", ticks);
}

static void build_request(char* out, size_t cap, const char* path) {
    join(out, cap, "GET ", path, " HTTP/1.0\r\nUser-Agent: MiniC-OS nettest\r\n\r\n");
}

static void cmd_get(const char* target) {
    uint32_t ip;
    uint16_t port;
    const char* path;
    if (!parse_target(target, &ip, &port, &path)) {
        print_line("bad target", "", 0);
        return;
    }
    uint8_t* buf = (uint8_t*) gt_mem_map(RECV_CHUNK, GT_MEM_READ | GT_MEM_WRITE);
    static http_progress h;
    http_init(&h);
    uint64_t start = gt_get_ticks();
    int sock = gt_socket_create(GT_SOCKET_STREAM);
    if (sock < 0 || !gt_socket_connect(sock, ip, port)) {
        print_line("get: connect failed", "", 0);
        return;
    }
    char request[192];
    build_request(request, sizeof(request), path);
    if (gt_socket_send(sock, (const uint8_t*) request, (uint16_t) str_len(request)) <= 0) {
        print_line("get: send failed", "", 0);
        gt_socket_close(sock);
        return;
    }
    for (;;) {
        int n = gt_socket_receive(sock, buf, RECV_CHUNK);
        if (n <= 0) {
            if (n != 0) {
                print_line("get: receive ended with=0x", "", (uint64_t) (int64_t) n);
            }
            break;
        }
        http_feed(&h, buf, (size_t) n);
    }
    uint64_t ticks = gt_get_ticks() - start;
    gt_socket_close(sock);
    http_report(&h, "get", ticks);
}

// par: PAR_COUNT downloads at once over non-blocking sockets, one
// gt_socket_poll() loop driving all of them.
#define PAR_COUNT 8

enum { PHASE_CONNECTING, PHASE_SENDING, PHASE_RECEIVING, PHASE_DONE, PHASE_FAILED };

typedef struct {
    int sock;
    int phase;
    char request[96];
    uint32_t request_len;
    uint32_t sent;
    bool got_data;
    int fail_phase;    // where it failed, and the call's result
    int64_t fail_value;
    http_progress http;
} par_conn;

static void par_fail(par_conn* c, int64_t value) {
    c->fail_phase = c->phase;
    c->fail_value = value;
    c->phase = PHASE_FAILED;
}

static par_conn g_par[PAR_COUNT];

static void cmd_par(const char* target) {
    uint32_t ip;
    uint16_t port;
    const char* prefix;
    if (!parse_target(target, &ip, &port, &prefix)) {
        print_line("bad target", "", 0);
        return;
    }
    uint8_t* buf = (uint8_t*) gt_mem_map(RECV_CHUNK, GT_MEM_READ | GT_MEM_WRITE);
    uint64_t start = gt_get_ticks();
    for (int i = 0; i < PAR_COUNT; i++) {
        par_conn* c = &g_par[i];
        char path[48];
        char digit[2] = {(char) ('1' + i), 0};
        join(path, sizeof(path), prefix, digit, ".bin");
        build_request(c->request, sizeof(c->request), path);
        c->request_len = (uint32_t) str_len(c->request);
        c->sent = 0;
        c->got_data = false;
        http_init(&c->http);
        c->sock = gt_socket_create(GT_SOCKET_STREAM);
        c->phase = PHASE_CONNECTING;
        if (c->sock < 0 || !gt_socket_set_nonblocking(c->sock, true)) {
            par_fail(c, c->sock);
            continue;
        }
        int r = gt_socket_connect_start(c->sock, ip, port);
        if (r == 0) {
            c->phase = PHASE_SENDING;
        } else if (r != GT_SOCKET_WOULD_BLOCK) {
            par_fail(c, r);
        }
    }
    uint64_t polls = 0;
    uint32_t max_receiving = 0;  // connections mid-transfer at the same time
    for (;;) {
        gt_poll_entry entries[PAR_COUNT];
        int index[PAR_COUNT];
        uint32_t n = 0;
        for (int i = 0; i < PAR_COUNT; i++) {
            par_conn* c = &g_par[i];
            if (c->phase == PHASE_DONE || c->phase == PHASE_FAILED) {
                continue;
            }
            entries[n].handle = c->sock;
            entries[n].events = c->phase == PHASE_RECEIVING ? GT_POLL_IN : GT_POLL_OUT;
            entries[n].revents = 0;
            index[n] = i;
            n++;
        }
        if (n == 0) {
            break;
        }
        polls++;
        int ready = gt_socket_poll(entries, n, 3000);
        if (ready <= 0) {
            print_line("par: poll timed out or failed=0x", "", (uint64_t) (int64_t) ready);
            break;
        }
        for (uint32_t e = 0; e < n; e++) {
            par_conn* c = &g_par[index[e]];
            uint16_t rev = entries[e].revents;
            if (rev == 0) {
                continue;
            }
            if (c->phase == PHASE_CONNECTING) {
                if (rev & GT_POLL_ERR) {
                    par_fail(c, rev);
                } else {
                    c->phase = PHASE_SENDING;
                }
            }
            if (c->phase == PHASE_SENDING) {
                int s = gt_socket_send(c->sock, (const uint8_t*) c->request + c->sent,
                                       (uint16_t) (c->request_len - c->sent));
                if (s > 0) {
                    c->sent += (uint32_t) s;
                } else if (s != GT_SOCKET_WOULD_BLOCK) {
                    par_fail(c, s);
                }
                if (c->sent == c->request_len) {
                    c->phase = PHASE_RECEIVING;
                }
                continue;
            }
            if (c->phase == PHASE_RECEIVING) {
                // One read per ready socket per round: every connection
                // gets its turn instead of the first one draining to the end.
                int r = gt_socket_receive(c->sock, buf, RECV_CHUNK);
                if (r > 0) {
                    c->got_data = true;
                    http_feed(&c->http, buf, (size_t) r);
                } else if (r == 0) {
                    c->phase = PHASE_DONE;
                } else if (r != GT_SOCKET_WOULD_BLOCK) {
                    par_fail(c, r);
                }
            }
        }
        uint32_t receiving = 0;
        for (int i = 0; i < PAR_COUNT; i++) {
            if (g_par[i].phase == PHASE_RECEIVING && g_par[i].got_data) {
                receiving++;
            }
        }
        if (receiving > max_receiving) {
            max_receiving = receiving;
        }
    }
    uint64_t ticks = gt_get_ticks() - start;
    uint32_t done = 0;
    uint64_t total = 0;
    for (int i = 0; i < PAR_COUNT; i++) {
        par_conn* c = &g_par[i];
        char tag[16];
        char digit[2] = {(char) ('1' + i), 0};
        join(tag, sizeof(tag), "par ", digit, NULL);
        if (c->phase == PHASE_DONE) {
            done++;
            total += c->http.body_bytes;
            http_report(&c->http, tag, 0);
        } else {
            print_line(tag, " failed in phase=0x", (uint64_t) c->fail_phase);
            print_line(tag, " failed with=0x", (uint64_t) c->fail_value);
        }
        gt_socket_close(c->sock);
    }
    print_line("par: completed=0x", "", done);
    print_line("par: max transferring at once=0x", "", max_receiving);
    print_line("par: total body bytes=0x", "", total);
    print_line("par: polls=0x", "", polls);
    print_line("par: ticks=0x", "", ticks);
}

static int hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// RFC 4291 2.2 text form, with at most one "::". Stops at end or ' '.
static bool parse_ipv6(const char* s, uint8_t* out) {
    uint16_t head[8], tail[8];
    int nh = 0, nt = 0;
    bool gap = false;
    if (s[0] == ':' && s[1] == ':') {
        gap = true;
        s += 2;
    }
    while (*s && *s != ' ') {
        uint32_t v = 0;
        int digits = 0;
        while (hex_value(*s) >= 0 && digits < 4) {
            v = v * 16 + (uint32_t) hex_value(*s++);
            digits++;
        }
        if (digits == 0 || nh + nt == 8) {
            return false;
        }
        if (gap) {
            tail[nt++] = (uint16_t) v;
        } else {
            head[nh++] = (uint16_t) v;
        }
        if (*s == ':') {
            s++;
            if (*s == ':') {
                if (gap) {
                    return false;
                }
                gap = true;
                s++;
            } else if (*s == 0 || *s == ' ') {
                return false;
            }
        }
    }
    if ((!gap && nh != 8) || (gap && nh + nt > 7)) {
        return false;
    }
    uint16_t words[8];
    for (int i = 0; i < 8; i++) {
        words[i] = 0;
    }
    for (int i = 0; i < nh; i++) {
        words[i] = head[i];
    }
    for (int i = 0; i < nt; i++) {
        words[8 - nt + i] = tail[i];
    }
    for (int i = 0; i < 8; i++) {
        out[2 * i] = (uint8_t) (words[i] >> 8);
        out[2 * i + 1] = (uint8_t) words[i];
    }
    return true;
}

// get6 <ipv6-or-name> <port> <path>: the same download as `get`, over
// TCP/IPv6 (a name is resolved with AAAA).
static void cmd_get6(const char* args) {
    char host[64];
    size_t i = 0;
    while (args[i] && args[i] != ' ' && i + 1 < sizeof(host)) {
        host[i] = args[i];
        i++;
    }
    host[i] = 0;
    const char* rest = args[i] == ' ' ? args + i + 1 : "";
    uint32_t port = 0;
    while (*rest >= '0' && *rest <= '9') {
        port = port * 10 + (uint32_t) (*rest++ - '0');
    }
    const char* path = *rest == ' ' ? rest + 1 : "/";
    uint8_t addr[16];
    bool literal = false;
    for (size_t k = 0; host[k]; k++) {
        if (host[k] == ':') {
            literal = true;
        }
    }
    if (!(literal ? parse_ipv6(host, addr) : gt_dns_resolve6(host, addr)) || port == 0 || port > 65535) {
        print_line("get6: bad address or port", "", 0);
        return;
    }
    uint8_t* buf = (uint8_t*) gt_mem_map(RECV_CHUNK, GT_MEM_READ | GT_MEM_WRITE);
    static http_progress h;
    http_init(&h);
    uint64_t start = gt_get_ticks();
    int sock = gt_socket_create(GT_SOCKET_STREAM);
    if (sock < 0 || gt_socket_connect6(sock, addr, (uint16_t) port) != 0) {
        print_line("get6: connect failed", "", 0);
        return;
    }
    char request[192];
    join(request, sizeof(request), "GET ", path, " HTTP/1.0\r\nHost: ");
    size_t n = str_len(request);
    join(request + n, sizeof(request) - n, host, "\r\nUser-Agent: MiniC-OS nettest\r\n\r\n", NULL);
    if (gt_socket_send(sock, (const uint8_t*) request, (uint16_t) str_len(request)) <= 0) {
        print_line("get6: send failed", "", 0);
        gt_socket_close(sock);
        return;
    }
    for (;;) {
        int r = gt_socket_receive(sock, buf, RECV_CHUNK);
        if (r <= 0) {
            break;
        }
        http_feed(&h, buf, (size_t) r);
    }
    uint64_t ticks = gt_get_ticks() - start;
    gt_socket_close(sock);
    http_report(&h, "get6", ticks);
}

static char hex_digit(uint8_t v) {
    return (char) (v < 10 ? '0' + v : 'a' + v - 10);
}

// dns <name>: A and AAAA through the net service.
static void cmd_dns(const char* name) {
    uint32_t ip;
    bool ok4 = gt_dns_resolve(name, &ip);
    print_line("dns A ok=0x", "", ok4);
    if (ok4) {
        print_line("dns A=0x", "", ip);
    }
    uint8_t addr[16];
    bool ok6 = gt_dns_resolve6(name, addr);
    print_line("dns AAAA ok=0x", "", ok6);
    if (ok6) {
        char text[48];
        int n = 0;
        for (int i = 0; i < 16; i++) {
            text[n++] = hex_digit(addr[i] >> 4);
            text[n++] = hex_digit(addr[i] & 15);
            if (i % 2 == 1 && i < 15) {
                text[n++] = ':';
            }
        }
        text[n] = 0;
        print_line("dns AAAA=", text, 0);
    }
}

// dnsfake <ip>:<port> <name>: proc/lib/dns straight at a test server
// (tools/dns_test/fake_dns.py) that answers with forged replies first.
static int fake_send(void* ctx, const uint8_t* data, size_t len) {
    return gt_socket_send(*(int*) ctx, data, (uint16_t) len);
}

static int fake_recv(void* ctx, uint8_t* buf, size_t len) {
    gt_poll_entry e;
    e.handle = *(int*) ctx;
    e.events = GT_POLL_IN;
    e.revents = 0;
    if (gt_socket_poll(&e, 1, 200) <= 0) {
        return 0;
    }
    int n = gt_socket_receive(e.handle, buf, (uint32_t) len);
    return n > 0 ? n : 0;
}

static bool fake_random(uint8_t* buf, size_t len) {
    return gt_random(buf, (uint32_t) len);
}

static void cmd_dnsfake(const char* args) {
    uint32_t ip;
    uint16_t port;
    const char* rest;
    // parse_target wants a '/' after the port: accept "ip:port name".
    char target[40];
    size_t i = 0;
    while (args[i] && args[i] != ' ' && i + 2 < sizeof(target)) {
        target[i] = args[i];
        i++;
    }
    target[i] = '/';
    target[i + 1] = 0;
    const char* name = args[i] == ' ' ? args + i + 1 : "";
    if (!parse_target(target, &ip, &port, &rest)) {
        print_line("bad target", "", 0);
        return;
    }
    int sock = gt_socket_create(GT_SOCKET_DGRAM);
    if (sock < 0 || !gt_socket_set_nonblocking(sock, true) || !gt_socket_connect(sock, ip, port)) {
        print_line("dnsfake: socket failed", "", 0);
        return;
    }
    dns_transport t;
    t.send = fake_send;
    t.recv = fake_recv;
    t.ctx = &sock;
    t.random = fake_random;
    t.attempts = 3;
    uint8_t addr[16];
    uint32_t ttl = 0, ignored = 0;
    dns_result r = dns_resolve(&t, name, DNS_TYPE_A, addr, &ttl, &ignored);
    gt_socket_close(sock);
    print_line("dnsfake result: ", dns_result_string(r), (uint64_t) r);
    print_line("dnsfake replies ignored=0x", "", ignored);
    if (r == DNS_OK) {
        print_line("dnsfake A=0x", "", GT_IP(addr[0], addr[1], addr[2], addr[3]));
    }
}

// sockquota: open stream sockets until the kernel refuses - the
// per-process limit - then close them all.
static void cmd_sockquota(void) {
    int handles[40];
    int n = 0;
    while (n < 40) {
        int h = gt_socket_create(GT_SOCKET_STREAM);
        if (h < 0) {
            break;
        }
        handles[n++] = h;
    }
    print_line("sockquota: sockets opened before refusal=0x", "", (uint64_t) n);
    for (int i = 0; i < n; i++) {
        gt_socket_close(handles[i]);
    }
    int again = gt_socket_create(GT_SOCKET_STREAM);
    print_line("sockquota: one more after closing ok=0x", "", again >= 0);
    gt_socket_close(again);
}

// udpbig <ip>:<port>: asks a test server (tools/net_test/udp_big.py) for
// one 4000-byte datagram - more than a frame, so it arrives in IPv4
// fragments and must come back reassembled, byte i == (i * 13) & 0xFF.
static void cmd_udpbig(const char* args) {
    char target[40];
    size_t i = 0;
    while (args[i] && args[i] != ' ' && i + 2 < sizeof(target)) {
        target[i] = args[i];
        i++;
    }
    target[i] = '/';
    target[i + 1] = 0;
    uint32_t ip;
    uint16_t port;
    const char* rest;
    if (!parse_target(target, &ip, &port, &rest)) {
        print_line("bad target", "", 0);
        return;
    }
    int sock = gt_socket_create(GT_SOCKET_DGRAM);
    if (sock < 0 || !gt_socket_connect(sock, ip, port)) {
        print_line("udpbig: socket failed", "", 0);
        return;
    }
    static uint8_t buf[8192];
    gt_socket_send(sock, (const uint8_t*) "big", 3);
    int n = gt_socket_receive(sock, buf, sizeof(buf));
    gt_socket_close(sock);
    bool pattern = n == 4000;
    for (int k = 0; pattern && k < n; k++) {
        pattern = buf[k] == (uint8_t) (k * 13);
    }
    print_line("udpbig: bytes=0x", "", (uint64_t) (int64_t) n);
    print_line("udpbig: pattern ok=0x", "", pattern);
}

// connect <ip>:<port> | connect6 <ip6> <port>: one blocking connect,
// its result and how long it took (an ICMP unreachable ends it at once).
static void cmd_connect(const char* args, bool six) {
    int sock = gt_socket_create(GT_SOCKET_STREAM);
    uint64_t start = gt_get_ticks();
    int r = -1;
    if (six) {
        uint8_t addr[16];
        char host[64];
        size_t i = 0;
        while (args[i] && args[i] != ' ' && i + 1 < sizeof(host)) {
            host[i] = args[i];
            i++;
        }
        host[i] = 0;
        uint32_t port = 0;
        for (const char* p = args + i + (args[i] == ' '); *p >= '0' && *p <= '9'; p++) {
            port = port * 10 + (uint32_t) (*p - '0');
        }
        if (parse_ipv6(host, addr)) {
            r = gt_socket_connect6(sock, addr, (uint16_t) port);
        }
    } else {
        char target[40];
        size_t i = 0;
        while (args[i] && i + 2 < sizeof(target)) {
            target[i] = args[i];
            i++;
        }
        target[i] = '/';
        target[i + 1] = 0;
        uint32_t ip;
        uint16_t port;
        const char* rest;
        if (parse_target(target, &ip, &port, &rest)) {
            r = gt_socket_connect(sock, ip, port) ? 0 : -1;
        }
    }
    print_line("connect: result=0x", "", (uint64_t) (int64_t) r);
    print_line("connect: ticks=0x", "", gt_get_ticks() - start);
    gt_socket_close(sock);
}

// udp6 <ip6> <port>: UDP over IPv6 against an echo server - sendto6 and
// recvfrom6 (the sender must be the server), then connect6 + send/receive.
static void cmd_udp6(const char* args) {
    char host[64];
    size_t i = 0;
    while (args[i] && args[i] != ' ' && i + 1 < sizeof(host)) {
        host[i] = args[i];
        i++;
    }
    host[i] = 0;
    uint32_t port = 0;
    for (const char* p = args + i + (args[i] == ' '); *p >= '0' && *p <= '9'; p++) {
        port = port * 10 + (uint32_t) (*p - '0');
    }
    uint8_t addr[16];
    if (!parse_ipv6(host, addr) || port == 0 || port > 65535) {
        print_line("udp6: bad address or port", "", 0);
        return;
    }
    int sock = gt_socket_create(GT_SOCKET_DGRAM);
    const char* hello = "hello over udp6";
    int sent = gt_socket_sendto6(sock, (const uint8_t*) hello, (uint32_t) str_len(hello), addr, (uint16_t) port);
    uint8_t buf[256];
    uint8_t family = 0, from[16];
    uint16_t from_port = 0;
    int got = gt_socket_recvfrom6(sock, buf, sizeof(buf), &family, from, &from_port);
    bool echo = got == sent && got > 0;
    for (int k = 0; echo && k < got; k++) {
        echo = buf[k] == (uint8_t) hello[k];
    }
    bool sender = family == 6 && from_port == port;
    for (int k = 0; sender && k < 16; k++) {
        sender = from[k] == addr[k];
    }
    print_line("udp6: sendto6 bytes=0x", "", (uint64_t) (int64_t) sent);
    print_line("udp6: echo exact=0x", "", echo);
    print_line("udp6: sender is the server=0x", "", sender);
    gt_socket_close(sock);

    sock = gt_socket_create(GT_SOCKET_DGRAM);
    int c = gt_socket_connect6(sock, addr, (uint16_t) port);
    int s2 = gt_socket_send(sock, (const uint8_t*) "connected udp6", 14);
    int r2 = gt_socket_receive(sock, buf, sizeof(buf));
    print_line("udp6: connect6/send/receive ok=0x", "", c == 0 && s2 == 14 && r2 == 14);
    gt_socket_close(sock);
}

// keepalive <ip>:<port>/<path>: connects to an HTTP server, turns
// keepalive on at 1 s, stays silent for 5 s (the background net task
// sends the probes; `tcpstat` shows how many), then makes a request on
// the same connection - it must still be alive.
static void cmd_keepalive(const char* target) {
    uint32_t ip;
    uint16_t port;
    const char* path;
    if (!parse_target(target, &ip, &port, &path)) {
        print_line("bad target", "", 0);
        return;
    }
    int sock = gt_socket_create(GT_SOCKET_STREAM);
    if (sock < 0 || !gt_socket_connect(sock, ip, port)) {
        print_line("keepalive: connect failed", "", 0);
        return;
    }
    bool set = gt_socket_set_keepalive(sock, 1);
    bool refused = !gt_socket_set_keepalive(-1, 1);
    gt_sleep_ticks(500);
    static char request[256];
    build_request(request, sizeof(request), path);
    int sent = gt_socket_send(sock, (const uint8_t*) request, (uint32_t) str_len(request));
    static uint8_t buf[512];
    int n = gt_socket_receive(sock, buf, sizeof(buf));
    bool http = n >= 12 && buf[0] == 'H' && buf[1] == 'T' && buf[2] == 'T' && buf[3] == 'P' && buf[9] == '2';
    print_line("keepalive: set ok=0x", "", set);
    print_line("keepalive: bad handle refused=0x", "", refused);
    print_line("keepalive: request after idle sent=0x", "", sent > 0);
    print_line("keepalive: 2xx answer on the same connection=0x", "", http);
    gt_socket_close(sock);
}

// sockshare: a socket's lifetime with more than one reference to it.
//  1. Two handles to one socket (granted to ourselves): closing one leaves
//     the socket alive - its port stays taken - until the other closes.
//  2. A thread blocked in receive while another thread closes the socket
//     and opens a new one (which takes the same slot): the receive ends
//     at once instead of waiting on the new socket.
static volatile int g_share_sock = -1;
static volatile int64_t g_share_result;
static volatile uint64_t g_share_ticks;
static volatile bool g_share_done;

static void share_receiver(void) {
    uint8_t buf[64];
    uint64_t start = gt_get_ticks();
    g_share_result = gt_socket_receive(g_share_sock, buf, sizeof(buf));
    g_share_ticks = gt_get_ticks() - start;
    g_share_done = true;
    gt_thread_exit();
}

static void cmd_sockshare(void) {
    int h1 = gt_socket_create(GT_SOCKET_DGRAM);
    bool bound = gt_socket_bind(h1, 40001);
    int me = (int) gt_thread_query(GT_THREAD_SELF, GT_THREAD_TASK_INDEX);
    int h2 = gt_handle_grant(h1, (uint64_t) me);
    gt_socket_close(h1);
    int h3 = gt_socket_create(GT_SOCKET_DGRAM);
    bool taken = !gt_socket_bind(h3, 40001);
    gt_socket_close(h2);
    bool freed = gt_socket_bind(h3, 40001);
    gt_socket_close(h3);
    print_line("sockshare: second handle granted=0x", "", bound && h2 >= 0);
    print_line("sockshare: port still taken after closing one handle=0x", "", taken);
    print_line("sockshare: port free after closing the last=0x", "", freed);
    int dhcp = gt_socket_create(GT_SOCKET_DGRAM);
    print_line("sockshare: program bind to port 68 refused=0x", "", !gt_socket_bind(dhcp, 68));
    gt_socket_close(dhcp);

    g_share_sock = gt_socket_create(GT_SOCKET_DGRAM);
    gt_socket_bind(g_share_sock, 40002);
    int t = gt_thread_create((uint64_t) &share_receiver);
    gt_sleep_ticks(50);  // the receiver is blocked by now
    gt_socket_close(g_share_sock);
    int other = gt_socket_create(GT_SOCKET_DGRAM);  // the lowest free slot: the one just closed
    gt_socket_bind(other, 40003);
    gt_thread_join(t);
    gt_socket_close(other);
    print_line("sockshare: receive ended by the close=0x", "", g_share_done && g_share_result < 0);
    print_line("sockshare: receive ticks after start=0x", "", g_share_ticks);
}

// Ticks per 5 RTC seconds, so tick counts above convert to real time.
static void cmd_clock(void) {
    uint8_t h = 0, m = 0, s0 = 0, s = 0;
    gt_get_time(&h, &m, &s0);
    do {
        gt_get_time(&h, &m, &s);
    } while (s == s0);  // wait for a second boundary
    uint64_t start = gt_get_ticks();
    uint8_t target = (uint8_t) ((s + 5) % 60);
    do {
        gt_get_time(&h, &m, &s);
    } while (s != target);
    print_line("ticks per 5 rtc seconds=0x", "", gt_get_ticks() - start);
}

__attribute__((section(".text.start"))) void _start(void) {
    char args[96];
    if (gt_env_get("NET_ARGS", args, sizeof(args)) < 0) {
        args[0] = 0;
    }
    if (starts_with(args, "clock")) {
        cmd_clock();
    } else if (starts_with(args, "dnsfake ")) {
        cmd_dnsfake(args + 8);
    } else if (starts_with(args, "dns ")) {
        cmd_dns(args + 4);
    } else if (starts_with(args, "udp6 ")) {
        cmd_udp6(args + 5);
    } else if (starts_with(args, "connect6 ")) {
        cmd_connect(args + 9, true);
    } else if (starts_with(args, "connect ")) {
        cmd_connect(args + 8, false);
    } else if (starts_with(args, "keepalive ")) {
        cmd_keepalive(args + 10);
    } else if (starts_with(args, "sockshare")) {
        cmd_sockshare();
    } else if (starts_with(args, "sockquota")) {
        cmd_sockquota();
    } else if (starts_with(args, "udpbig ")) {
        cmd_udpbig(args + 7);
    } else if (starts_with(args, "get6 ")) {
        cmd_get6(args + 5);
    } else if (starts_with(args, "par ")) {
        cmd_par(args + 4);
    } else if (starts_with(args, "get ")) {
        cmd_get(args + 4);
    } else {
        print_line("usage: nettest get <ip>:<port>/<path>", "", 0);
    }
    print_line("done", "", 0);
    exit_now();
}
