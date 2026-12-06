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
// _start must be at offset 0 - same .text.start + ring3.ld requirement
// as every flat-loaded program.

#include "../../../types.h"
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
    u32 ip;
    u64 expires_tick;
} cache_entry;

static cache_entry g_cache[CACHE_SLOTS];
static u32 g_next_cache_slot;
static u16 g_next_query_id = 0x4d43;  // "MC"

static bool name_equal(const char* a, const char* b) {
    int i = 0;
    while (a[i] != '\0' && a[i] == b[i]) {
        i = i + 1;
    }
    return a[i] == b[i];
}

static bool cache_lookup(const char* name, u32* ip_out) {
    u64 now = gt_get_ticks();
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

static void cache_store(const char* name, u32 ip, u32 ttl_seconds) {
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
    e->expires_tick = gt_get_ticks() + (u64) ttl_seconds * TICKS_PER_SECOND;
    e->used = true;
}

// Writes the query for `name` into out; returns its length, or 0 if the
// name isn't a valid dotted hostname (empty label, label > 63, bad char).
static u32 build_query(const char* name, u16 id, u8* out) {
    out[0] = (u8) (id >> 8);
    out[1] = (u8) id;
    out[2] = 0x01;  // RD: recursion desired
    out[3] = 0x00;
    out[4] = 0;
    out[5] = 1;  // QDCOUNT = 1
    int k = 6;
    while (k < 12) {
        out[k] = 0;  // ANCOUNT/NSCOUNT/ARCOUNT
        k = k + 1;
    }
    u32 at = 12;
    int i = 0;
    for (;;) {
        u32 len_at = at;
        at = at + 1;
        u32 label_len = 0;
        while (name[i] != '\0' && name[i] != '.') {
            char c = name[i];
            bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-';
            if (!ok || label_len >= 63) {
                return 0;
            }
            out[at] = (u8) c;
            at = at + 1;
            label_len = label_len + 1;
            i = i + 1;
        }
        if (label_len == 0) {
            return 0;
        }
        out[len_at] = (u8) label_len;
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
static u32 skip_name(const u8* p, u32 len, u32 at) {
    u32 hops = 0;
    while (at < len && hops < 128) {
        u8 b = p[at];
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

static u16 read16(const u8* p, u32 at) {
    return (u16) (((u16) p[at] << 8) | p[at + 1]);
}

// First A record answering query `id`. Every offset is bounds-checked
// against what actually arrived - the packet is untrusted network input.
static bool parse_reply(const u8* p, u32 len, u16 id, u32* ip_out, u32* ttl_out) {
    if (len < 12 || read16(p, 0) != id || (p[2] & 0x80) == 0 || (p[3] & 0x0F) != 0) {
        return false;  // too short, someone else's id, not a response, or an error rcode
    }
    u16 qdcount = read16(p, 4);
    u16 ancount = read16(p, 6);
    u32 at = 12;
    u16 q = 0;
    while (q < qdcount) {
        at = skip_name(p, len, at);
        if (at == 0 || at + 4 > len) {
            return false;
        }
        at = at + 4;  // QTYPE + QCLASS
        q = q + 1;
    }
    u16 a = 0;
    while (a < ancount) {
        at = skip_name(p, len, at);
        if (at == 0 || at + 10 > len) {
            return false;
        }
        u16 type = read16(p, at);
        u16 klass = read16(p, at + 2);
        u32 ttl = ((u32) p[at + 4] << 24) | ((u32) p[at + 5] << 16) | ((u32) p[at + 6] << 8) | p[at + 7];
        u16 rdlength = read16(p, at + 8);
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

static bool resolve(const char* name, u32* ip_out) {
    gt_net_config config;
    if (!gt_get_net_config(&config) || config.dns == 0) {
        return false;
    }
    u8 query[DNS_MAX_PACKET];
    u16 id = g_next_query_id;
    g_next_query_id = (u16) (g_next_query_id + 1);
    u32 query_len = build_query(name, id, query);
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
            gt_socket_send(sock, query, (u16) query_len);
            u8 reply[DNS_MAX_PACKET];
            int n = gt_socket_receive(sock, reply, sizeof(reply));
            u32 ttl = 0;
            if (n > 0 && parse_reply(reply, (u32) n, id, ip_out, &ttl)) {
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
        u8 request[GT_PORT_MSG_MAX];
        u32 call_id;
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
            u32 ip = 0;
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
