// ICMP echo (ping) only - no other message types.

#include "icmp.h"
#include "../ip/ip.h"
#include "../arp/arp.h"
#include "../netdev/netdev.h"
#include "../core/net_core.h"
#include "../../isr/isr.h"
#include "../../sched/task.h"

static const uint8_t ICMP_ECHO_REQUEST = 8;
static const uint8_t ICMP_ECHO_REPLY = 0;
static const uint8_t IP_PROTOCOL_ICMP = 1;

// Resolves target_ip's MAC, sends an echo request, and polls (tick-bounded)
// for a reply matching EtherType/protocol/source IP/type/identifier/sequence.
typedef struct {
    const uint8_t* from;
    uint16_t identifier;
    uint16_t sequence;
} echo_wanted;

static bool echo_reply_match(const uint8_t* f, uint16_t len, const void* ctx) {
    const echo_wanted* w = (const echo_wanted*) ctx;
    return len >= 42 && f[12] == 0x08 && f[13] == 0x00 && f[14] == 0x45 && f[14 + 9] == IP_PROTOCOL_ICMP &&
           f[34] == ICMP_ECHO_REPLY && f[26] == w->from[0] && f[27] == w->from[1] && f[28] == w->from[2] &&
           f[29] == w->from[3] && ((f[38] << 8) | f[39]) == w->identifier && ((f[40] << 8) | f[41]) == w->sequence;
}

bool icmp_ping(uint8_t* target_ip, uint16_t identifier, uint16_t sequence) {
    ensure_ip_configured();  // real DHCP now - must run before reading g_gateway_ip below, not after

    // Real routing, not a direct ARP for target_ip: that only ever worked
    // for QEMU SLIRP's own fake local hosts (10.0.2.2/10.0.2.3, which
    // answer ARP themselves) - any real destination (an actual internet
    // host, e.g. whatever DNS resolved google.com to) never answers an
    // ARP request on this virtual segment at all, so the ping would
    // silently never even get sent. Same fix kernel/net/tcp/tcp.c's
    // tcp_fetch_conn() already established: always resolve the gateway's
    // MAC as the frame's next hop, keep the IP header's destination as
    // the real target_ip - the gateway (SLIRP) does the actual routing.
    uint8_t dest_mac[6];
    if (!arp_resolve(&g_gateway_ip[0], &dest_mac[0])) {
        return false;
    }
    uint8_t src_mac[6];
    netdev_get_mac(&src_mac[0]);

    // 8-byte ICMP header + a small, fixed 4-byte payload.
    uint8_t icmp_msg[12];
    icmp_msg[0] = ICMP_ECHO_REQUEST;
    icmp_msg[1] = 0;
    icmp_msg[2] = 0;   // checksum placeholder
    icmp_msg[3] = 0;
    icmp_msg[4] = (uint8_t) (identifier >> 8);
    icmp_msg[5] = (uint8_t) (identifier & 0xFF);
    icmp_msg[6] = (uint8_t) (sequence >> 8);
    icmp_msg[7] = (uint8_t) (sequence & 0xFF);
    icmp_msg[8] = (uint8_t) 'p';
    icmp_msg[9] = (uint8_t) 'i';
    icmp_msg[10] = (uint8_t) 'n';
    icmp_msg[11] = (uint8_t) 'g';
    uint16_t icmp_csum = ip_checksum(&icmp_msg[0], 12);
    icmp_msg[2] = (uint8_t) (icmp_csum >> 8);
    icmp_msg[3] = (uint8_t) (icmp_csum & 0xFF);

    // Ethernet (14) + IPv4 (20) + ICMP (12) = 46 bytes.
    uint8_t frame[64];
    int i = 0;
    while (i < 64) {
        frame[i] = 0;
        i = i + 1;
    }
    i = 0;
    while (i < 6) {
        frame[i] = dest_mac[i];
        i = i + 1;
    }
    i = 0;
    while (i < 6) {
        frame[6 + i] = src_mac[i];
        i = i + 1;
    }
    frame[12] = 0x08;   // EtherType = 0x0800 (IPv4)
    frame[13] = 0x00;

    ip_build_header(&frame[14], &g_my_ip[0], target_ip, IP_PROTOCOL_ICMP, 12);

    i = 0;
    while (i < 12) {
        frame[34 + i] = icmp_msg[i];
        i = i + 1;
    }

    if (!netdev_send(&frame[0], 46)) {
        return false;
    }

    uint8_t reply[128];
    echo_wanted wanted = {target_ip, identifier, sequence};
    uint64_t start_tick = g_tick_count;
    while (g_tick_count - start_tick < 2000) {
        uint16_t len = net_receive_matching(&reply[0], 128, echo_reply_match, &wanted);
        if (len > 0) {
            bool is_ip = reply[12] == 0x08 && reply[13] == 0x00;
            if (is_ip) {
                // Assumes IHL=5 (no options) - safe since we never send options.
                uint8_t proto = reply[14 + 9];
                bool is_icmp = proto == IP_PROTOCOL_ICMP;
                bool src_matches = reply[14 + 12] == target_ip[0]
                    && reply[14 + 13] == target_ip[1]
                    && reply[14 + 14] == target_ip[2]
                    && reply[14 + 15] == target_ip[3];
                uint8_t icmp_type = reply[34];
                bool is_echo_reply = icmp_type == ICMP_ECHO_REPLY;
                uint16_t reply_id = (((uint16_t) reply[38]) << 8) | ((uint16_t) reply[39]);
                uint16_t reply_seq = (((uint16_t) reply[40]) << 8) | ((uint16_t) reply[41]);
                if (is_icmp && src_matches && is_echo_reply
                    && reply_id == identifier && reply_seq == sequence) {
                    return true;
                }
            }
        }
        yield();  // this runs on a background worker task now
    }
    return false;
}
