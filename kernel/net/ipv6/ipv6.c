// See ipv6.h's own comment for scope.

#include "ipv6.h"
#include "../ip/ip.h"
#include "../netdev/netdev.h"

uint8_t g_my_ipv6_link_local[16];
uint8_t g_my_ipv6_global[16];
bool g_ipv6_global_valid;
uint8_t g_ipv6_default_router[16];

static bool g_ipv6_link_local_ready;

bool ipv6_equals(uint8_t* a, uint8_t* b) {
    int i = 0;
    while (i < 16) {
        if (a[i] != b[i]) {
            return false;
        }
        i = i + 1;
    }
    return true;
}

// RFC 4291 appendix A: split the 6-byte MAC around the middle, insert
// ff:fe, flip the universal/local bit (bit 1 of the first byte) - the
// standard modified-EUI-64 interface identifier.
static void mac_to_eui64(uint8_t* mac, uint8_t* out) {
    out[0] = mac[0] ^ 0x02;
    out[1] = mac[1];
    out[2] = mac[2];
    out[3] = 0xFF;
    out[4] = 0xFE;
    out[5] = mac[3];
    out[6] = mac[4];
    out[7] = mac[5];
}

void ipv6_init_link_local(void) {
    if (g_ipv6_link_local_ready) {
        return;
    }
    uint8_t mac[6];
    netdev_eth_get_mac(&mac[0]);
    uint8_t eui64[8];
    mac_to_eui64(&mac[0], &eui64[0]);

    g_my_ipv6_link_local[0] = 0xFE;
    g_my_ipv6_link_local[1] = 0x80;
    int i = 2;
    while (i < 8) {
        g_my_ipv6_link_local[i] = 0;
        i = i + 1;
    }
    i = 0;
    while (i < 8) {
        g_my_ipv6_link_local[8 + i] = eui64[i];
        i = i + 1;
    }
    g_ipv6_link_local_ready = true;
}

// Combines an advertised prefix (RA's Prefix Information option) with our
// own EUI-64 interface ID - the real RFC 4862 SLAAC mechanism. Exposed
// for kernel/net/ndp/ndp.c's ndp_do_slaac() to call once it has a real RA.
void ipv6_build_slaac_address(uint8_t* prefix, uint8_t prefix_len, uint8_t* out) {
    (void) prefix_len;  // this kernel only ever forms /64 SLAAC addresses - the only prefix length RFC 4862 SLAAC actually supports
    uint8_t mac[6];
    netdev_eth_get_mac(&mac[0]);
    uint8_t eui64[8];
    mac_to_eui64(&mac[0], &eui64[0]);
    int i = 0;
    while (i < 8) {
        out[i] = prefix[i];
        i = i + 1;
    }
    i = 0;
    while (i < 8) {
        out[8 + i] = eui64[i];
        i = i + 1;
    }
}

void ipv6_build_header(uint8_t* out, uint8_t* src_ip6, uint8_t* dst_ip6, uint8_t next_header, uint16_t payload_len) {
    out[0] = 0x60;  // version 6, traffic class high nibble = 0
    out[1] = 0x00;  // traffic class low nibble + flow label high nibble
    out[2] = 0x00;  // flow label
    out[3] = 0x00;
    out[4] = (uint8_t) (payload_len >> 8);
    out[5] = (uint8_t) (payload_len & 0xFF);
    out[6] = next_header;
    out[7] = 64;    // hop limit - same value kernel/net/ip/ip.c's IPv4 TTL already uses
    int i = 0;
    while (i < 16) {
        out[8 + i] = src_ip6[i];
        out[24 + i] = dst_ip6[i];
        i = i + 1;
    }
}

// One's-complement sum of 16-bit big-endian words (an odd last byte is
// padded with zero).
static uint32_t sum_words(uint32_t sum, const uint8_t* data, uint32_t len) {
    uint32_t i = 0;
    for (; i + 1 < len; i += 2) {
        sum += ((uint32_t) data[i] << 8) | data[i + 1];
    }
    if (i < len) {
        sum += (uint32_t) data[i] << 8;
    }
    return (sum & 0xFFFF) + (sum >> 16);  // folded so it can't overflow across calls
}

// Summed in place over the pseudo-header (RFC 8200 8.1) and the segment -
// no copy, so a segment of any length (a reassembled 64KB datagram) is fine.
uint16_t ipv6_upper_layer_checksum(uint8_t* src_ip6, uint8_t* dst_ip6, uint8_t next_header, uint8_t* segment, uint16_t segment_len) {
    uint8_t pseudo[8] = {0, 0, (uint8_t) (segment_len >> 8), (uint8_t) segment_len, 0, 0, 0, next_header};
    uint32_t sum = sum_words(0, src_ip6, 16);
    sum = sum_words(sum, dst_ip6, 16);
    sum = sum_words(sum, pseudo, 8);
    sum = sum_words(sum, segment, segment_len);
    while ((sum >> 16) != 0) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    return (uint16_t) (~sum & 0xFFFF);
}

void ipv6_solicited_node_multicast(uint8_t* target_ip6, uint8_t* out) {
    out[0] = 0xFF;
    out[1] = 0x02;
    int i = 2;
    while (i < 11) {
        out[i] = 0;
        i = i + 1;
    }
    out[11] = 0x01;
    out[12] = 0xFF;
    out[13] = target_ip6[13];
    out[14] = target_ip6[14];
    out[15] = target_ip6[15];
}

void ipv6_multicast_mac(uint8_t* ip6_multicast_addr, uint8_t* mac_out) {
    mac_out[0] = 0x33;
    mac_out[1] = 0x33;
    mac_out[2] = ip6_multicast_addr[12];
    mac_out[3] = ip6_multicast_addr[13];
    mac_out[4] = ip6_multicast_addr[14];
    mac_out[5] = ip6_multicast_addr[15];
}
