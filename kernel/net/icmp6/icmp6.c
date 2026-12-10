// See icmp6.h's own comment for scope.

#include "icmp6.h"
#include "../ipv6/ipv6.h"
#include "../ndp/ndp.h"
#include "../netdev/netdev.h"
#include "../core/net_core.h"
#include "../../isr/isr.h"
#include "../../sched/task.h"

static const uint8_t IP_PROTOCOL_ICMPV6 = 58;
static const uint8_t ICMPV6_ECHO_REQUEST = 128;
static const uint8_t ICMPV6_ECHO_REPLY = 129;

static bool is_link_local(uint8_t* ip6) {
    return ip6[0] == 0xFE && (ip6[1] & 0xC0) == 0x80;
}

// Resolves target_ip6's MAC, sends an echo request, and polls (tick-bounded)
// for a reply matching EtherType/next-header/source address/type/identifier/sequence.
typedef struct {
    uint8_t* from;
    uint16_t identifier;
    uint16_t sequence;
} echo6_wanted;

static bool echo6_reply_match(const uint8_t* f, uint16_t len, const void* ctx) {
    const echo6_wanted* w = (const echo6_wanted*) ctx;
    return len >= 14 + 40 + 8 && f[12] == 0x86 && f[13] == 0xDD && f[14 + 6] == IP_PROTOCOL_ICMPV6 &&
           f[14 + 40] == ICMPV6_ECHO_REPLY && ipv6_equals((uint8_t*) f + 14 + 8, w->from) &&
           ((f[14 + 44] << 8) | f[14 + 45]) == w->identifier && ((f[14 + 46] << 8) | f[14 + 47]) == w->sequence;
}

bool icmp6_ping(uint8_t* target_ip6, uint16_t identifier, uint16_t sequence) {
    ipv6_init_link_local();

    uint8_t* src_ip6 = &g_my_ipv6_link_local[0];
    if (!is_link_local(target_ip6) && g_ipv6_global_valid) {
        src_ip6 = &g_my_ipv6_global[0];
    }

    // Real routing, not always a direct NDP resolve for target_ip6: an
    // off-link (non-link-local) target must go via the default router's
    // own MAC while the IPv6 header's destination stays the real target -
    // same "route via the gateway's link-layer address" pattern
    // kernel/net/icmp/icmp.c's own icmp_ping() already uses for IPv4.
    uint8_t dest_mac[6];
    bool resolved;
    if (is_link_local(target_ip6)) {
        resolved = ndp_resolve(target_ip6, &dest_mac[0]);
    } else if (g_ipv6_global_valid) {
        resolved = ndp_resolve(&g_ipv6_default_router[0], &dest_mac[0]);
    } else {
        resolved = false;  // off-link and no default router - can't route at all
    }
    if (!resolved) {
        return false;
    }

    uint8_t src_mac[6];
    netdev_get_mac(&src_mac[0]);

    // 4-byte ICMPv6 header + a small, fixed 4-byte payload (same shape
    // kernel/net/icmp/icmp.c's own ICMPv4 echo uses).
    uint8_t icmp6_msg[12];
    icmp6_msg[0] = ICMPV6_ECHO_REQUEST;
    icmp6_msg[1] = 0;
    icmp6_msg[2] = 0;   // checksum placeholder
    icmp6_msg[3] = 0;
    icmp6_msg[4] = (uint8_t) (identifier >> 8);
    icmp6_msg[5] = (uint8_t) (identifier & 0xFF);
    icmp6_msg[6] = (uint8_t) (sequence >> 8);
    icmp6_msg[7] = (uint8_t) (sequence & 0xFF);
    icmp6_msg[8] = (uint8_t) 'p';
    icmp6_msg[9] = (uint8_t) 'i';
    icmp6_msg[10] = (uint8_t) 'n';
    icmp6_msg[11] = (uint8_t) 'g';
    uint16_t csum = ipv6_upper_layer_checksum(src_ip6, target_ip6, IP_PROTOCOL_ICMPV6, &icmp6_msg[0], 12);
    icmp6_msg[2] = (uint8_t) (csum >> 8);
    icmp6_msg[3] = (uint8_t) (csum & 0xFF);

    // Ethernet (14) + IPv6 (40) + ICMPv6 (12) = 66 bytes.
    uint8_t frame[66];
    int i = 0;
    while (i < 6) {
        frame[i] = dest_mac[i];
        frame[6 + i] = src_mac[i];
        i = i + 1;
    }
    frame[12] = 0x86;   // EtherType = 0x86DD (IPv6)
    frame[13] = 0xDD;

    ipv6_build_header(&frame[14], src_ip6, target_ip6, IP_PROTOCOL_ICMPV6, 12);

    i = 0;
    while (i < 12) {
        frame[54 + i] = icmp6_msg[i];
        i = i + 1;
    }

    if (!netdev_send(&frame[0], 66)) {
        return false;
    }

    uint8_t reply[128];
    echo6_wanted wanted = {target_ip6, identifier, sequence};
    uint64_t start_tick = g_tick_count;
    while (g_tick_count - start_tick < 2000) {
        uint16_t len = net_receive_matching(&reply[0], 128, echo6_reply_match, &wanted);
        if (len > 0) {
            bool is_ipv6 = reply[12] == 0x86 && reply[13] == 0xDD;
            if (is_ipv6) {
                uint8_t next_header = reply[14 + 6];
                bool is_icmp6 = next_header == IP_PROTOCOL_ICMPV6;
                bool src_matches = ipv6_equals(&reply[14 + 8], target_ip6);
                uint8_t icmp6_type = reply[14 + 40];
                bool is_echo_reply = icmp6_type == ICMPV6_ECHO_REPLY;
                uint16_t reply_id = (((uint16_t) reply[14 + 40 + 4]) << 8) | ((uint16_t) reply[14 + 40 + 5]);
                uint16_t reply_seq = (((uint16_t) reply[14 + 40 + 6]) << 8) | ((uint16_t) reply[14 + 40 + 7]);
                if (is_icmp6 && src_matches && is_echo_reply
                    && reply_id == identifier && reply_seq == sequence) {
                    return true;
                }
            }
        }
        yield();  // this runs on a background worker task now
    }
    return false;
}
