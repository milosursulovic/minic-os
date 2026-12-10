// The "net" service (Faza I points 10/11) - hostname resolution in
// userspace, over the named port "net" (proc/gui_toolkit/services.h has
// the protocol and the gt_dns_resolve()/gt_dns_resolve6()/
// gt_socket_tcp_connect() clients).
//
// The resolver itself is proc/lib/dns/ (A and AAAA, checked on the host
// against crafted replies); this file gives it a transport - an ordinary
// UDP socket, the same Socket syscalls any program has, connected to the
// DNS server the kernel's network configuration names (syscall 130) - and
// a cache. The kernel keeps its own resolver (kernel/net/dns) only for
// kernel-internal users; programs resolve through here. DHCP still runs in
// the kernel - it has to configure the stack before any socket can exist.
//
// The port is gated on syscall 119 (socket create): a process whose
// sandbox forbids networking can't connect, so it can't resolve names
// through this service either.
//
// Each query has a random ID (gt_random) and goes out from a random source
// port (the kernel picks one per datagram socket), and a reply counts only
// if it echoes our question - so an off-path attacker must guess 32 bits
// to slip a forged address into the cache (RFC 5452).
//
// _start must be at offset 0 - same .text.start + ring3.ld requirement
// as every flat-loaded program.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../gui_toolkit.h"
#include "../../lib/dns/dns.h"

#define DNS_PORT 53
#define DNS_ATTEMPTS 3
#define DNS_WAIT_TICKS 200      // per attempt
#define CACHE_SLOTS 16
#define TICKS_PER_SECOND 100
#define CACHE_TTL_CAP_SECONDS 300

typedef struct {
    bool used;
    uint16_t type;
    char name[NET_HOSTNAME_MAX + 1];
    uint8_t addr[16];
    uint64_t expires_tick;
} cache_entry;

static cache_entry g_cache[CACHE_SLOTS];
static uint32_t g_next_cache_slot;

static bool name_equal(const char* a, const char* b) {
    int i = 0;
    while (a[i] != '\0' && a[i] == b[i]) {
        i = i + 1;
    }
    return a[i] == b[i];
}

static size_t addr_len(uint16_t type) {
    return type == DNS_TYPE_AAAA ? 16 : 4;
}

static bool cache_lookup(const char* name, uint16_t type, uint8_t* addr_out) {
    uint64_t now = gt_get_ticks();
    for (int i = 0; i < CACHE_SLOTS; i++) {
        cache_entry* e = &g_cache[i];
        if (e->used && e->type == type && now < e->expires_tick && name_equal(e->name, name)) {
            for (size_t k = 0; k < addr_len(type); k++) {
                addr_out[k] = e->addr[k];
            }
            return true;
        }
    }
    return false;
}

static void cache_store(const char* name, uint16_t type, const uint8_t* addr, uint32_t ttl_seconds) {
    if (ttl_seconds == 0) {
        return;  // the server said not to cache it
    }
    if (ttl_seconds > CACHE_TTL_CAP_SECONDS) {
        ttl_seconds = CACHE_TTL_CAP_SECONDS;
    }
    cache_entry* e = &g_cache[g_next_cache_slot % CACHE_SLOTS];
    g_next_cache_slot = g_next_cache_slot + 1;
    int i = 0;
    while (name[i] != '\0') {
        e->name[i] = name[i];
        i = i + 1;
    }
    e->name[i] = '\0';
    e->type = type;
    for (size_t k = 0; k < addr_len(type); k++) {
        e->addr[k] = addr[k];
    }
    e->expires_tick = gt_get_ticks() + (uint64_t) ttl_seconds * TICKS_PER_SECOND;
    e->used = true;
}

// proc/lib/dns's transport over a connected, non-blocking UDP socket.
static int udp_send(void* ctx, const uint8_t* data, size_t len) {
    return gt_socket_send(*(int*) ctx, data, (uint16_t) len);
}

static int udp_recv(void* ctx, uint8_t* buf, size_t len) {
    gt_poll_entry e;
    e.handle = *(int*) ctx;
    e.events = GT_POLL_IN;
    e.revents = 0;
    if (gt_socket_poll(&e, 1, DNS_WAIT_TICKS) <= 0) {
        return 0;
    }
    int n = gt_socket_receive(e.handle, buf, (uint32_t) len);
    return n > 0 ? n : 0;
}

static bool random_bytes(uint8_t* buf, size_t len) {
    return gt_random(buf, (uint32_t) len);
}

static bool resolve(const char* name, uint16_t type, uint8_t* addr_out) {
    gt_net_config config;
    if (!gt_get_net_config(&config) || config.dns == 0) {
        return false;
    }
    int sock = gt_socket_create(GT_SOCKET_DGRAM);
    if (sock < 0) {
        return false;
    }
    bool found = false;
    // Connected: the kernel then only hands this socket datagrams from
    // the DNS server's own address and port.
    if (gt_socket_set_nonblocking(sock, true) && gt_socket_connect(sock, config.dns, DNS_PORT)) {
        dns_transport t;
        t.send = udp_send;
        t.recv = udp_recv;
        t.ctx = &sock;
        t.random = random_bytes;
        t.attempts = DNS_ATTEMPTS;
        uint32_t ttl = 0;
        if (dns_resolve(&t, name, type, addr_out, &ttl, NULL) == DNS_OK) {
            cache_store(name, type, addr_out, ttl);
            found = true;
        }
    }
    gt_socket_close(sock);
    return found;
}

__attribute__((section(".text.start")))
void _start(void) {
    int port = gt_port_create("net", 119);  // gate: callers must be allowed to create sockets
    if (port < 0) {
        gt_syscall(12, 0, 0, 0);  // couldn't claim the name - exit, the service manager decides
    }
    for (;;) {
        uint8_t request[GT_PORT_MSG_MAX];
        uint32_t call_id;
        int client;
        int n = gt_port_receive(port, request, sizeof(request) - 1, &call_id, &client);
        if (n < 1) {
            continue;
        }
        bool six = request[0] == NET_OP_RESOLVE6;
        if ((request[0] != NET_OP_RESOLVE && !six) || n < 2 || n - 1 > NET_HOSTNAME_MAX) {
            gt_resolve_reply r;
            r.ok = 0;
            r.from_cache = 0;
            r.ip = 0;
            gt_port_reply(port, call_id, &r, sizeof(r));
            continue;
        }
        request[n] = 0;
        char* name = (char*) &request[1];
        uint16_t type = six ? DNS_TYPE_AAAA : DNS_TYPE_A;
        uint8_t addr[16];
        bool cached = cache_lookup(name, type, addr);
        bool ok = cached || resolve(name, type, addr);
        if (six) {
            gt_resolve6_reply r;
            r.ok = ok;
            r.from_cache = cached;
            for (int k = 0; k < 16; k++) {
                r.addr[k] = ok ? addr[k] : 0;
            }
            gt_port_reply(port, call_id, &r, sizeof(r));
        } else {
            gt_resolve_reply r;
            r.ok = ok;
            r.from_cache = cached;
            r.ip = ok ? GT_IP(addr[0], addr[1], addr[2], addr[3]) : 0;
            gt_port_reply(port, call_id, &r, sizeof(r));
        }
    }
}
