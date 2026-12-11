// UDP: no connection state or retransmission, just a port-addressed datagram
// wrapper over ip.c.

#include "udp.h"
#include "../ip/ip.h"
#include "../arp/arp.h"
#include "../netdev/netdev.h"
#include "../core/net_core.h"
#include "../ipv6/ipv6.h"
#include "../ndp/ndp.h"
#include "../../isr/isr.h"
#include "../../sched/task.h"

static const uint8_t IP_PROTOCOL_UDP = 17;

// 12-byte pseudo-header (src/dst IP, protocol, UDP length) + UDP header+payload,
// binding the checksum to the addresses, not just the datagram bytes.
static uint16_t udp_checksum(uint8_t* src_ip, uint8_t* dst_ip, uint8_t* udp_msg, uint16_t udp_len) {
    uint8_t buf[12 + 8 + UDP_MAX_PAYLOAD + 1];
    int i = 0;
    while (i < 4) {
        buf[i] = src_ip[i];
        buf[4 + i] = dst_ip[i];
        i = i + 1;
    }
    buf[8] = 0;
    buf[9] = IP_PROTOCOL_UDP;
    buf[10] = (uint8_t) (udp_len >> 8);
    buf[11] = (uint8_t) (udp_len & 0xFF);
    i = 0;
    while (i < (int) udp_len) {
        buf[12 + i] = udp_msg[i];
        i = i + 1;
    }
    uint32_t total_len = 12 + (uint32_t) udp_len;
    if ((udp_len & 1) != 0) {
        buf[12 + udp_len] = 0;
        total_len = total_len + 1;
    }
    return ip_checksum(&buf[0], total_len);
}

// Caller must place the payload at out[8..8+payload_len) first - the checksum covers it.
static void udp_build_header(uint8_t* out, uint16_t src_port, uint16_t dst_port, uint16_t payload_len, uint8_t* src_ip, uint8_t* dst_ip) {
    uint16_t udp_len = 8 + payload_len;
    out[0] = (uint8_t) (src_port >> 8);
    out[1] = (uint8_t) (src_port & 0xFF);
    out[2] = (uint8_t) (dst_port >> 8);
    out[3] = (uint8_t) (dst_port & 0xFF);
    out[4] = (uint8_t) (udp_len >> 8);
    out[5] = (uint8_t) (udp_len & 0xFF);
    out[6] = 0;
    out[7] = 0;
    uint16_t csum = udp_checksum(src_ip, dst_ip, out, udp_len);
    out[6] = (uint8_t) (csum >> 8);
    out[7] = (uint8_t) (csum & 0xFF);
}

// On-link targets are ARPed directly; anything else goes to the gateway.
// Real bug fixed with the POSIX socket layer (2026-12-05): this used to
// ARP every target directly, so a datagram to any off-subnet address
// simply failed - harmless while the only callers were DNS/DHCP talking
// to on-link servers, wrong once ring3 sockets can name any address.
static void udp_next_hop(uint8_t* target_ip, uint8_t* hop_out) {
    bool on_link = true;
    int i = 0;
    while (i < 4) {
        if ((target_ip[i] & g_subnet_mask[i]) != (g_my_ip[i] & g_subnet_mask[i])) {
            on_link = false;
        }
        i = i + 1;
    }
    i = 0;
    while (i < 4) {
        hop_out[i] = on_link ? target_ip[i] : g_gateway_ip[i];
        i = i + 1;
    }
}

// Real bug fixed 2026-12-05: frame[] and udp_checksum()'s buf[] were 128
// bytes with no length check, so any payload past 86 bytes overflowed
// the kernel stack - unreachable while only DNS/DHCP called this with
// small fixed messages, directly reachable once ring3 sockets pass their
// own lengths. Bounded to one unfragmented Ethernet frame now.
bool udp_send(uint8_t* target_ip, uint16_t dst_port, uint16_t src_port, uint8_t* payload, uint16_t payload_len) {
    if (payload_len > UDP_MAX_PAYLOAD) {
        return false;
    }
    ensure_ip_configured();
    uint8_t hop_ip[4];
    udp_next_hop(target_ip, &hop_ip[0]);
    uint8_t dest_mac[6];
    if (!arp_resolve(&hop_ip[0], &dest_mac[0])) {
        return false;
    }
    uint8_t src_mac[6];
    netdev_get_mac(&src_mac[0]);

    uint8_t frame[42 + UDP_MAX_PAYLOAD];
    int i = 0;
    while (i < 6) {
        frame[i] = dest_mac[i];
        frame[6 + i] = src_mac[i];
        i = i + 1;
    }
    frame[12] = 0x08;
    frame[13] = 0x00;

    ip_build_header(&frame[14], &g_my_ip[0], target_ip, IP_PROTOCOL_UDP, 8 + payload_len);

    i = 0;
    while (i < (int) payload_len) {
        frame[34 + 8 + i] = payload[i];
        i = i + 1;
    }
    udp_build_header(&frame[34], src_port, dst_port, payload_len, &g_my_ip[0], target_ip);

    uint16_t frame_len = 42 + payload_len;
    return netdev_send(&frame[0], frame_len);
}

typedef struct {
    uint16_t dst_port;
    const uint8_t* filter_ip;
    uint16_t filter_port;
} udp_wanted;

static bool udp_match(const uint8_t* f, uint16_t len, const void* ctx) {
    const udp_wanted* w = (const udp_wanted*) ctx;
    if (len < 42 || f[12] != 0x08 || f[13] != 0x00 || f[14] != 0x45 || f[14 + 9] != IP_PROTOCOL_UDP) {
        return false;
    }
    const uint8_t* src_ip = f + 14 + 12;
    uint16_t src_port = (uint16_t) ((f[34] << 8) | f[35]);
    uint16_t port = (uint16_t) ((f[36] << 8) | f[37]);
    bool ip_ok = w->filter_ip == NULL || (src_ip[0] == w->filter_ip[0] && src_ip[1] == w->filter_ip[1] &&
                                          src_ip[2] == w->filter_ip[2] && src_ip[3] == w->filter_ip[3]);
    return port == w->dst_port && ip_ok && (w->filter_port == 0 || src_port == w->filter_port);
}

uint16_t udp_receive_from(uint16_t dst_port, uint8_t* filter_ip, uint16_t filter_port, uint8_t* out, uint16_t max_len,
                     uint64_t timeout_ticks, uint8_t* src_ip_out, uint16_t* src_port_out) {
    // Real bug fixed 2026-12-05: this used to receive into a 160-byte
    // buffer and then copy up to max_len bytes out of it - dns.c asks for
    // 256, so a large enough reply read past the end of the stack buffer.
    // A full frame now, and the copy is bounded by what actually arrived.
    uint8_t reply[42 + UDP_MAX_PAYLOAD];
    udp_wanted wanted = {dst_port, filter_ip, filter_port};
    uint64_t start_tick = g_tick_count;
    while (g_tick_count - start_tick < timeout_ticks) {
        uint16_t len = net_receive_matching(&reply[0], (uint16_t) sizeof(reply), udp_match, &wanted);
        if (len >= 42 && reply[12] == 0x08 && reply[13] == 0x00 && reply[14 + 9] == IP_PROTOCOL_UDP) {
            uint8_t* src_ip = &reply[14 + 12];
            uint16_t src_port = (((uint16_t) reply[34]) << 8) | ((uint16_t) reply[35]);
            uint16_t port = (((uint16_t) reply[36]) << 8) | ((uint16_t) reply[37]);
            bool ip_ok = filter_ip == NULL
                || (src_ip[0] == filter_ip[0] && src_ip[1] == filter_ip[1]
                    && src_ip[2] == filter_ip[2] && src_ip[3] == filter_ip[3]);
            bool port_ok = filter_port == 0 || src_port == filter_port;
            uint16_t udp_len = (((uint16_t) reply[38]) << 8) | ((uint16_t) reply[39]);
            if (port == dst_port && ip_ok && port_ok && udp_len >= 8) {
                uint16_t payload_len = udp_len - 8;
                if (payload_len > len - 42) {
                    payload_len = len - 42;  // never trust the header past the frame
                }
                uint16_t copy_len = payload_len < max_len ? payload_len : max_len;
                int j = 0;
                while (j < (int) copy_len) {
                    out[j] = reply[42 + j];
                    j = j + 1;
                }
                if (src_ip_out != NULL) {
                    int k = 0;
                    while (k < 4) {
                        src_ip_out[k] = src_ip[k];
                        k = k + 1;
                    }
                }
                if (src_port_out != NULL) {
                    *src_port_out = src_port;
                }
                return copy_len;
            }
        }
        yield();
    }
    return 0;
}

uint16_t udp_receive(uint8_t* expected_src_ip, uint16_t expected_src_port, uint16_t expected_dst_port, uint8_t* out, uint16_t max_len) {
    return udp_receive_from(expected_dst_port, expected_src_ip, expected_src_port, out, max_len, 2000, NULL, NULL);
}

bool udp6_send(const uint8_t* dst6, uint16_t dst_port, uint16_t src_port, const uint8_t* payload,
               uint16_t payload_len) {
    if (payload_len > UDP6_MAX_PAYLOAD) {
        return false;
    }
    uint8_t mac[6];
    uint8_t src[16];
    if (!ipv6_route(dst6, src, mac)) {
        return false;
    }
    uint8_t frame[14 + 40 + 8 + UDP6_MAX_PAYLOAD];
    for (int i = 0; i < 6; i++) {
        frame[i] = mac[i];
    }
    netdev_get_mac(&frame[6]);
    frame[12] = 0x86;
    frame[13] = 0xDD;
    uint16_t udp_len = (uint16_t) (8 + payload_len);
    ipv6_build_header(&frame[14], src, (uint8_t*) dst6, IP_PROTOCOL_UDP, udp_len);
    uint8_t* udp = &frame[54];
    udp[0] = (uint8_t) (src_port >> 8);
    udp[1] = (uint8_t) src_port;
    udp[2] = (uint8_t) (dst_port >> 8);
    udp[3] = (uint8_t) dst_port;
    udp[4] = (uint8_t) (udp_len >> 8);
    udp[5] = (uint8_t) udp_len;
    udp[6] = 0;
    udp[7] = 0;
    for (uint16_t i = 0; i < payload_len; i++) {
        udp[8 + i] = payload[i];
    }
    uint16_t csum = ipv6_upper_layer_checksum(src, (uint8_t*) dst6, IP_PROTOCOL_UDP, udp, udp_len);
    if (csum == 0) {
        csum = 0xFFFF;  // RFC 8200 8.1: 0 means "no checksum", not allowed over IPv6
    }
    udp[6] = (uint8_t) (csum >> 8);
    udp[7] = (uint8_t) csum;
    return netdev_send(&frame[0], 54 + udp_len);
}
