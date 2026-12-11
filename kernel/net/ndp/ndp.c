// See ndp.h's own comment for scope. Same overall shape as
// kernel/net/arp/arp.c throughout - a fixed-size cache, no eviction/TTL,
// tick-bounded (not count-bounded) polling.

#include "ndp.h"
#include "../ipv6/ipv6.h"
#include "../arp/arp.h"
#include "../netdev/netdev.h"
#include "../core/net_core.h"
#include "../../isr/isr.h"
#include "../../sched/task.h"

static const uint8_t IP_PROTOCOL_ICMPV6 = 58;

static const uint8_t ICMPV6_TYPE_RS = 133;
static const uint8_t ICMPV6_TYPE_RA = 134;
static const uint8_t ICMPV6_TYPE_NS = 135;
static const uint8_t ICMPV6_TYPE_NA = 136;

static const uint8_t ICMPV6_OPT_SOURCE_LINK_ADDR = 1;
static const uint8_t ICMPV6_OPT_TARGET_LINK_ADDR = 2;
static const uint8_t ICMPV6_OPT_PREFIX_INFO = 3;

typedef struct {
    bool used;
    uint8_t ip6[16];
    uint8_t mac[6];
    uint64_t tick;  // when the mapping was learned
} ndp_entry;

// Same policy as kernel/net/arp/arp.c: entries expire (the next lookup
// solicits again) and a full cache replaces its oldest entry.
#define NDP_CACHE_SIZE 16
#define NDP_TTL_TICKS 6000
static ndp_entry g_ndp_cache[NDP_CACHE_SIZE];

static ndp_entry* ndp_cache_find(uint8_t* ip6) {
    for (int i = 0; i < NDP_CACHE_SIZE; i++) {
        if (g_ndp_cache[i].used && ipv6_equals(&g_ndp_cache[i].ip6[0], ip6)) {
            return &g_ndp_cache[i];
        }
    }
    return NULL;
}

static bool ndp_cache_lookup(uint8_t* ip6, uint8_t* mac_out) {
    uint64_t flags = net_lock();
    ndp_entry* e = ndp_cache_find(ip6);
    bool fresh = e != NULL && g_tick_count - e->tick < NDP_TTL_TICKS;
    if (fresh) {
        for (int j = 0; j < 6; j++) {
            mac_out[j] = e->mac[j];
        }
    }
    net_unlock(flags);
    return fresh;
}

static void ndp_cache_insert(uint8_t* ip6, uint8_t* mac) {
    uint64_t flags = net_lock();
    ndp_entry* e = ndp_cache_find(ip6);
    if (e == NULL) {
        e = &g_ndp_cache[0];
        for (int i = 0; i < NDP_CACHE_SIZE; i++) {
            if (!g_ndp_cache[i].used) {
                e = &g_ndp_cache[i];
                break;
            }
            if (g_ndp_cache[i].tick < e->tick) {
                e = &g_ndp_cache[i];
            }
        }
    }
    for (int j = 0; j < 16; j++) {
        e->ip6[j] = ip6[j];
    }
    for (int j = 0; j < 6; j++) {
        e->mac[j] = mac[j];
    }
    e->tick = g_tick_count;
    e->used = true;
    net_unlock(flags);
}

void ndp_cache_flush(void) {
    uint64_t flags = net_lock();
    for (int i = 0; i < NDP_CACHE_SIZE; i++) {
        g_ndp_cache[i].used = false;
    }
    net_unlock(flags);
}

// An NDP message of `type`. Hop limit 255 proves it came from this link -
// a router decrements it, so nothing off-link can forge an RA or NA
// (RFC 4861 6.1.2, 7.1.2).
static bool icmp6_of_type(const uint8_t* frame, uint16_t len, uint8_t type) {
    return len >= 14 + 40 + 4 && frame[12] == 0x86 && frame[13] == 0xDD && frame[14 + 6] == IP_PROTOCOL_ICMPV6 &&
           frame[14 + 7] == 255 && frame[14 + 40] == type;
}

// A Neighbor Advertisement for ctx (the target address) with its MAC.
static bool na_for(const uint8_t* frame, uint16_t len, const void* ctx) {
    return icmp6_of_type(frame, len, ICMPV6_TYPE_NA) && len >= 14 + 40 + 8 + 16 + 8 &&
           ipv6_equals((uint8_t*) frame + 14 + 40 + 8, (uint8_t*) ctx) &&
           frame[14 + 40 + 8 + 16] == ICMPV6_OPT_TARGET_LINK_ADDR;
}

static bool any_ra(const uint8_t* frame, uint16_t len, const void* ctx) {
    (void) ctx;
    return icmp6_of_type(frame, len, ICMPV6_TYPE_RA);
}

static void all_routers_multicast(uint8_t* out) {
    out[0] = 0xFF;
    out[1] = 0x02;
    int i = 2;
    while (i < 15) {
        out[i] = 0;
        i = i + 1;
    }
    out[15] = 0x02;
}

// Builds and sends one Ethernet+IPv6+ICMPv6 Neighbor Solicitation for
// target_ip6, to its solicited-node multicast address.
static void ndp_send_neighbor_solicitation(uint8_t* target_ip6) {
    ipv6_init_link_local();
    uint8_t mac[6];
    netdev_get_mac(&mac[0]);

    uint8_t sn_multicast[16];
    ipv6_solicited_node_multicast(target_ip6, &sn_multicast[0]);
    uint8_t dest_mac[6];
    ipv6_multicast_mac(&sn_multicast[0], &dest_mac[0]);

    uint8_t icmp6_msg[32];
    icmp6_msg[0] = ICMPV6_TYPE_NS;
    icmp6_msg[1] = 0;
    icmp6_msg[2] = 0;
    icmp6_msg[3] = 0;
    icmp6_msg[4] = 0;
    icmp6_msg[5] = 0;
    icmp6_msg[6] = 0;
    icmp6_msg[7] = 0;
    int i = 0;
    while (i < 16) {
        icmp6_msg[8 + i] = target_ip6[i];
        i = i + 1;
    }
    icmp6_msg[24] = ICMPV6_OPT_SOURCE_LINK_ADDR;
    icmp6_msg[25] = 1;  // option length in 8-byte units
    i = 0;
    while (i < 6) {
        icmp6_msg[26 + i] = mac[i];
        i = i + 1;
    }
    uint16_t csum = ipv6_upper_layer_checksum(&g_my_ipv6_link_local[0], &sn_multicast[0],
                                          IP_PROTOCOL_ICMPV6, &icmp6_msg[0], 32);
    icmp6_msg[2] = (uint8_t) (csum >> 8);
    icmp6_msg[3] = (uint8_t) (csum & 0xFF);

    uint8_t frame[14 + 40 + 32];
    i = 0;
    while (i < 6) {
        frame[i] = dest_mac[i];
        frame[6 + i] = mac[i];
        i = i + 1;
    }
    frame[12] = 0x86;
    frame[13] = 0xDD;
    ipv6_build_header(&frame[14], &g_my_ipv6_link_local[0], &sn_multicast[0], IP_PROTOCOL_ICMPV6, 32);
    frame[14 + 7] = 255;  // RFC 4861: every NDP message has hop limit 255
    i = 0;
    while (i < 32) {
        frame[54 + i] = icmp6_msg[i];
        i = i + 1;
    }
    netdev_send(&frame[0], 14 + 40 + 32);
}

static const uint64_t NDP_TIMEOUT_TICKS = 2000;

static bool ndp_wait_neighbor_advertisement(uint8_t* target_ip6, uint64_t timeout_ticks, uint8_t* mac_out) {
    uint8_t buf[128];
    uint64_t start_tick = g_tick_count;
    while (g_tick_count - start_tick < timeout_ticks) {
        yield();
        uint16_t len = net_receive_matching(&buf[0], 128, na_for, target_ip6);
        if (len == 0) {
            continue;
        }
        bool is_ipv6 = buf[12] == 0x86 && buf[13] == 0xDD;
        if (!is_ipv6) {
            continue;
        }
        uint8_t next_header = buf[14 + 6];
        if (next_header != IP_PROTOCOL_ICMPV6) {
            continue;
        }
        uint8_t icmp6_type = buf[14 + 40];
        if (icmp6_type != ICMPV6_TYPE_NA) {
            continue;
        }
        uint8_t* na_target = &buf[14 + 40 + 8];  // past the 4-byte header + 4-byte flags field
        if (!ipv6_equals(na_target, target_ip6)) {
            continue;
        }
        uint8_t* opt = &buf[14 + 40 + 8 + 16];
        if (opt[0] != ICMPV6_OPT_TARGET_LINK_ADDR) {
            continue;
        }
        int i = 0;
        while (i < 6) {
            mac_out[i] = opt[2 + i];
            i = i + 1;
        }
        return true;
    }
    return false;
}

bool ndp_resolve(uint8_t* target_ip6, uint8_t* mac_out) {
    if (ndp_cache_lookup(target_ip6, mac_out)) {
        return true;
    }
    if (!arp_init()) {
        return false;
    }
    ndp_send_neighbor_solicitation(target_ip6);
    if (ndp_wait_neighbor_advertisement(target_ip6, NDP_TIMEOUT_TICKS, mac_out)) {
        ndp_cache_insert(target_ip6, mac_out);
        return true;
    }
    return false;
}

static void ndp_send_router_solicitation(void) {
    ipv6_init_link_local();
    uint8_t mac[6];
    netdev_get_mac(&mac[0]);

    uint8_t all_routers[16];
    all_routers_multicast(&all_routers[0]);
    uint8_t dest_mac[6];
    ipv6_multicast_mac(&all_routers[0], &dest_mac[0]);

    uint8_t icmp6_msg[16];
    icmp6_msg[0] = ICMPV6_TYPE_RS;
    icmp6_msg[1] = 0;
    icmp6_msg[2] = 0;
    icmp6_msg[3] = 0;
    icmp6_msg[4] = 0;
    icmp6_msg[5] = 0;
    icmp6_msg[6] = 0;
    icmp6_msg[7] = 0;
    icmp6_msg[8] = ICMPV6_OPT_SOURCE_LINK_ADDR;
    icmp6_msg[9] = 1;
    int i = 0;
    while (i < 6) {
        icmp6_msg[10 + i] = mac[i];
        i = i + 1;
    }
    uint16_t csum = ipv6_upper_layer_checksum(&g_my_ipv6_link_local[0], &all_routers[0],
                                          IP_PROTOCOL_ICMPV6, &icmp6_msg[0], 16);
    icmp6_msg[2] = (uint8_t) (csum >> 8);
    icmp6_msg[3] = (uint8_t) (csum & 0xFF);

    uint8_t frame[14 + 40 + 16];
    i = 0;
    while (i < 6) {
        frame[i] = dest_mac[i];
        frame[6 + i] = mac[i];
        i = i + 1;
    }
    frame[12] = 0x86;
    frame[13] = 0xDD;
    ipv6_build_header(&frame[14], &g_my_ipv6_link_local[0], &all_routers[0], IP_PROTOCOL_ICMPV6, 16);
    frame[14 + 7] = 255;  // RFC 4861: every NDP message has hop limit 255
    i = 0;
    while (i < 16) {
        frame[54 + i] = icmp6_msg[i];
        i = i + 1;
    }
    netdev_send(&frame[0], 14 + 40 + 16);
}

// Waits for a real Router Advertisement carrying a Prefix Information
// option (type 3) - a RA with no such option (e.g. a bare default-route
// announcement) doesn't satisfy SLAAC, so polling continues past it.
static bool ndp_wait_router_advertisement(uint64_t timeout_ticks, uint8_t* prefix_out, uint8_t* prefix_len_out, uint8_t* router_ip6_out) {
    uint8_t buf[300];
    uint64_t start_tick = g_tick_count;
    while (g_tick_count - start_tick < timeout_ticks) {
        yield();
        uint16_t len = net_receive_matching(&buf[0], 300, any_ra, NULL);
        if (len == 0) {
            continue;
        }
        bool is_ipv6 = buf[12] == 0x86 && buf[13] == 0xDD;
        if (!is_ipv6) {
            continue;
        }
        uint8_t next_header = buf[14 + 6];
        if (next_header != IP_PROTOCOL_ICMPV6) {
            continue;
        }
        uint8_t icmp6_type = buf[14 + 40];
        if (icmp6_type != ICMPV6_TYPE_RA) {
            continue;
        }

        int i = 0;
        while (i < 16) {
            router_ip6_out[i] = buf[14 + 8 + i];  // IPv6 header's own source address
            i = i + 1;
        }

        uint16_t ip6_payload_len = (((uint16_t) buf[14 + 4]) << 8) | ((uint16_t) buf[14 + 5]);
        uint32_t icmp6_offset = 14 + 40;
        uint32_t opt_offset = icmp6_offset + 16;  // fixed RA header: 4(icmp)+1+1+2+4+4=16
        uint32_t msg_end = icmp6_offset + ip6_payload_len;
        if (msg_end > (uint32_t) len) {
            msg_end = len;  // never past what arrived
        }
        bool found_prefix = false;
        while (opt_offset + 2 <= msg_end) {
            uint8_t opt_type = buf[opt_offset];
            uint8_t opt_len_units = buf[opt_offset + 1];
            if (opt_len_units == 0) {
                break;  // malformed - avoid an infinite loop
            }
            uint32_t opt_len_bytes = (uint32_t) opt_len_units * 8;
            if (opt_offset + opt_len_bytes > msg_end) {
                break;  // truncated option
            }
            if (opt_type == ICMPV6_OPT_PREFIX_INFO && opt_len_bytes >= 32) {
                uint8_t prefix_length = buf[opt_offset + 2];
                i = 0;
                while (i < 16) {
                    prefix_out[i] = buf[opt_offset + 16 + i];
                    i = i + 1;
                }
                *prefix_len_out = prefix_length;
                found_prefix = true;
            }
            opt_offset = opt_offset + opt_len_bytes;
        }
        if (found_prefix) {
            return true;
        }
    }
    return false;
}

#define NDP_RS_RTO_TICKS 300
#define NDP_RS_MAX_ATTEMPTS 4

bool ndp_do_slaac(void) {
    ipv6_init_link_local();
    if (!arp_init()) {
        return false;
    }
    uint8_t prefix[16];
    uint8_t prefix_len = 0;
    uint8_t router_ip6[16];
    int attempt = 0;
    while (attempt < NDP_RS_MAX_ATTEMPTS) {
        ndp_send_router_solicitation();
        if (ndp_wait_router_advertisement(NDP_RS_RTO_TICKS, &prefix[0], &prefix_len, &router_ip6[0])) {
            ipv6_build_slaac_address(&prefix[0], prefix_len, &g_my_ipv6_global[0]);
            g_ipv6_global_valid = true;
            int i = 0;
            while (i < 16) {
                g_ipv6_default_router[i] = router_ip6[i];
                i = i + 1;
            }
            return true;
        }
        attempt = attempt + 1;
    }
    return false;
}

static bool our_ipv6_address(const uint8_t* ip6) {
    return ipv6_equals(&g_my_ipv6_link_local[0], (uint8_t*) ip6) ||
           (g_ipv6_global_valid && ipv6_equals(&g_my_ipv6_global[0], (uint8_t*) ip6));
}

// RFC 4861 7.2.4: a Neighbor Solicitation for one of our addresses gets a
// solicited Neighbor Advertisement with our MAC. Without it a peer whose
// neighbor entry for us expired (or never existed) can't deliver anything.
bool ndp_answer_solicitation(const uint8_t* frame, uint16_t len) {
    if (len < 14 + 40 + 24 || frame[12] != 0x86 || frame[13] != 0xDD || frame[14 + 6] != IP_PROTOCOL_ICMPV6) {
        return false;
    }
    const uint8_t* ip = frame + 14;
    const uint8_t* icmp = ip + 40;
    uint16_t payload_len = (uint16_t) ((ip[4] << 8) | ip[5]);
    if (icmp[0] != ICMPV6_TYPE_NS || ip[7] != 255 || payload_len < 24 || 14 + 40 + payload_len > len) {
        return false;  // RFC 4861 7.1.1: hop limit must be 255
    }
    uint8_t target[16];
    uint8_t source[16];
    for (int i = 0; i < 16; i++) {
        target[i] = icmp[8 + i];
        source[i] = ip[8 + i];
    }
    if (!our_ipv6_address(target)) {
        return false;
    }
    uint16_t check = ipv6_upper_layer_checksum(source, (uint8_t*) ip + 24, IP_PROTOCOL_ICMPV6, (uint8_t*) icmp,
                                               payload_len);
    if (check != 0) {
        return true;  // ours, but corrupt: drop it
    }
    // From the unspecified address (duplicate address detection): answer
    // all nodes, not solicited (RFC 4861 7.2.4).
    bool from_unspecified = true;
    for (int i = 0; i < 16; i++) {
        if (source[i] != 0) {
            from_unspecified = false;
        }
    }
    uint8_t dst[16];
    uint8_t dst_mac[6];
    if (from_unspecified) {
        for (int i = 0; i < 16; i++) {
            dst[i] = 0;
        }
        dst[0] = 0xFF;
        dst[1] = 0x02;
        dst[15] = 0x01;
        ipv6_multicast_mac(dst, dst_mac);
    } else {
        for (int i = 0; i < 16; i++) {
            dst[i] = source[i];
        }
        for (int i = 0; i < 6; i++) {
            dst_mac[i] = frame[6 + i];
        }
    }
    uint8_t mac[6];
    netdev_get_mac(&mac[0]);
    uint8_t na[32];
    na[0] = ICMPV6_TYPE_NA;
    na[1] = 0;
    na[2] = 0;
    na[3] = 0;
    na[4] = from_unspecified ? 0x20 : 0x60;  // Solicited (unless DAD) + Override
    na[5] = 0;
    na[6] = 0;
    na[7] = 0;
    for (int i = 0; i < 16; i++) {
        na[8 + i] = target[i];
    }
    na[24] = ICMPV6_OPT_TARGET_LINK_ADDR;
    na[25] = 1;
    for (int i = 0; i < 6; i++) {
        na[26 + i] = mac[i];
    }
    uint16_t csum = ipv6_upper_layer_checksum(target, dst, IP_PROTOCOL_ICMPV6, &na[0], 32);
    na[2] = (uint8_t) (csum >> 8);
    na[3] = (uint8_t) csum;
    uint8_t out[14 + 40 + 32];
    for (int i = 0; i < 6; i++) {
        out[i] = dst_mac[i];
        out[6 + i] = mac[i];
    }
    out[12] = 0x86;
    out[13] = 0xDD;
    ipv6_build_header(&out[14], target, dst, IP_PROTOCOL_ICMPV6, 32);
    out[14 + 7] = 255;  // RFC 4861: every NDP message has hop limit 255
    for (int i = 0; i < 32; i++) {
        out[54 + i] = na[i];
    }
    netdev_send(&out[0], sizeof(out));
    return true;
}

static bool is_link_local6(const uint8_t* ip6) {
    return ip6[0] == 0xFE && (ip6[1] & 0xC0) == 0x80;
}

bool ipv6_route(const uint8_t* dst, uint8_t* src_out, uint8_t* mac_out) {
    if (!arp_init()) {
        return false;  // brings the NIC up
    }
    ipv6_init_link_local();
    bool link_local = is_link_local6(dst);
    if (!link_local && !g_ipv6_global_valid) {
        ndp_do_slaac();  // no global address yet: ask the router for a prefix
        if (!g_ipv6_global_valid) {
            return false;
        }
    }
    // On our /64 (or link-local): the host itself. Elsewhere: the router.
    bool on_link = link_local;
    if (!link_local) {
        on_link = true;
        for (int i = 0; i < 8; i++) {
            if (dst[i] != g_my_ipv6_global[i]) {
                on_link = false;
            }
        }
    }
    bool resolved = on_link && ndp_resolve((uint8_t*) dst, mac_out);
    if (!resolved && !link_local) {
        resolved = ndp_resolve(g_ipv6_default_router, mac_out);
    }
    if (!resolved) {
        return false;
    }
    const uint8_t* src = link_local ? g_my_ipv6_link_local : g_my_ipv6_global;
    for (int i = 0; i < 16; i++) {
        src_out[i] = src[i];
    }
    return true;
}
