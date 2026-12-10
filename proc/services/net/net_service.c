// The "net" service (Faza I points 10/11) - hostname resolution in
// userspace, over the named port "net" (proc/gui_toolkit/services.h has
// the protocol and the gt_dns_resolve()/gt_socket_tcp_connect() clients).
//
// A from-scratch DNS client (RFC 1035) on top of an ordinary UDP socket
// - the same Socket syscalls any program has - talking to the DNS
// server the kernel's network configuration names (syscall 130). The
// kernel keeps its own resolver (kernel/net/dns) only for kernel-internal
// users (the shell's `dns`/`tcp`/`tlsfetch`, http_fetch); programs resolve
// through here. DHCP still runs in the kernel - it has to configure the
// stack before any socket can exist.
//
// The port is gated on syscall 119 (socket create): a process whose
// sandbox forbids networking can't connect, so it can't resolve names
// through this service either.
//
// Caches up to CACHE_SLOTS answers, honoring each record's TTL (capped).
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

#define DNS_PORT 53
#define DNS_TYPE_A 1
#define DNS_CLASS_IN 1
#define DNS_MAX_PACKET 512
#define DNS_ATTEMPTS 2
#define CACHE_SLOTS 8
#define TICKS_PER_SECOND 100
#define CACHE_TTL_CAP_SECONDS 300

typedef struct {
    bool used;
    char name[NET_HOSTNAME_MAX + 1];
    uint32_t ip;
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

static bool cache_lookup(const char* name, uint32_t* ip_out) {
    uint64_t now = gt_get_ticks();
    int i = 0;
    while (i < CACHE_SLOTS) {
        if (g_cache[i].used && now < g_cache[i].expires_tick && name_equal(g_cache[i].name, name)) {
            *ip_out = g_cache[i].ip;
            return true;
        }
        i = i + 1;
    }
    return false;
}

static void cache_store(const char* name, uint32_t ip, uint32_t ttl_seconds) {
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
    e->ip = ip;
    e->expires_tick = gt_get_ticks() + (uint64_t) ttl_seconds * TICKS_PER_SECOND;
    e->used = true;
}

// Writes the query for `name` into out; returns its length, or 0 if the
// name isn't a valid dotted hostname (empty label, label > 63, bad char).
static uint32_t build_query(const char* name, uint16_t id, uint8_t* out) {
    out[0] = (uint8_t) (id >> 8);
    out[1] = (uint8_t) id;
    out[2] = 0x01;  // RD: recursion desired
    out[3] = 0x00;
    out[4] = 0;
    out[5] = 1;  // QDCOUNT = 1
    int k = 6;
    while (k < 12) {
        out[k] = 0;  // ANCOUNT/NSCOUNT/ARCOUNT
        k = k + 1;
    }
    uint32_t at = 12;
    int i = 0;
    for (;;) {
        uint32_t len_at = at;
        at = at + 1;
        uint32_t label_len = 0;
        while (name[i] != '\0' && name[i] != '.') {
            char c = name[i];
            bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-';
            if (!ok || label_len >= 63) {
                return 0;
            }
            out[at] = (uint8_t) c;
            at = at + 1;
            label_len = label_len + 1;
            i = i + 1;
        }
        if (label_len == 0) {
            return 0;
        }
        out[len_at] = (uint8_t) label_len;
        if (name[i] == '\0') {
            break;
        }
        i = i + 1;  // skip '.'
    }
    out[at] = 0;  // root label
    out[at + 1] = 0;
    out[at + 2] = DNS_TYPE_A;
    out[at + 3] = 0;
    out[at + 4] = DNS_CLASS_IN;
    return at + 5;
}

// Advances past one (possibly compressed) name; returns the offset just
// after it, or 0 if it runs off the end of the packet.
static uint32_t skip_name(const uint8_t* p, uint32_t len, uint32_t at) {
    uint32_t hops = 0;
    while (at < len && hops < 128) {
        uint8_t b = p[at];
        if (b == 0) {
            return at + 1;
        }
        if ((b & 0xC0) == 0xC0) {
            return at + 2 <= len ? at + 2 : 0;  // a pointer always ends the name here
        }
        at = at + 1 + b;
        hops = hops + 1;
    }
    return 0;
}

static uint16_t read16(const uint8_t* p, uint32_t at) {
    return (uint16_t) (((uint16_t) p[at] << 8) | p[at + 1]);
}

static uint8_t lower(uint8_t c) {
    return c >= 'A' && c <= 'Z' ? (uint8_t) (c + 32) : c;
}

// First A record answering `query`. Every offset is bounds-checked
// against what actually arrived - the packet is untrusted network input.
static bool parse_reply(const uint8_t* p, uint32_t len, const uint8_t* query, uint32_t query_len, uint32_t* ip_out,
                        uint32_t* ttl_out) {
    if (len < query_len || read16(p, 0) != read16(query, 0) || (p[2] & 0x80) == 0 || (p[2] & 0x02) != 0 ||
        (p[3] & 0x0F) != 0 || read16(p, 4) != 1) {
        return false;  // too short, someone else's id, not a response, truncated, an error rcode
    }
    // The one question must be ours (names compare case-insensitively).
    uint32_t i = 12;
    while (i < query_len) {
        if (lower(p[i]) != lower(query[i])) {
            return false;
        }
        i = i + 1;
    }
    uint16_t ancount = read16(p, 6);
    uint32_t at = query_len;
    uint16_t a = 0;
    while (a < ancount) {
        at = skip_name(p, len, at);
        if (at == 0 || at + 10 > len) {
            return false;
        }
        uint16_t type = read16(p, at);
        uint16_t klass = read16(p, at + 2);
        uint32_t ttl = ((uint32_t) p[at + 4] << 24) | ((uint32_t) p[at + 5] << 16) | ((uint32_t) p[at + 6] << 8) | p[at + 7];
        uint16_t rdlength = read16(p, at + 8);
        at = at + 10;
        if (at + rdlength > len) {
            return false;
        }
        if (type == DNS_TYPE_A && klass == DNS_CLASS_IN && rdlength == 4) {
            *ip_out = GT_IP(p[at], p[at + 1], p[at + 2], p[at + 3]);
            *ttl_out = ttl;
            return true;
        }
        at = at + rdlength;  // CNAME etc. - keep looking
        a = a + 1;
    }
    return false;
}

static bool resolve(const char* name, uint32_t* ip_out) {
    gt_net_config config;
    if (!gt_get_net_config(&config) || config.dns == 0) {
        return false;
    }
    uint8_t query[DNS_MAX_PACKET];
    uint16_t id;
    if (!gt_random(&id, sizeof(id))) {
        return false;
    }
    uint32_t query_len = build_query(name, id, query);
    if (query_len == 0) {
        return false;
    }
    int sock = gt_socket_create(GT_SOCKET_DGRAM);
    if (sock < 0) {
        return false;
    }
    // Connected: the kernel then only hands this socket datagrams from
    // the DNS server's own address and port.
    bool found = false;
    if (gt_socket_connect(sock, config.dns, DNS_PORT)) {
        int attempt = 0;
        while (attempt < DNS_ATTEMPTS && !found) {
            gt_socket_send(sock, query, (uint16_t) query_len);
            uint8_t reply[DNS_MAX_PACKET];
            int n = gt_socket_receive(sock, reply, sizeof(reply));
            uint32_t ttl = 0;
            if (n > 0 && parse_reply(reply, (uint32_t) n, query, query_len, ip_out, &ttl)) {
                cache_store(name, *ip_out, ttl);
                found = true;
            }
            attempt = attempt + 1;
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
        gt_resolve_reply r;
        r.ok = 0;
        r.from_cache = 0;
        r.ip = 0;
        if (request[0] == NET_OP_RESOLVE && n >= 2 && n - 1 <= NET_HOSTNAME_MAX) {
            request[n] = 0;
            char* name = (char*) &request[1];
            uint32_t ip = 0;
            if (cache_lookup(name, &ip)) {
                r.ok = 1;
                r.from_cache = 1;
            } else if (resolve(name, &ip)) {
                r.ok = 1;
            }
            r.ip = ip;
        }
        gt_port_reply(port, call_id, &r, sizeof(r));
    }
}
