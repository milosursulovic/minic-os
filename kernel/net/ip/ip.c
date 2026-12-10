// IPv4 layer: header construction, RFC 791 checksum, and g_my_ip. Real
// DHCP added (Faza I point 10, networking-completion arc item 2,
// kernel/net/dhcp/) - ip_init()'s hardcoded QEMU SLIRP defaults below now
// serve only as ensure_ip_configured()'s fallback if a real lease can't
// be obtained.

#include "ip.h"
#include "../dhcp/dhcp.h"
#include "../../isr/isr.h"
#include "../../drivers/io/io.h"

uint8_t g_my_ip[4];
uint8_t g_gateway_ip[4];
uint8_t g_dns_server_ip[4];
uint8_t g_subnet_mask[4];

static bool g_ip_configured;
bool g_ip_from_dhcp;

void ip_init(void) {
    g_my_ip[0] = 10;
    g_my_ip[1] = 0;
    g_my_ip[2] = 2;
    g_my_ip[3] = 15;

    g_gateway_ip[0] = 10;
    g_gateway_ip[1] = 0;
    g_gateway_ip[2] = 2;
    g_gateway_ip[3] = 2;

    g_dns_server_ip[0] = 10;
    g_dns_server_ip[1] = 0;
    g_dns_server_ip[2] = 2;
    g_dns_server_ip[3] = 3;

    g_subnet_mask[0] = 255;
    g_subnet_mask[1] = 255;
    g_subnet_mask[2] = 255;
    g_subnet_mask[3] = 0;
}

void ensure_ip_configured(void) {
    if (g_ip_configured) {
        return;
    }
    g_ip_configured = true;
    g_ip_from_dhcp = dhcp_client();
    if (!g_ip_from_dhcp) {
        ip_init();  // DHCP genuinely failed (no NIC/no server/timeout) - static fallback
    }
}

// RFC 2131 4.4.5: renew at T1 = half the lease. A failed attempt is
// retried every minute; the address stays in use meanwhile (dropping it
// would cut every connection, and the server usually just was away).
#define LEASE_RETRY_TICKS 6000
static uint64_t g_next_lease_attempt;

void ip_lease_check(void) {
    if (!g_ip_from_dhcp || g_dhcp_lease_seconds == 0 || g_dhcp_lease_seconds == 0xFFFFFFFF) {
        return;
    }
    uint64_t t1 = g_dhcp_lease_tick + (uint64_t) g_dhcp_lease_seconds * 100 / 2;
    if (g_tick_count < t1 || g_tick_count < g_next_lease_attempt) {
        return;
    }
    if (ip_renew()) {
        serial_print("DHCP: lease renewed\n");
    } else {
        serial_print("DHCP: renewal failed, retrying in a minute\n");
        g_next_lease_attempt = g_tick_count + LEASE_RETRY_TICKS;
    }
}

bool ip_renew(void) {
    g_ip_configured = true;
    if (!dhcp_client()) {
        return false;  // the addresses in use stay as they were
    }
    g_ip_from_dhcp = true;
    return true;
}

// Sum 16-bit words (odd trailing byte zero-padded), fold carry, one's complement.
uint16_t ip_checksum(uint8_t* data, uint32_t len) {
    uint32_t sum = 0;
    uint32_t i = 0;
    while (i + 1 < len) {
        uint32_t word = (((uint32_t) data[i]) << 8) | ((uint32_t) data[i + 1]);
        sum = sum + word;
        i = i + 2;
    }
    if (i < len) {
        sum = sum + (((uint32_t) data[i]) << 8);
    }
    while ((sum >> 16) != 0) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    return (uint16_t) (~sum & 0xFFFF);
}

// Builds a 20-byte IPv4 header (no options, unfragmented) at out[0..19].
void ip_build_header(uint8_t* out, uint8_t* src_ip, uint8_t* dst_ip, uint8_t protocol, uint16_t payload_len) {
    out[0] = 0x45;   // version 4, IHL 5 (20 bytes, no options)
    out[1] = 0x00;   // type of service
    uint16_t total_len = 20 + payload_len;
    out[2] = (uint8_t) (total_len >> 8);
    out[3] = (uint8_t) (total_len & 0xFF);
    out[4] = 0x00;   // identification
    out[5] = 0x00;
    out[6] = 0x40;   // flags = don't fragment, fragment offset = 0
    out[7] = 0x00;
    out[8] = 64;     // TTL
    out[9] = protocol;
    out[10] = 0;     // checksum placeholder - filled in below
    out[11] = 0;
    int i = 0;
    while (i < 4) {
        out[12 + i] = src_ip[i];
        out[16 + i] = dst_ip[i];
        i = i + 1;
    }
    uint16_t csum = ip_checksum(out, 20);
    out[10] = (uint8_t) (csum >> 8);
    out[11] = (uint8_t) (csum & 0xFF);
}
