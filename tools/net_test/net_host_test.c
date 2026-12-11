// Host test for the kernel's receive path, built from the real sources
// (kernel/net/core, tcp, arp, ip, ipv6) with the NIC, clock, scheduler and
// socket layer stubbed: frames go in through a queue, everything the
// stack sends is captured. Covers what QEMU's NAT never exercises:
//   - ARP: requests for our address answered, senders learned only when
//     the request is for us or already known, MAC changes picked up,
//     entries expiring, the oldest evicted from a full cache;
//   - the backlog: a poller takes only the frame it matches, others stay;
//   - IPv4 reassembly: out of order, overlap, timeout, oversize, a second
//     last fragment;
//   - ICMP Destination Unreachable: ends a connect, needs a sequence
//     number in flight, soft errors leave an established connection;
//   - path MTU: "fragmentation needed" shrinks the MSS and resends, is
//     remembered for new connections, never raised, forged ones ignored;
//     SACK options come out of the segment's data;
//   - keepalive probes, their answers, and the timeout;
//   - TIME_WAIT's 60 s and reuse of the oldest one when the table is full;
//   - IPv6 extension headers and IPv6 fragment reassembly (fragmented
//     Neighbor Discovery dropped);
//   - the backlog never reports more than it copied.
// Exit status 1 on any failure.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../kernel/net/core/net_core.h"
#include "../../kernel/net/tcp/tcp.h"
#include "../../kernel/net/arp/arp.h"
#include "../../kernel/net/ip/ip.h"
#include "../../kernel/net/ipv6/ipv6.h"
#include "../../kernel/net/rtw89/wifi_manager.h"

// ---- stubs ----

uint64_t g_tick_count = 1000;
wifi_state g_wifi_state;  // never connected: the Ethernet path
static const uint8_t OUR_MAC[6] = {0x52, 0x54, 0x00, 0x12, 0x34, 0x56};
static const uint8_t PEER_MAC[6] = {0x52, 0x55, 0x0a, 0x00, 0x02, 0x02};

#define QUEUE 64
static uint8_t g_in[QUEUE][2048];
static uint16_t g_in_len[QUEUE];
static int g_in_head, g_in_count;
static uint8_t g_out[QUEUE][2048];
static uint16_t g_out_len[QUEUE];
static int g_out_count;

static void inject(const uint8_t* frame, uint16_t len) {
    int slot = (g_in_head + g_in_count) % QUEUE;
    memcpy(g_in[slot], frame, len);
    g_in_len[slot] = len;
    g_in_count++;
}

uint16_t netdev_try_receive(uint8_t* buf, uint16_t max_len) {
    if (g_in_count == 0) {
        return 0;
    }
    uint16_t len = g_in_len[g_in_head];
    memcpy(buf, g_in[g_in_head], len < max_len ? len : max_len);
    g_in_head = (g_in_head + 1) % QUEUE;
    g_in_count--;
    return len;
}

uint16_t netdev_receive(uint8_t* buf, uint16_t max_len) {
    return netdev_try_receive(buf, max_len);
}

bool netdev_send(const uint8_t* frame, uint32_t len) {
    if (g_out_count < QUEUE) {
        memcpy(g_out[g_out_count], frame, len);
        g_out_len[g_out_count] = (uint16_t) len;
        g_out_count++;
    }
    return true;
}

void netdev_get_mac(uint8_t* mac) {
    memcpy(mac, OUR_MAC, 6);
}
void e1000_get_mac(uint8_t* mac) {
    memcpy(mac, OUR_MAC, 6);
}
bool e1000_init(void) {
    return true;
}
bool e1000_init_rings(void) {
    return true;
}
void yield(void) {
    g_tick_count++;
}
void sleep_ticks(uint64_t t) {
    g_tick_count += t;
}
uint32_t rand_next(void) {
    static uint32_t x = 0x12345678;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return x;
}
void serial_print(const char* s) {
    (void) s;
}
void serial_print_hex(uint64_t v) {
    (void) v;
}
bool dhcp_client(void) {
    return false;  // ip.c falls back to 10.0.2.15/24, gateway 10.0.2.2
}
uint32_t g_dhcp_lease_seconds;
uint64_t g_dhcp_lease_tick;
bool ndp_resolve(uint8_t* ip6, uint8_t* mac) {
    (void) ip6;
    (void) mac;
    return false;
}
bool ndp_do_slaac(void) {
    return false;
}
bool ndp_answer_solicitation(const uint8_t* f, uint16_t l) {
    (void) f;
    (void) l;
    return false;
}
void ndp_cache_flush(void) {
}
bool ipv6_route(const uint8_t* dst, uint8_t* src, uint8_t* mac) {
    (void) dst;
    (void) src;
    (void) mac;
    return false;
}
static uint8_t g_udp_data[8192];
static int g_udp_len = -1;
static int g_udp_deliveries;

bool socket_udp_deliver6(uint16_t port, const uint8_t* src, uint16_t sport, const uint8_t* data, uint16_t len) {
    (void) src;
    (void) sport;
    if (port != 5000) {
        return false;
    }
    memcpy(g_udp_data, data, len);
    g_udp_len = len;
    g_udp_deliveries++;
    return true;
}
bool socket_udp_deliver(uint16_t port, const uint8_t* src_ip, uint16_t src_port, const uint8_t* data, uint16_t len) {
    (void) src_ip;
    (void) src_port;
    if (port != 5000) {
        return false;
    }
    memcpy(g_udp_data, data, len);
    g_udp_len = len;
    g_udp_deliveries++;
    return true;
}

// ---- helpers ----

static int g_failures;
static void check(const char* what, bool ok) {
    printf("%-58s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) {
        g_failures++;
    }
}

static const uint8_t OUR_IP[4] = {10, 0, 2, 15};
static const uint8_t GATEWAY[4] = {10, 0, 2, 2};

static uint16_t arp_frame(uint8_t* f, uint16_t op, const uint8_t* sender_mac, const uint8_t* sender_ip,
                          const uint8_t* target_ip) {
    memset(f, 0, 60);
    memset(f, 0xFF, 6);
    memcpy(f + 6, sender_mac, 6);
    f[12] = 0x08;
    f[13] = 0x06;
    f[15] = 1;
    f[16] = 0x08;
    f[18] = 6;
    f[19] = 4;
    f[21] = (uint8_t) op;
    memcpy(f + 22, sender_mac, 6);
    memcpy(f + 28, sender_ip, 4);
    memcpy(f + 38, target_ip, 4);
    return 60;
}

// Ethernet + IPv4 header (+ payload copied after it).
static uint16_t ip_frame(uint8_t* f, uint8_t proto, const uint8_t* src, uint16_t id, uint16_t flags_offset,
                         const uint8_t* payload, uint16_t len) {
    memcpy(f, OUR_MAC, 6);
    memcpy(f + 6, PEER_MAC, 6);
    f[12] = 0x08;
    f[13] = 0x00;
    uint8_t* ip = f + 14;
    memset(ip, 0, 20);
    ip[0] = 0x45;
    ip[2] = (uint8_t) ((20 + len) >> 8);
    ip[3] = (uint8_t) (20 + len);
    ip[4] = (uint8_t) (id >> 8);
    ip[5] = (uint8_t) id;
    ip[6] = (uint8_t) (flags_offset >> 8);
    ip[7] = (uint8_t) flags_offset;
    ip[8] = 64;
    ip[9] = proto;
    memcpy(ip + 12, src, 4);
    memcpy(ip + 16, OUR_IP, 4);
    uint16_t c = ip_checksum(ip, 20);
    ip[10] = (uint8_t) (c >> 8);
    ip[11] = (uint8_t) c;
    memcpy(ip + 20, payload, len);
    return (uint16_t) (34 + len);
}

static void drain(void) {
    while (g_in_count > 0) {
        net_poll();
    }
}

static uint32_t be32(const uint8_t* p) {
    return ((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16) | ((uint32_t) p[2] << 8) | p[3];
}

static bool any_arp_reply(const uint8_t* f, uint16_t len, const void* ctx) {
    (void) ctx;
    return len >= 42 && f[12] == 0x08 && f[13] == 0x06 && f[21] == 2;
}

static bool any_icmp(const uint8_t* f, uint16_t len, const void* ctx) {
    (void) ctx;
    return len >= 34 && f[12] == 0x08 && f[13] == 0x00 && f[23] == 1;
}

static bool any_icmp6(const uint8_t* f, uint16_t len, const void* ctx) {
    (void) ctx;
    return len >= 55 && f[12] == 0x86 && f[13] == 0xDD && f[20] == 58;
}

// ---- tests ----

static void test_arp(void) {
    uint8_t f[64];
    const uint8_t asker[4] = {10, 0, 2, 50};
    const uint8_t asker_mac[6] = {0x02, 0, 0, 0, 0, 0x50};

    g_out_count = 0;
    inject(f, arp_frame(f, 1, asker_mac, asker, OUR_IP));
    drain();
    bool replied = g_out_count == 1 && g_out[0][21] == 2 && memcmp(g_out[0], asker_mac, 6) == 0 &&
                   memcmp(g_out[0] + 22, OUR_MAC, 6) == 0 && memcmp(g_out[0] + 28, OUR_IP, 4) == 0 &&
                   memcmp(g_out[0] + 32, asker_mac, 6) == 0 && memcmp(g_out[0] + 38, asker, 4) == 0;
    check("ARP request for our address answered", replied);

    uint8_t mac[6];
    g_out_count = 0;
    bool learned = arp_resolve((uint8_t*) asker, mac) && memcmp(mac, asker_mac, 6) == 0 && g_out_count == 0;
    check("asker learned: resolved without a request", learned);

    const uint8_t other[4] = {10, 0, 2, 77};
    g_out_count = 0;
    inject(f, arp_frame(f, 1, asker_mac, asker, other));
    drain();
    check("request for another address: no reply", g_out_count == 0);

    const uint8_t stranger[4] = {10, 0, 2, 60};
    const uint8_t stranger_mac[6] = {0x02, 0, 0, 0, 0, 0x60};
    const uint8_t evil_mac[6] = {0x02, 0, 0, 0, 0, 0x66};
    inject(f, arp_frame(f, 2, stranger_mac, stranger, other));  // unsolicited, not for us
    drain();
    g_out_count = 0;
    inject(f, arp_frame(f, 2, stranger_mac, stranger, OUR_IP));  // the answer to our request
    bool asked = arp_resolve((uint8_t*) stranger, mac) && g_out_count == 1;
    check("unsolicited reply not cached: a request went out", asked);

    inject(f, arp_frame(f, 1, evil_mac, asker, other));  // known sender, new MAC (RFC 826 merge)
    drain();
    g_out_count = 0;
    check("known sender's new MAC picked up",
          arp_resolve((uint8_t*) asker, mac) && memcmp(mac, evil_mac, 6) == 0 && g_out_count == 0);

    g_tick_count += 6001;
    g_out_count = 0;
    inject(f, arp_frame(f, 2, asker_mac, asker, OUR_IP));
    bool refreshed = arp_resolve((uint8_t*) asker, mac) && g_out_count == 1 && memcmp(mac, asker_mac, 6) == 0;
    check("entry expired after 60 s: asked again", refreshed);

    // Fill the cache with 16 more hosts: the oldest (asker) goes.
    for (int i = 0; i < 16; i++) {
        uint8_t ip[4] = {10, 0, 2, (uint8_t) (100 + i)};
        uint8_t m[6] = {0x02, 0, 0, 0, 1, (uint8_t) i};
        g_tick_count++;
        inject(f, arp_frame(f, 1, m, ip, OUR_IP));
        drain();
    }
    g_out_count = 0;
    inject(f, arp_frame(f, 2, asker_mac, asker, OUR_IP));
    check("full cache: oldest entry evicted", arp_resolve((uint8_t*) asker, mac) && g_out_count == 1);
    uint8_t newest[4] = {10, 0, 2, 115};
    g_out_count = 0;
    check("newest entries kept", arp_resolve(newest, mac) && g_out_count == 0);
}

static void test_backlog(void) {
    uint8_t f[128];
    const uint8_t src[4] = {10, 0, 2, 2};
    uint8_t icmp[8] = {0, 0, 0, 0, 0, 1, 0, 1};
    inject(f, ip_frame(f, 1, src, 1, 0, icmp, 8));  // an echo reply someone else waits for
    const uint8_t who[4] = {10, 0, 2, 99};
    const uint8_t who_mac[6] = {0x02, 0, 0, 0, 0, 0x99};
    inject(f, arp_frame(f, 2, who_mac, who, OUR_IP));
    uint8_t buf[2048];
    uint16_t a = net_receive_matching(buf, sizeof(buf), any_arp_reply, NULL);
    uint16_t b = net_receive_matching(buf, sizeof(buf), any_icmp, NULL);
    check("backlog: the ARP poller takes only the ARP reply", a == 60);
    check("backlog: the ICMP frame is still there for its poller", b == 42);

    // A frame bigger than the poller's buffer: the length returned is what
    // was copied (pollers parse up to it), never the frame's own.
    static uint8_t bigicmp[1000];
    memset(bigicmp, 0, sizeof(bigicmp));
    static uint8_t bf[1100];
    inject(bf, ip_frame(bf, 1, src, 2, 0, bigicmp, sizeof(bigicmp)));
    static uint8_t small[128 + 16];
    memset(small, 0xEE, sizeof(small));
    uint16_t c = net_receive_matching(small, 128, any_icmp, NULL);
    check("backlog: a 1034-byte frame into 128 bytes returns 128", c == 128 && small[128] == 0xEE);
}

// UDP to port 5000, `len` bytes of pattern, split at the given offsets.
static void build_udp(uint8_t* udp, uint16_t len) {
    udp[0] = 0x13;
    udp[1] = 0x88;
    udp[2] = 0x13;
    udp[3] = 0x88;  // port 5000 both ways
    udp[4] = (uint8_t) ((len + 8) >> 8);
    udp[5] = (uint8_t) (len + 8);
    udp[6] = 0;
    udp[7] = 0;  // no checksum
    for (int i = 0; i < len; i++) {
        udp[8 + i] = (uint8_t) (i * 7);
    }
}

static void send_fragment(const uint8_t* datagram, uint16_t id, uint32_t offset, uint32_t len, bool more) {
    uint8_t f[2048];
    uint16_t flags = (uint16_t) ((more ? 0x2000 : 0) | (offset / 8));
    inject(f, ip_frame(f, 17, GATEWAY, id, flags, datagram + offset, (uint16_t) len));
}

static void test_reassembly(void) {
    static uint8_t dgram[3008];
    build_udp(dgram, 3000);
    // Out of order: last, first, middle.
    g_udp_deliveries = 0;
    send_fragment(dgram, 0x100, 2400, 608, false);
    send_fragment(dgram, 0x100, 0, 1200, true);
    send_fragment(dgram, 0x100, 1200, 1200, true);
    drain();
    bool exact = g_udp_deliveries == 1 && g_udp_len == 3000;
    for (int i = 0; exact && i < 3000; i++) {
        exact = g_udp_data[i] == (uint8_t) (i * 7);
    }
    check("3 fragments out of order: one exact 3000-byte datagram", exact);

    uint64_t overlaps = g_net_stats.fragments_overlapping;
    g_udp_deliveries = 0;
    send_fragment(dgram, 0x101, 0, 1200, true);
    send_fragment(dgram, 0x101, 1192, 1208, true);  // overlaps the first by 8 bytes
    send_fragment(dgram, 0x101, 2400, 608, false);
    drain();
    check("overlapping fragments: datagram dropped",
          g_udp_deliveries == 0 && g_net_stats.fragments_overlapping == overlaps + 1);

    g_udp_deliveries = 0;
    send_fragment(dgram, 0x102, 0, 1200, true);
    send_fragment(dgram, 0x102, 2400, 608, false);  // the middle never comes
    drain();
    uint64_t timeouts = g_net_stats.fragments_timed_out;
    g_tick_count += 3001;
    send_fragment(dgram, 0x103, 0, 1200, true);  // any later fragment sweeps the stale ones
    drain();
    check("missing fragment: nothing delivered, timed out after 30 s",
          g_udp_deliveries == 0 && g_net_stats.fragments_timed_out >= timeouts + 2);

    uint8_t big[64];
    memset(big, 0, sizeof(big));
    uint8_t f[256];
    g_udp_deliveries = 0;
    inject(f, ip_frame(f, 17, GATEWAY, 0x104, (uint16_t) (0x2000 | 8189), big, 64));  // ends past 64KB
    drain();
    check("fragment past the 64KB limit ignored", g_udp_deliveries == 0);

    g_udp_deliveries = 0;
    send_fragment(dgram, 0x105, 2400, 608, false);
    send_fragment(dgram, 0x105, 1200, 600, false);  // a second, earlier "last" fragment
    send_fragment(dgram, 0x105, 0, 1200, true);
    drain();
    check("two last fragments: datagram dropped", g_udp_deliveries == 0);

    // A fragment for another address gets no slot.
    uint64_t fragments = g_net_stats.fragments;
    uint16_t len = ip_frame(f, 17, GATEWAY, 0x106, 0x2000, big, 64);
    f[14 + 19] = 99;  // to 10.0.2.99
    f[14 + 10] = 0;
    f[14 + 11] = 0;
    uint16_t sum = ip_checksum(f + 14, 20);
    f[14 + 10] = (uint8_t) (sum >> 8);
    f[14 + 11] = (uint8_t) sum;
    inject(f, len);
    drain();
    check("fragment for another address: no slot taken", g_net_stats.fragments == fragments);

    // Four never-finished first fragments fill every slot: a real datagram
    // still gets through, pushing the oldest out.
    uint64_t evicted = g_net_stats.fragments_evicted;
    for (int i = 0; i < 4; i++) {
        g_tick_count++;
        send_fragment(dgram, (uint16_t) (0x300 + i), 0, 1200, true);
    }
    drain();
    g_udp_deliveries = 0;
    send_fragment(dgram, 0x310, 0, 1200, true);
    send_fragment(dgram, 0x310, 1200, 1200, true);
    send_fragment(dgram, 0x310, 2400, 608, false);
    drain();
    check("all slots held by stale first fragments: a datagram still completes",
          g_udp_deliveries == 1 && g_udp_len == 3000 && g_net_stats.fragments_evicted >= evicted + 1);
}

// A TCP segment from 10.0.2.2:80 to us (for the handshake below).
static uint16_t tcp_frame(uint8_t* f, uint16_t dst_port, uint32_t seq, uint32_t ack, uint8_t flags) {
    uint8_t seg[20];
    memset(seg, 0, 20);
    seg[0] = 0;
    seg[1] = 80;
    seg[2] = (uint8_t) (dst_port >> 8);
    seg[3] = (uint8_t) dst_port;
    seg[4] = (uint8_t) (seq >> 24);
    seg[5] = (uint8_t) (seq >> 16);
    seg[6] = (uint8_t) (seq >> 8);
    seg[7] = (uint8_t) seq;
    seg[8] = (uint8_t) (ack >> 24);
    seg[9] = (uint8_t) (ack >> 16);
    seg[10] = (uint8_t) (ack >> 8);
    seg[11] = (uint8_t) ack;
    seg[12] = 0x50;
    seg[13] = flags;
    seg[14] = 0xFF;
    seg[15] = 0xFF;
    uint8_t pseudo[32];
    memcpy(pseudo, GATEWAY, 4);
    memcpy(pseudo + 4, OUR_IP, 4);
    pseudo[8] = 0;
    pseudo[9] = 6;
    pseudo[10] = 0;
    pseudo[11] = 20;
    memcpy(pseudo + 12, seg, 20);
    uint16_t c = ip_checksum(pseudo, 32);
    seg[16] = (uint8_t) (c >> 8);
    seg[17] = (uint8_t) c;
    return ip_frame(f, 6, GATEWAY, 7, 0x4000, seg, 20);
}

// Destination Unreachable (code) quoting our last segment, with its
// sequence number replaced by `seq`; `mtu` goes in the next-hop MTU field
// (code 4, fragmentation needed).
static void inject_unreachable_mtu(uint8_t code, const uint8_t* our_frame, uint32_t seq, uint16_t mtu) {
    uint8_t icmp[8 + 28];
    memset(icmp, 0, 8);
    icmp[0] = 3;
    icmp[1] = code;
    icmp[6] = (uint8_t) (mtu >> 8);
    icmp[7] = (uint8_t) mtu;
    memcpy(icmp + 8, our_frame + 14, 28);  // our IP header + 8 bytes of TCP
    icmp[8 + 20 + 4] = (uint8_t) (seq >> 24);
    icmp[8 + 20 + 5] = (uint8_t) (seq >> 16);
    icmp[8 + 20 + 6] = (uint8_t) (seq >> 8);
    icmp[8 + 20 + 7] = (uint8_t) seq;
    uint8_t f[128];
    inject(f, ip_frame(f, 1, GATEWAY, 9, 0, icmp, sizeof(icmp)));
    drain();
}

static void inject_unreachable(uint8_t code, const uint8_t* our_frame, uint32_t seq) {
    inject_unreachable_mtu(code, our_frame, seq, 0);
}

static void test_icmp(void) {
    uint8_t f[128];
    uint8_t mac[6];
    inject(f, arp_frame(f, 1, PEER_MAC, GATEWAY, OUR_IP));  // learn the gateway first
    drain();
    arp_resolve((uint8_t*) GATEWAY, mac);

    g_out_count = 0;
    int c = tcp_connect(GATEWAY, 80);
    uint8_t syn[128];
    memcpy(syn, g_out[0], g_out_len[0]);
    uint32_t iss = be32(syn + 34 + 4);
    check("connect sent a SYN", c >= 0 && g_out_count == 1 && syn[34 + 13] == 0x02);
    inject_unreachable(1, syn, iss + 1000);  // forged: a sequence number we never sent
    check("forged unreachable (bad sequence): connect still pending", !tcp_established(c) && tcp_error(c) == 0);
    inject_unreachable(1, syn, iss);  // host unreachable for our SYN
    check("host unreachable: connect fails at once", tcp_error(c) == TCP_ERR_NO_ROUTE);
    tcp_abort(c);

    g_out_count = 0;
    c = tcp_connect(GATEWAY, 80);
    memcpy(syn, g_out[0], g_out_len[0]);
    iss = be32(syn + 34 + 4);
    uint16_t port = (uint16_t) ((syn[34] << 8) | syn[35]);
    inject(f, tcp_frame(f, port, 5000, iss + 1, 0x12));  // SYN-ACK
    drain();
    check("handshake completes", tcp_established(c));
    tcp_send(c, (const uint8_t*) "hello", 5);
    uint8_t data_seg[128];
    memcpy(data_seg, g_out[g_out_count - 1], g_out_len[g_out_count - 1]);
    inject_unreachable(1, data_seg, iss + 1);  // soft error on an established connection
    check("soft error (host unreachable) leaves an established connection", tcp_error(c) == 0);
    inject_unreachable(3, data_seg, iss + 1);  // hard: port unreachable
    check("hard error (port unreachable) resets it", tcp_error(c) == TCP_ERR_RESET);
    check("ICMP aborts counted", g_tcp_stats.icmp_aborts == 2);
    tcp_abort(c);
}

// ---- window scaling and SACK against a simulated peer ----

// A TCP segment from 10.0.2.2:80 with options and payload.
static uint16_t tcp_full(uint8_t* f, uint16_t dst_port, uint32_t seq, uint32_t ack, uint8_t flags, uint16_t window,
                         const uint8_t* opts, uint32_t olen, const uint8_t* data, uint32_t dlen) {
    uint8_t seg[20 + 40 + 1500];
    uint32_t hl = 20 + olen;
    memset(seg, 0, hl);
    seg[1] = 80;
    seg[2] = (uint8_t) (dst_port >> 8);
    seg[3] = (uint8_t) dst_port;
    for (int i = 0; i < 4; i++) {
        seg[4 + i] = (uint8_t) (seq >> (24 - 8 * i));
        seg[8 + i] = (uint8_t) (ack >> (24 - 8 * i));
    }
    seg[12] = (uint8_t) ((hl / 4) << 4);
    seg[13] = flags;
    seg[14] = (uint8_t) (window >> 8);
    seg[15] = (uint8_t) window;
    if (olen > 0) {
        memcpy(seg + 20, opts, olen);
    }
    if (dlen > 0) {
        memcpy(seg + hl, data, dlen);
    }
    uint32_t total = hl + dlen;
    static uint8_t pseudo[12 + 20 + 40 + 1500 + 1];
    memcpy(pseudo, GATEWAY, 4);
    memcpy(pseudo + 4, OUR_IP, 4);
    pseudo[8] = 0;
    pseudo[9] = 6;
    pseudo[10] = (uint8_t) (total >> 8);
    pseudo[11] = (uint8_t) total;
    memcpy(pseudo + 12, seg, total);
    uint16_t c = ip_checksum(pseudo, 12 + total);
    seg[16] = (uint8_t) (c >> 8);
    seg[17] = (uint8_t) c;
    return ip_frame(f, 6, GATEWAY, 11, 0x4000, seg, (uint16_t) total);
}

// Our captured segment's TCP header (frame g_out[i]).
static const uint8_t* out_tcp(int i) {
    return g_out[i] + 34;
}
static uint32_t out_seq(int i) {
    return be32(out_tcp(i) + 4);
}
static uint32_t out_payload(int i) {
    return g_out_len[i] - 34 - (uint32_t) (out_tcp(i)[12] >> 4) * 4;
}
static uint16_t out_window(int i) {
    return (uint16_t) ((out_tcp(i)[14] << 8) | out_tcp(i)[15]);
}

// The SACK blocks in our segment i (count returned).
static int out_sacks(int i, uint32_t* start, uint32_t* end) {
    const uint8_t* t = out_tcp(i);
    uint32_t hl = (uint32_t) (t[12] >> 4) * 4;
    int n = 0;
    for (uint32_t k = 20; k < hl;) {
        if (t[k] == 0) {
            break;
        }
        if (t[k] == 1) {
            k++;
            continue;
        }
        if (t[k] == 5) {
            for (uint32_t b = 0; b < (uint32_t) (t[k + 1] - 2) / 8; b++) {
                start[n] = be32(t + k + 2 + 8 * b);
                end[n] = be32(t + k + 6 + 8 * b);
                n++;
            }
        }
        k += t[k + 1];
    }
    return n;
}

static void test_scaling_and_sack(void) {
    uint8_t f[1600];
    static const uint8_t full_opts[12] = {2, 4, 0x05, 0xB4, 1, 3, 3, 7, 1, 1, 4, 2};  // MSS 1460, WS 7, SACKOK
    g_out_count = 0;
    int c = tcp_connect(GATEWAY, 80);
    const uint8_t* syn = out_tcp(0);
    uint32_t hl = (uint32_t) (syn[12] >> 4) * 4;
    bool offered = hl == 32 && syn[20] == 2 && syn[25] == 3 && syn[27] == 2 && syn[30] == 4;
    check("our SYN offers MSS, window scale 2 and SACK", offered);
    uint32_t iss = be32(syn + 4);
    uint16_t port = (uint16_t) ((syn[0] << 8) | syn[1]);
    uint32_t peer = 70000;
    inject(f, tcp_full(f, port, peer, iss + 1, 0x12, 1000, full_opts, 12, NULL, 0));
    drain();
    tcp_info info;
    tcp_connection_info(c, &info);
    check("peer agrees: scale 7 theirs, 2 ours, SACK on",
          info.snd_wscale == 7 && info.rcv_wscale == 2 && info.sack_ok && tcp_established(c));
    check("a SYN-ACK's window is not scaled", info.snd_wnd == 1000);
    inject(f, tcp_full(f, port, peer + 1, iss + 1, 0x10, 100, NULL, 0, NULL, 0));
    drain();
    tcp_connection_info(c, &info);
    check("later windows are: 100 << 7 = 12800 bytes", info.snd_wnd == 12800);

    // Receiving: our window field counts 4-byte units over 128KB.
    uint8_t data[1000];
    memset(data, 'x', sizeof(data));
    uint32_t rcv = peer + 1;
    g_out_count = 0;
    inject(f, tcp_full(f, port, rcv + 1000, iss + 1, 0x10, 100, NULL, 0, data, 500));  // a hole before it
    drain();
    uint32_t ss[4], se[4];
    int n = out_sacks(g_out_count - 1, ss, se);
    check("out-of-order data: our duplicate ACK SACKs exactly it", n == 1 && ss[0] == rcv + 1000 && se[0] == rcv + 1500);
    check("window field = 128KB >> 2", out_window(g_out_count - 1) == 131072 / 4);
    inject(f, tcp_full(f, port, rcv + 2000, iss + 1, 0x10, 100, NULL, 0, data, 500));
    drain();
    n = out_sacks(g_out_count - 1, ss, se);
    check("a second island: two blocks, the newest first",
          n == 2 && ss[0] == rcv + 2000 && se[0] == rcv + 2500 && ss[1] == rcv + 1000);
    inject(f, tcp_full(f, port, rcv, iss + 1, 0x10, 100, NULL, 0, data, 1000));  // fills the first hole
    drain();
    n = out_sacks(g_out_count - 1, ss, se);
    uint32_t acked = be32(out_tcp(g_out_count - 1) + 8);
    check("hole filled: cumulative ACK past it, one block left",
          acked == rcv + 1500 && n == 1 && ss[0] == rcv + 2000);

    // Sending: 10 segments, the peer loses the 1st and the 5th. The peer
    // has sent up to rcv + 2500, so its segments carry that sequence number
    // (an older one would not update the window - RFC 793 SND.WL1).
    // The last hole is filled first: while one is open our segments carry a
    // SACK option, which comes out of their data (tested in test_pmtu).
    static uint8_t big[14600];
    memset(big, 'y', sizeof(big));
    inject(f, tcp_full(f, port, rcv + 1500, iss + 1, 0x10, 100, NULL, 0, data, 500));
    inject(f, tcp_full(f, port, rcv + 2500, iss + 1, 0x10, 1000, NULL, 0, NULL, 0));  // window 1000 << 7
    drain();
    g_out_count = 0;
    tcp_send(c, big, sizeof(big));
    int sent = g_out_count;
    uint32_t seg_seq[10];
    for (int i = 0; i < 10 && i < sent; i++) {
        seg_seq[i] = out_seq(i);
    }
    check("10 data segments sent (cwnd 10 MSS)", sent == 10 && out_payload(0) == 1460);
    uint8_t sopts[20] = {1, 1, 5, 18};
    uint32_t blocks[4] = {seg_seq[1], seg_seq[4], seg_seq[5], seg_seq[9] + 1460};
    for (int b = 0; b < 4; b++) {
        for (int k = 0; k < 4; k++) {
            sopts[4 + 4 * b + k] = (uint8_t) (blocks[b] >> (24 - 8 * k));
        }
    }
    g_out_count = 0;
    for (int d = 0; d < 4; d++) {
        inject(f, tcp_full(f, port, rcv + 2500, iss + 1, 0x10, 1000, sopts, 20, NULL, 0));
        drain();
    }
    bool first_hole = g_out_count >= 1 && out_seq(0) == seg_seq[0] && out_payload(0) == 1460;
    bool second_hole = g_out_count >= 2 && out_seq(1) == seg_seq[4] && out_payload(1) == 1460;
    bool nothing_else = g_out_count == 2;
    check("3 dup ACKs: the 1st segment resent", first_hole);
    check("4th dup ACK with SACK: the 5th resent, SACKed ones not", second_hole && nothing_else);
    g_out_count = 0;
    inject(f, tcp_full(f, port, rcv + 2500, seg_seq[4], 0x10, 1000, sopts, 20, NULL, 0));  // partial ACK
    drain();
    check("partial ACK: nothing more to resend (rest SACKed)", g_out_count == 0 || out_payload(0) == 0);
    inject(f, tcp_full(f, port, rcv + 2500, seg_seq[9] + 1460, 0x10, 1000, NULL, 0, NULL, 0));
    drain();
    tcp_connection_info(c, &info);
    check("everything acknowledged", info.tx_queued == 0);
    tcp_abort(c);

    // A peer that offers neither (QEMU's NAT): no scaling, no SACK blocks.
    static const uint8_t mss_only[4] = {2, 4, 0x05, 0xB4};
    g_out_count = 0;
    c = tcp_connect(GATEWAY, 80);
    iss = be32(out_tcp(0) + 4);
    port = (uint16_t) ((out_tcp(0)[0] << 8) | out_tcp(0)[1]);
    inject(f, tcp_full(f, port, peer, iss + 1, 0x12, 65535, mss_only, 4, NULL, 0));
    drain();
    tcp_connection_info(c, &info);
    check("plain peer: shifts 0, SACK off", info.snd_wscale == 0 && info.rcv_wscale == 0 && !info.sack_ok);
    g_out_count = 0;
    inject(f, tcp_full(f, port, peer + 1 + 1000, iss + 1, 0x10, 65535, NULL, 0, data, 500));
    drain();
    n = out_sacks(g_out_count - 1, ss, se);
    check("plain peer: duplicate ACK without SACK, window field 65535",
          n == 0 && (out_tcp(g_out_count - 1)[12] >> 4) == 5 && out_window(g_out_count - 1) == 65535);
    tcp_abort(c);
}


// ---- path MTU, keepalive, TIME_WAIT ----

static void learn_gateway(void) {
    uint8_t f[64];
    uint8_t mac[6];
    inject(f, arp_frame(f, 1, PEER_MAC, GATEWAY, OUR_IP));
    drain();
    arp_resolve((uint8_t*) GATEWAY, mac);
}

// Connects to 10.0.2.2:80; the peer answers with `opts`. Returns the
// connection, our ISS and local port.
static int handshake(const uint8_t* opts, uint32_t olen, uint32_t peer_iss, uint32_t* iss, uint16_t* port) {
    uint8_t f[256];
    g_out_count = 0;
    int c = tcp_connect(GATEWAY, 80);
    *iss = out_seq(0);
    *port = (uint16_t) ((out_tcp(0)[0] << 8) | out_tcp(0)[1]);
    inject(f, tcp_full(f, *port, peer_iss, *iss + 1, 0x12, 65535, opts, olen, NULL, 0));
    drain();
    return c;
}

static uint32_t out_ip_total(int i) {
    return (uint32_t) ((g_out[i][16] << 8) | g_out[i][17]);
}

static void test_pmtu(void) {
    static uint8_t f[1600];
    static const uint8_t full_opts[12] = {2, 4, 0x05, 0xB4, 1, 3, 3, 7, 1, 1, 4, 2};
    learn_gateway();
    uint32_t iss;
    uint16_t port;
    uint32_t peer = 90000;
    int c = handshake(full_opts, 12, peer, &iss, &port);
    uint32_t rcv = peer + 1;
    inject(f, tcp_full(f, port, rcv, iss + 1, 0x10, 1000, NULL, 0, NULL, 0));  // window 1000 << 7
    drain();
    static uint8_t big[14600];
    memset(big, 'z', sizeof(big));
    g_out_count = 0;
    tcp_send(c, big, sizeof(big));
    uint32_t first_seq = out_seq(0);
    static uint8_t first[2048];
    memcpy(first, g_out[0], g_out_len[0]);
    check("PMTU: 10 full segments of 1460 before", g_out_count == 10 && out_payload(0) == 1460);

    uint64_t updates = g_tcp_stats.pmtu_updates;
    g_out_count = 0;
    inject_unreachable_mtu(4, first, first_seq + 100000, 1000);  // forged: not in flight
    tcp_info info;
    tcp_connection_info(c, &info);
    check("PMTU: forged frag-needed ignored", info.mss == 1460 && g_tcp_stats.pmtu_updates == updates && g_out_count == 0);

    g_out_count = 0;
    inject_unreachable_mtu(4, first, first_seq, 1000);
    tcp_connection_info(c, &info);
    bool fits = g_out_count > 0;
    for (int i = 0; i < g_out_count; i++) {
        fits = fits && out_ip_total(i) <= 1000 && out_payload(i) <= 960;
    }
    check("PMTU: frag-needed 1000 -> MSS 960", info.mss == 960 && g_tcp_stats.pmtu_updates == updates + 1);
    check("PMTU: resent from snd_una, every packet <= 1000 bytes",
          fits && out_seq(0) == first_seq && out_payload(0) == 960);

    inject_unreachable_mtu(4, first, first_seq, 1400);  // larger: never raises it
    inject_unreachable_mtu(4, first, first_seq, 500);   // below 576: ignored
    tcp_connection_info(c, &info);
    check("PMTU: a larger or a tiny report changes nothing", info.mss == 960 && g_tcp_stats.pmtu_updates == updates + 1);

    // Everything acknowledged, then a hole in what the peer sends: our data
    // segments carry a 12-byte SACK option and must still fit 1000 bytes.
    inject(f, tcp_full(f, port, rcv, first_seq + sizeof(big), 0x10, 1000, NULL, 0, NULL, 0));
    drain();
    uint8_t data[500];
    memset(data, 'q', sizeof(data));
    inject(f, tcp_full(f, port, rcv + 1000, first_seq + sizeof(big), 0x10, 1000, NULL, 0, data, 500));
    drain();
    g_out_count = 0;
    tcp_send(c, big, 3000);
    uint32_t ss[4], se[4];
    bool sack_fits = g_out_count > 0 && out_sacks(0, ss, se) == 1 && out_payload(0) == 948;
    for (int i = 0; i < g_out_count; i++) {
        sack_fits = sack_fits && out_ip_total(i) <= 1000;
    }
    check("PMTU: data + SACK option still fits (948 + 12 + 40)", sack_fits);
    tcp_abort(c);

    c = handshake(full_opts, 12, peer, &iss, &port);
    tcp_connection_info(c, &info);
    check("PMTU: a new connection to that host starts at MSS 960", tcp_established(c) && info.mss == 960);
    tcp_abort(c);
    g_tick_count += 60001;  // the learned MTU expires
    learn_gateway();
    c = handshake(full_opts, 12, peer, &iss, &port);
    tcp_connection_info(c, &info);
    check("PMTU: forgotten after 10 minutes (MSS 1460 again)", info.mss == 1460);
    tcp_abort(c);
}

static void test_keepalive(void) {
    static const uint8_t mss_only[4] = {2, 4, 0x05, 0xB4};
    uint8_t f[256];
    learn_gateway();
    uint32_t iss;
    uint16_t port;
    uint32_t peer = 40000;
    int c = handshake(mss_only, 4, peer, &iss, &port);
    tcp_set_keepalive(c, 100);
    uint64_t probes = g_tcp_stats.keepalive_probes;
    g_out_count = 0;
    g_tick_count += 99;
    net_poll();
    check("keepalive: nothing before the idle time", g_out_count == 0);
    g_tick_count += 1;
    net_poll();
    bool probe = g_out_count == 1 && out_seq(0) == iss && out_payload(0) == 0 && out_tcp(0)[13] == 0x10;
    check("keepalive: one probe at snd_una - 1, no data", probe && g_tcp_stats.keepalive_probes == probes + 1);
    inject(f, tcp_full(f, port, peer + 1, iss + 1, 0x10, 65535, NULL, 0, NULL, 0));  // the peer answers
    drain();
    g_out_count = 0;
    g_tick_count += 99;
    net_poll();
    check("keepalive: an answer restarts the idle time", g_out_count == 0 && tcp_error(c) == 0);
    int sent = 0;
    for (int i = 0; i < 6 && tcp_error(c) == 0; i++) {
        g_out_count = 0;
        g_tick_count += i == 0 ? 1 : 1000;
        net_poll();
        sent += g_out_count;
    }
    check("keepalive: 5 unanswered probes, then a timeout",
          sent == 5 && tcp_error(c) == TCP_ERR_TIMEOUT && g_tcp_stats.keepalive_timeouts == 1);
    tcp_abort(c);

    c = handshake(mss_only, 4, peer, &iss, &port);
    g_out_count = 0;
    g_tick_count += 100000;
    net_poll();
    check("keepalive: off by default", g_out_count == 0 && tcp_error(c) == 0);
    tcp_abort(c);
}

// Closes `c` actively; the peer answers our FIN with its own.
static void close_to_time_wait(int c, uint32_t iss, uint16_t port, uint32_t peer) {
    uint8_t f[256];
    tcp_close(c);
    inject(f, tcp_full(f, port, peer + 1, iss + 2, 0x11, 65535, NULL, 0, NULL, 0));  // FIN + ACK of ours
    drain();
}

static void test_time_wait(void) {
    static const uint8_t mss_only[4] = {2, 4, 0x05, 0xB4};
    learn_gateway();
    uint32_t iss;
    uint16_t port;
    int c = handshake(mss_only, 4, 50000, &iss, &port);
    close_to_time_wait(c, iss, port, 50000);
    tcp_info info;
    tcp_connection_info(c, &info);
    check("TIME_WAIT entered after an active close", info.state == TCP_STATE_TIME_WAIT);
    g_tick_count += 5999;
    net_poll();
    tcp_connection_info(c, &info);
    check("TIME_WAIT still held after 59.99 s", info.state == TCP_STATE_TIME_WAIT);
    g_tick_count += 2;
    net_poll();
    check("TIME_WAIT over after 60 s: slot free", !tcp_connection_info(c, &info) || info.state == TCP_STATE_FREE);

    // Fill the whole table with TIME_WAIT: a new connect takes the oldest.
    learn_gateway();
    int first = -1;
    for (int i = 0; i < 48; i++) {
        g_tick_count++;
        c = handshake(mss_only, 4, 50000, &iss, &port);
        if (c < 0) {
            break;
        }
        if (first < 0) {
            first = c;
        }
        close_to_time_wait(c, iss, port, 50000);
    }
    uint64_t reused = g_tcp_stats.time_wait_reused;
    g_out_count = 0;
    int extra = tcp_connect(GATEWAY, 80);
    check("full table of TIME_WAIT: connect reuses the oldest",
          extra == first && g_tcp_stats.time_wait_reused == reused + 1);
    tcp_abort(extra);
    g_tick_count += 6001;
    net_poll();
}

// ---- IPv6 extension headers and fragments ----

static const uint8_t PEER_IP6[16] = {0xFE, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2};

static uint16_t ip6_frame(uint8_t* f, uint8_t next, const uint8_t* payload, uint32_t len) {
    memcpy(f, OUR_MAC, 6);
    memcpy(f + 6, PEER_MAC, 6);
    f[12] = 0x86;
    f[13] = 0xDD;
    uint8_t* ip = f + 14;
    memset(ip, 0, 40);
    ip[0] = 0x60;
    ip[4] = (uint8_t) (len >> 8);
    ip[5] = (uint8_t) len;
    ip[6] = next;
    ip[7] = 64;
    memcpy(ip + 8, PEER_IP6, 16);
    memcpy(ip + 24, g_my_ipv6_link_local, 16);
    memcpy(ip + 40, payload, len);
    return (uint16_t) (54 + len);
}

// UDP to port 5000 over IPv6 with a correct checksum, `len` bytes of i * 5.
static uint32_t build_udp6(uint8_t* udp, uint16_t len) {
    udp[0] = 0x13;
    udp[1] = 0x88;
    udp[2] = 0x13;
    udp[3] = 0x88;
    udp[4] = (uint8_t) ((len + 8) >> 8);
    udp[5] = (uint8_t) (len + 8);
    udp[6] = 0;
    udp[7] = 0;
    for (int i = 0; i < len; i++) {
        udp[8 + i] = (uint8_t) (i * 5);
    }
    uint16_t c = ipv6_upper_layer_checksum((uint8_t*) PEER_IP6, g_my_ipv6_link_local, 17, udp, (uint16_t) (len + 8));
    udp[6] = (uint8_t) (c >> 8);
    udp[7] = (uint8_t) c;
    return len + 8u;
}

static bool udp6_exact(int len) {
    bool ok = g_udp_deliveries == 1 && g_udp_len == len;
    for (int i = 0; ok && i < len; i++) {
        ok = g_udp_data[i] == (uint8_t) (i * 5);
    }
    return ok;
}

// An 8-byte Hop-by-Hop / Destination Options header (PadN) before `next`.
static uint32_t options_header(uint8_t* h, uint8_t next) {
    memset(h, 0, 8);
    h[0] = next;
    h[1] = 0;
    h[2] = 1;  // PadN
    h[3] = 4;
    return 8;
}

static void send_fragment6(const uint8_t* datagram, uint32_t id, uint32_t offset, uint32_t len, bool more) {
    static uint8_t payload[2048];
    static uint8_t f[2200];
    payload[0] = 17;
    payload[1] = 0;
    payload[2] = (uint8_t) (offset >> 8);
    payload[3] = (uint8_t) ((offset & 0xF8) | (more ? 1 : 0));
    payload[4] = (uint8_t) (id >> 24);
    payload[5] = (uint8_t) (id >> 16);
    payload[6] = (uint8_t) (id >> 8);
    payload[7] = (uint8_t) id;
    memcpy(payload + 8, datagram + offset, len);
    inject(f, ip6_frame(f, 44, payload, 8 + len));
}

static void test_ipv6_extensions(void) {
    static uint8_t udp[4000];
    static uint8_t p[4100];
    static uint8_t f[4200];

    // Hop-by-Hop, then Destination Options, then UDP.
    uint32_t ulen = build_udp6(udp, 100);
    uint32_t n = options_header(p, 60);
    n += options_header(p + n, 17);
    memcpy(p + n, udp, ulen);
    g_udp_deliveries = 0;
    inject(f, ip6_frame(f, 0, p, n + ulen));
    drain();
    check("IPv6: Hop-by-Hop + Destination Options skipped, UDP delivered", udp6_exact(100));

    // Hop-by-Hop anywhere but first: dropped.
    n = options_header(p, 0);
    n += options_header(p + n, 17);
    memcpy(p + n, udp, ulen);
    g_udp_deliveries = 0;
    inject(f, ip6_frame(f, 60, p, n + ulen));
    drain();
    check("IPv6: Hop-by-Hop after another header: dropped", g_udp_deliveries == 0);

    // Routing header with segments left: we'd have to forward - dropped.
    memset(p, 0, 8);
    p[0] = 17;
    p[1] = 0;
    p[2] = 4;
    p[3] = 1;  // segments left 1
    memcpy(p + 8, udp, ulen);
    g_udp_deliveries = 0;
    inject(f, ip6_frame(f, 43, p, 8 + ulen));
    drain();
    check("IPv6: routing header with segments left: dropped", g_udp_deliveries == 0);
    p[3] = 0;  // segments left 0: just skipped
    g_udp_deliveries = 0;
    inject(f, ip6_frame(f, 43, p, 8 + ulen));
    drain();
    check("IPv6: routing header, segments left 0: delivered", udp6_exact(100));

    // An atomic fragment (offset 0, no more): an ordinary packet.
    g_udp_deliveries = 0;
    send_fragment6(udp, 0x77, 0, ulen, false);
    drain();
    check("IPv6: atomic fragment delivered as is", udp6_exact(100));

    // 3000 bytes in 3 fragments, out of order.
    ulen = build_udp6(udp, 3000);
    g_udp_deliveries = 0;
    send_fragment6(udp, 0x1000, 2400, ulen - 2400, false);
    send_fragment6(udp, 0x1000, 0, 1200, true);
    send_fragment6(udp, 0x1000, 1200, 1200, true);
    drain();
    check("IPv6: 3 fragments out of order: one exact 3000-byte datagram", udp6_exact(3000));

    uint64_t overlaps = g_net_stats.fragments_overlapping;
    g_udp_deliveries = 0;
    send_fragment6(udp, 0x1001, 0, 1200, true);
    send_fragment6(udp, 0x1001, 1192, 1208, true);
    send_fragment6(udp, 0x1001, 2400, ulen - 2400, false);
    drain();
    check("IPv6: overlapping fragments: datagram dropped (RFC 5722)",
          g_udp_deliveries == 0 && g_net_stats.fragments_overlapping == overlaps + 1);

    // Same id as an IPv4 datagram in flight: kept apart by family.
    static uint8_t dgram[3008];
    build_udp(dgram, 3000);
    g_udp_deliveries = 0;
    send_fragment(dgram, 0x2000, 0, 1200, true);
    send_fragment6(udp, 0x2000, 0, 1200, true);
    send_fragment(dgram, 0x2000, 1200, 1200, true);
    send_fragment6(udp, 0x2000, 1200, 1200, true);
    send_fragment(dgram, 0x2000, 2400, 608, false);
    send_fragment6(udp, 0x2000, 2400, ulen - 2400, false);
    drain();
    check("IPv4 and IPv6 datagrams with the same id: both delivered", g_udp_deliveries == 2);

    // A fragment header inside a reassembled datagram: refused, so a
    // nested chain can't recurse.
    static uint8_t inner[1300];
    inner[0] = 17;
    inner[1] = 0;
    inner[2] = 0;
    inner[3] = 8 | 1;  // offset 8, more
    inner[7] = 9;
    memset(inner + 8, 0xAB, 1200);
    static uint8_t outer[2048];
    static uint8_t ff[2200];
    outer[0] = 44;  // what follows reassembly is another fragment header
    outer[1] = 0;
    outer[2] = 0;
    outer[3] = 1;
    outer[7] = 0x31;
    memcpy(outer + 8, inner, 608);
    inject(ff, ip6_frame(ff, 44, outer, 8 + 608));
    outer[3] = 0;
    outer[2] = (uint8_t) (608 >> 8);
    outer[3] = (uint8_t) (608 & 0xF8);
    memcpy(outer + 8, inner + 608, 600);
    inject(ff, ip6_frame(ff, 44, outer, 8 + 600));
    uint64_t reassembled = g_net_stats.reassembled;
    uint64_t fragments = g_net_stats.fragments;
    g_udp_deliveries = 0;
    drain();
    check("IPv6: fragment header inside a reassembled datagram refused",
          g_net_stats.reassembled == reassembled + 1 && g_net_stats.fragments == fragments + 2 &&
              g_udp_deliveries == 0);

    // Neighbor Discovery in fragments is never accepted (RFC 6980): a
    // fragmented Router Advertisement doesn't reach the backlog.
    static uint8_t ra[1300];
    memset(ra, 0, sizeof(ra));
    ra[0] = 134;  // Router Advertisement
    static uint8_t rp[2048];
    static uint8_t rf[2200];
    for (int part = 0; part < 2; part++) {
        memset(rp, 0, 8);
        rp[0] = 58;
        rp[2] = part ? (uint8_t) (608 >> 8) : 0;
        rp[3] = part ? (uint8_t) (608 & 0xF8) : 1;
        rp[7] = 0x44;
        memcpy(rp + 8, ra + (part ? 608 : 0), part ? 600 : 608);
        uint16_t flen = ip6_frame(rf, 44, rp, 8 + (part ? 600u : 608u));
        rf[14 + 7] = 255;
        inject(rf, flen);
    }
    uint64_t before = g_net_stats.reassembled;
    drain();
    uint8_t got[2048];
    check("IPv6: fragmented Router Advertisement dropped",
          g_net_stats.reassembled == before + 1 && net_receive_matching(got, sizeof(got), any_icmp6, NULL) == 0);
    uint16_t flen = ip6_frame(rf, 58, ra, 64);
    rf[14 + 7] = 255;
    inject(rf, flen);
    drain();
    check("IPv6: the same RA unfragmented reaches the backlog", net_receive_matching(got, sizeof(got), any_icmp6, NULL) == 118);
}

// A peer announcing MSS 4 with SACK: the MSS is raised to 88, so data +
// SACK option never wraps into a huge segment (it overflowed send_raw's
// stack frame once).
static void test_tiny_mss(void) {
    static uint8_t f[1600];
    static const uint8_t tiny[8] = {2, 4, 0, 4, 1, 1, 4, 2};  // MSS 4, SACK permitted
    learn_gateway();
    uint32_t iss;
    uint16_t port;
    uint32_t peer = 120000;
    int c = handshake(tiny, 8, peer, &iss, &port);
    tcp_info info;
    tcp_connection_info(c, &info);
    check("tiny MSS: raised to 88", tcp_established(c) && info.mss == 88 && info.sack_ok);
    uint32_t rcv = peer + 1;
    uint8_t data[100];
    memset(data, 'm', sizeof(data));
    inject(f, tcp_full(f, port, rcv + 500, iss + 1, 0x10, 65535, NULL, 0, data, 100));  // a hole: SACK option on
    drain();
    static uint8_t big[4000];
    memset(big, 'n', sizeof(big));
    g_out_count = 0;
    tcp_send(c, big, sizeof(big));
    for (int d = 0; d < 3; d++) {
        inject(f, tcp_full(f, port, rcv, iss + 1, 0x10, 65535, NULL, 0, NULL, 0));
        drain();
    }
    bool small = g_out_count > 0;
    for (int i = 0; i < g_out_count; i++) {
        small = small && out_payload(i) <= 88 - 12;
    }
    check("tiny MSS: with a SACK option every segment carries <= 76 bytes", small);
    tcp_abort(c);
}

// A peer that closes its window and never opens it again: a connection
// we closed with data still queued only sends zero-window probes (never
// a failure), so without a limit the slot was held forever.
static void test_zero_window_orphan(void) {
    static const uint8_t mss_only[4] = {2, 4, 0x05, 0xB4};
    uint8_t f[256];
    learn_gateway();
    uint32_t iss;
    uint16_t port;
    uint32_t peer = 60000;
    int c = handshake(mss_only, 4, peer, &iss, &port);
    inject(f, tcp_full(f, port, peer + 1, iss + 1, 0x10, 0, NULL, 0, NULL, 0));  // window 0
    drain();
    static uint8_t data[3000];
    memset(data, 'w', sizeof(data));
    tcp_send(c, data, sizeof(data));
    tcp_close(c);
    uint64_t resets = g_tcp_stats.orphans_reset;
    tcp_info info;
    bool alive_at_59 = false;
    for (int s = 1; s <= 61; s++) {
        g_tick_count += 100;
        net_poll();
        if (s == 59) {
            alive_at_59 = tcp_connection_info(c, &info) && info.state == TCP_STATE_FIN_WAIT_1;
        }
    }
    check("zero-window orphan: still trying at 59 s", alive_at_59);
    check("zero-window orphan: reset and freed after 60 s",
          !tcp_connection_info(c, &info) && g_tcp_stats.orphans_reset == resets + 1);
}

// RFC 5961 5.2: a segment in our receive window but with an ACK for data
// never sent (or long acknowledged) is dropped whole - no data, no FIN,
// no window change. And such a segment doesn't count as life for
// keepalive.
static void test_ack_validation(void) {
    static const uint8_t mss_only[4] = {2, 4, 0x05, 0xB4};
    uint8_t f[256];
    learn_gateway();
    uint32_t iss;
    uint16_t port;
    uint32_t peer = 80000;
    int c = handshake(mss_only, 4, peer, &iss, &port);
    uint32_t rcv = peer + 1;
    uint8_t data[100];
    memset(data, 'i', sizeof(data));
    tcp_info info;
    inject(f, tcp_full(f, port, rcv, iss + 1 + 100000, 0x19, 0, NULL, 0, data, 100));  // ACK ahead, FIN, window 0
    drain();
    tcp_connection_info(c, &info);
    check("RFC 5961: ACK for unsent data: no data, no FIN, window kept",
          info.rx_queued == 0 && info.state == TCP_STATE_ESTABLISHED && info.snd_wnd == 65535);
    inject(f, tcp_full(f, port, rcv, iss + 1 - 200000, 0x18, 0, NULL, 0, data, 100));  // ACK far in the past
    drain();
    tcp_connection_info(c, &info);
    check("RFC 5961: ACK older than the largest window: dropped", info.rx_queued == 0 && info.snd_wnd == 65535);
    inject(f, tcp_full(f, port, rcv, iss + 1, 0x18, 65535, NULL, 0, data, 100));
    drain();
    tcp_connection_info(c, &info);
    check("RFC 5961: the same data with a valid ACK is taken", info.rx_queued == 100);

    tcp_set_keepalive(c, 100);
    g_tick_count += 100;
    net_poll();
    uint64_t probes = g_tcp_stats.keepalive_probes;
    inject(f, tcp_full(f, port, rcv + 500000, iss + 1, 0x10, 65535, NULL, 0, NULL, 0));  // out of window
    drain();
    g_tick_count += 100;  // had it counted as an answer, the next probe would go now
    net_poll();
    bool quiet = g_tcp_stats.keepalive_probes == probes;
    g_tick_count += 900;  // 100 + 1000 after the last real segment: the second probe
    net_poll();
    check("keepalive: an out-of-window segment is not an answer", quiet && g_tcp_stats.keepalive_probes == probes + 1);
    tcp_abort(c);
}

// UDP to a socket: addressed to us, checksum right (when one is sent),
// IPv4 header checksum right; UDP over IPv6 only to our own address.
static void test_udp_checks(void) {
    static uint8_t dg[108];
    static uint8_t f[256];
    build_udp(dg, 100);
    uint8_t pseudo[12 + 108];
    memcpy(pseudo, GATEWAY, 4);
    memcpy(pseudo + 4, OUR_IP, 4);
    pseudo[8] = 0;
    pseudo[9] = 17;
    pseudo[10] = 0;
    pseudo[11] = 108;
    memcpy(pseudo + 12, dg, 108);
    uint16_t c = ip_checksum(pseudo, sizeof(pseudo));
    dg[6] = (uint8_t) (c >> 8);
    dg[7] = (uint8_t) c;
    g_udp_deliveries = 0;
    inject(f, ip_frame(f, 17, GATEWAY, 0x400, 0, dg, 108));
    drain();
    check("UDP: correct checksum delivered", g_udp_deliveries == 1 && g_udp_len == 100);
    dg[20] ^= 1;
    g_udp_deliveries = 0;
    inject(f, ip_frame(f, 17, GATEWAY, 0x401, 0, dg, 108));
    drain();
    check("UDP: corrupt payload (checksum wrong) dropped", g_udp_deliveries == 0);
    dg[20] ^= 1;

    uint16_t len = ip_frame(f, 17, GATEWAY, 0x402, 0, dg, 108);
    f[14 + 8] ^= 0x40;  // TTL changed, header checksum now wrong
    g_udp_deliveries = 0;
    inject(f, len);
    drain();
    check("IPv4: bad header checksum dropped", g_udp_deliveries == 0);

    dg[6] = 0;
    dg[7] = 0;
    len = ip_frame(f, 17, GATEWAY, 0x403, 0, dg, 108);
    f[14 + 19] = 99;  // to 10.0.2.99
    f[14 + 10] = 0;
    f[14 + 11] = 0;
    uint16_t sum = ip_checksum(f + 14, 20);
    f[14 + 10] = (uint8_t) (sum >> 8);
    f[14 + 11] = (uint8_t) sum;
    g_udp_deliveries = 0;
    inject(f, len);
    drain();
    check("UDP: to another IPv4 address not delivered", g_udp_deliveries == 0);

    static uint8_t u6[200];
    uint32_t ulen = build_udp6(u6, 50);
    static uint8_t f6[300];
    uint8_t other[16];
    memcpy(other, g_my_ipv6_link_local, 16);
    other[15] ^= 0x55;  // another host on the link, checksum right for it
    u6[6] = 0;
    u6[7] = 0;
    uint16_t c6 = ipv6_upper_layer_checksum((uint8_t*) PEER_IP6, other, 17, u6, (uint16_t) ulen);
    u6[6] = (uint8_t) (c6 >> 8);
    u6[7] = (uint8_t) c6;
    uint16_t l6 = ip6_frame(f6, 17, u6, ulen);
    memcpy(f6 + 14 + 24, other, 16);
    g_udp_deliveries = 0;
    inject(f6, l6);
    drain();
    check("UDP6: to another IPv6 address not delivered", g_udp_deliveries == 0);
}

// A SYN from 10.0.2.2:<sport> to our <dport>, checksum right.
static uint16_t syn_from(uint8_t* f, uint16_t sport, uint16_t dport, uint32_t seq, uint8_t flags, uint32_t ack) {
    uint16_t len = tcp_full(f, dport, seq, ack, flags, 65535, NULL, 0, NULL, 0);
    uint8_t* seg = f + 34;
    seg[0] = (uint8_t) (sport >> 8);
    seg[1] = (uint8_t) sport;
    seg[16] = 0;
    seg[17] = 0;
    uint8_t pseudo[12 + 20];
    memcpy(pseudo, GATEWAY, 4);
    memcpy(pseudo + 4, OUR_IP, 4);
    pseudo[8] = 0;
    pseudo[9] = 6;
    pseudo[10] = 0;
    pseudo[11] = 20;
    memcpy(pseudo + 12, seg, 20);
    uint16_t c = ip_checksum(pseudo, sizeof(pseudo));
    seg[16] = (uint8_t) (c >> 8);
    seg[17] = (uint8_t) c;
    return len;
}

// 8 spoofed SYNs fill a listener's queue; a real client's SYN still gets
// a SYN-ACK and its connection completes.
static void test_syn_flood(void) {
    uint8_t f[256];
    learn_gateway();
    int l = tcp_listen(7000);
    for (int i = 0; i < 8; i++) {
        g_tick_count++;
        inject(f, syn_from(f, (uint16_t) (30000 + i), 7000, 1000u * (uint32_t) i, 0x02, 0));
    }
    drain();
    uint64_t dropped = g_tcp_stats.half_open_dropped;
    g_out_count = 0;
    inject(f, syn_from(f, 31000, 7000, 555000, 0x02, 0));
    drain();
    bool synack = g_out_count >= 1 && out_tcp(0)[13] == 0x12 && be32(out_tcp(0) + 8) == 555001;
    check("SYN flood: a real SYN still gets a SYN-ACK", synack && g_tcp_stats.half_open_dropped == dropped + 1);
    uint32_t our_iss = synack ? out_seq(0) : 0;
    inject(f, syn_from(f, 31000, 7000, 555001, 0x10, our_iss + 1));
    drain();
    int c = tcp_accept_ready(l);
    check("SYN flood: the real connection completes and is accepted", c >= 0 && tcp_established(c));
    if (c >= 0) {
        tcp_abort(c);
    }
    tcp_unlisten(l);
    g_tick_count += 6001;
    net_poll();
}

int main(void) {
    ensure_ip_configured();
    ipv6_init_link_local();
    test_arp();
    test_backlog();
    test_reassembly();
    test_icmp();
    test_scaling_and_sack();
    test_pmtu();
    test_tiny_mss();
    test_keepalive();
    test_time_wait();
    test_zero_window_orphan();
    test_ack_validation();
    test_syn_flood();
    test_ipv6_extensions();
    test_udp_checks();
    printf("failures: %d\n", g_failures);
    return g_failures != 0;
}
