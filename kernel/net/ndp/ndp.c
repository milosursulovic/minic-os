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
} ndp_entry;

#define NDP_CACHE_SIZE 8
static ndp_entry g_ndp_cache[NDP_CACHE_SIZE];
static uint32_t g_ndp_cache_count;

static bool ndp_cache_lookup(uint8_t* ip6, uint8_t* mac_out) {
    uint32_t i = 0;
    while (i < g_ndp_cache_count) {
        if (g_ndp_cache[i].used && ipv6_equals(&g_ndp_cache[i].ip6[0], ip6)) {
            uint32_t j = 0;
            while (j < 6) {
                mac_out[j] = g_ndp_cache[i].mac[j];
                j = j + 1;
            }
            return true;
        }
        i = i + 1;
    }
    return false;
}

static void ndp_cache_insert(uint8_t* ip6, uint8_t* mac) {
    if (g_ndp_cache_count >= NDP_CACHE_SIZE) {
        return;
    }
    uint32_t slot = g_ndp_cache_count;
    g_ndp_cache[slot].used = true;
    uint32_t j = 0;
    while (j < 16) {
        g_ndp_cache[slot].ip6[j] = ip6[j];
        j = j + 1;
    }
    j = 0;
    while (j < 6) {
        g_ndp_cache[slot].mac[j] = mac[j];
        j = j + 1;
    }
    g_ndp_cache_count = g_ndp_cache_count + 1;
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
        uint16_t len = net_receive_unclaimed(&buf[0], 128);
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
        uint16_t len = net_receive_unclaimed(&buf[0], 300);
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
        bool found_prefix = false;
        while (opt_offset + 1 < msg_end && opt_offset + 1 < (uint32_t) len) {
            uint8_t opt_type = buf[opt_offset];
            uint8_t opt_len_units = buf[opt_offset + 1];
            if (opt_len_units == 0) {
                break;  // malformed - avoid an infinite loop
            }
            uint32_t opt_len_bytes = (uint32_t) opt_len_units * 8;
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
