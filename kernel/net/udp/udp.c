// UDP: no connection state or retransmission, just a port-addressed datagram
// wrapper over ip.c.

#include "udp.h"
#include "../ip/ip.h"
#include "../arp/arp.h"
#include "../netdev/netdev.h"
#include "../../isr/isr.h"
#include "../../sched/task.h"

static const u8 IP_PROTOCOL_UDP = 17;

// 12-byte pseudo-header (src/dst IP, protocol, UDP length) + UDP header+payload,
// binding the checksum to the addresses, not just the datagram bytes.
static u16 udp_checksum(u8* src_ip, u8* dst_ip, u8* udp_msg, u16 udp_len) {
    u8 buf[12 + 8 + UDP_MAX_PAYLOAD + 1];
    int i = 0;
    while (i < 4) {
        buf[i] = src_ip[i];
        buf[4 + i] = dst_ip[i];
        i = i + 1;
    }
    buf[8] = 0;
    buf[9] = IP_PROTOCOL_UDP;
    buf[10] = (u8) (udp_len >> 8);
    buf[11] = (u8) (udp_len & 0xFF);
    i = 0;
    while (i < (int) udp_len) {
        buf[12 + i] = udp_msg[i];
        i = i + 1;
    }
    u32 total_len = 12 + (u32) udp_len;
    if ((udp_len & 1) != 0) {
        buf[12 + udp_len] = 0;
        total_len = total_len + 1;
    }
    return ip_checksum(&buf[0], total_len);
}

// Caller must place the payload at out[8..8+payload_len) first - the checksum covers it.
static void udp_build_header(u8* out, u16 src_port, u16 dst_port, u16 payload_len, u8* src_ip, u8* dst_ip) {
    u16 udp_len = 8 + payload_len;
    out[0] = (u8) (src_port >> 8);
    out[1] = (u8) (src_port & 0xFF);
    out[2] = (u8) (dst_port >> 8);
    out[3] = (u8) (dst_port & 0xFF);
    out[4] = (u8) (udp_len >> 8);
    out[5] = (u8) (udp_len & 0xFF);
    out[6] = 0;
    out[7] = 0;
    u16 csum = udp_checksum(src_ip, dst_ip, out, udp_len);
    out[6] = (u8) (csum >> 8);
    out[7] = (u8) (csum & 0xFF);
}

// On-link targets are ARPed directly; anything else goes to the gateway.
// Real bug fixed with the POSIX socket layer (2026-12-05): this used to
// ARP every target directly, so a datagram to any off-subnet address
// simply failed - harmless while the only callers were DNS/DHCP talking
// to on-link servers, wrong once ring3 sockets can name any address.
static void udp_next_hop(u8* target_ip, u8* hop_out) {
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
bool udp_send(u8* target_ip, u16 dst_port, u16 src_port, u8* payload, u16 payload_len) {
    if (payload_len > UDP_MAX_PAYLOAD) {
        return false;
    }
    ensure_ip_configured();
    u8 hop_ip[4];
    udp_next_hop(target_ip, &hop_ip[0]);
    u8 dest_mac[6];
    if (!arp_resolve(&hop_ip[0], &dest_mac[0])) {
        return false;
    }
    u8 src_mac[6];
    netdev_get_mac(&src_mac[0]);

    u8 frame[42 + UDP_MAX_PAYLOAD];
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

    u16 frame_len = 42 + payload_len;
    return netdev_send(&frame[0], frame_len);
}

u16 udp_receive_from(u16 dst_port, u8* filter_ip, u16 filter_port, u8* out, u16 max_len,
                     u64 timeout_ticks, u8* src_ip_out, u16* src_port_out) {
    // Real bug fixed 2026-12-05: this used to receive into a 160-byte
    // buffer and then copy up to max_len bytes out of it - dns.c asks for
    // 256, so a large enough reply read past the end of the stack buffer.
    // A full frame now, and the copy is bounded by what actually arrived.
    u8 reply[42 + UDP_MAX_PAYLOAD];
    u64 start_tick = g_tick_count;
    while (g_tick_count - start_tick < timeout_ticks) {
        u16 len = netdev_receive(&reply[0], (u16) sizeof(reply));
        if (len >= 42 && reply[12] == 0x08 && reply[13] == 0x00 && reply[14 + 9] == IP_PROTOCOL_UDP) {
            u8* src_ip = &reply[14 + 12];
            u16 src_port = (((u16) reply[34]) << 8) | ((u16) reply[35]);
            u16 port = (((u16) reply[36]) << 8) | ((u16) reply[37]);
            bool ip_ok = filter_ip == NULL
                || (src_ip[0] == filter_ip[0] && src_ip[1] == filter_ip[1]
                    && src_ip[2] == filter_ip[2] && src_ip[3] == filter_ip[3]);
            bool port_ok = filter_port == 0 || src_port == filter_port;
            u16 udp_len = (((u16) reply[38]) << 8) | ((u16) reply[39]);
            if (port == dst_port && ip_ok && port_ok && udp_len >= 8) {
                u16 payload_len = udp_len - 8;
                if (payload_len > len - 42) {
                    payload_len = len - 42;  // never trust the header past the frame
                }
                u16 copy_len = payload_len < max_len ? payload_len : max_len;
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

u16 udp_receive(u8* expected_src_ip, u16 expected_src_port, u16 expected_dst_port, u8* out, u16 max_len) {
    return udp_receive_from(expected_dst_port, expected_src_ip, expected_src_port, out, max_len, 2000, NULL, NULL);
}
