// ARP resolver (client only, no responder) with a fixed-size cache and no eviction/TTL.
// Our own IP (net/ip.c's g_my_ip) is now real DHCP-negotiated (kernel/net/dhcp/),
// with ip_init()'s old hardcoded value surviving only as ensure_ip_configured()'s
// fallback if DHCP genuinely fails.

#include "arp.h"
#include "../netdev/netdev.h"
#include "../core/net_core.h"
#include "../e1000/e1000.h"  // e1000_init/e1000_init_rings - real e1000-specific bring-up, unrelated to netdev's send/receive/get_mac dispatch (rtw89_init() is WiFi's own, separate init path, kmain.c)
#include "../ip/ip.h"
#include "../../isr/isr.h"
#include "../../sched/task.h"

typedef struct {
    bool used;
    uint8_t ip[4];
    uint8_t mac[6];
} arp_entry;

#define ARP_CACHE_SIZE 8
static arp_entry g_arp_cache[ARP_CACHE_SIZE];
static uint32_t g_arp_cache_count;

static bool g_arp_nic_ready;

// Lazily brings the NIC up exactly once.
bool arp_init(void) {
    if (g_arp_nic_ready) {
        return true;
    }
    if (!e1000_init()) {
        return false;
    }
    if (!e1000_init_rings()) {
        return false;
    }
    g_arp_nic_ready = true;
    return true;
}

bool ip_equals(uint8_t* a, uint8_t* b) {
    return a[0] == b[0] && a[1] == b[1] && a[2] == b[2] && a[3] == b[3];
}

static bool arp_cache_lookup(uint8_t* ip, uint8_t* mac_out) {
    uint32_t i = 0;
    while (i < g_arp_cache_count) {
        if (g_arp_cache[i].used && ip_equals(&g_arp_cache[i].ip[0], ip)) {
            uint32_t j = 0;
            while (j < 6) {
                mac_out[j] = g_arp_cache[i].mac[j];
                j = j + 1;
            }
            return true;
        }
        i = i + 1;
    }
    return false;
}

static void arp_cache_insert(uint8_t* ip, uint8_t* mac) {
    if (g_arp_cache_count >= ARP_CACHE_SIZE) {
        return;
    }
    uint32_t slot = g_arp_cache_count;
    g_arp_cache[slot].used = true;
    uint32_t j = 0;
    while (j < 4) {
        g_arp_cache[slot].ip[j] = ip[j];
        j = j + 1;
    }
    j = 0;
    while (j < 6) {
        g_arp_cache[slot].mac[j] = mac[j];
        j = j + 1;
    }
    g_arp_cache_count = g_arp_cache_count + 1;
}

// Builds and sends one Ethernet+ARP request frame for target_ip.
// ensure_ip_configured() (real DHCP now, kernel/net/dhcp/) is idempotent,
// called here to guarantee g_my_ip is valid.
static void arp_send_request(uint8_t* target_ip) {
    uint8_t mac[6];
    netdev_get_mac(&mac[0]);

    uint8_t frame[60];
    int i = 0;
    while (i < 60) {
        frame[i] = 0;
        i = i + 1;
    }
    i = 0;
    while (i < 6) {
        frame[i] = 0xFF;
        i = i + 1;
    }
    i = 0;
    while (i < 6) {
        frame[6 + i] = mac[i];
        i = i + 1;
    }
    frame[12] = 0x08;
    frame[13] = 0x06;
    frame[14] = 0x00;
    frame[15] = 0x01;
    frame[16] = 0x08;
    frame[17] = 0x00;
    frame[18] = 6;
    frame[19] = 4;
    frame[20] = 0x00;
    frame[21] = 0x01;
    i = 0;
    while (i < 6) {
        frame[22 + i] = mac[i];
        i = i + 1;
    }
    ensure_ip_configured();
    i = 0;
    while (i < 4) {
        frame[28 + i] = g_my_ip[i];
        i = i + 1;
    }
    i = 0;
    while (i < 4) {
        frame[38 + i] = target_ip[i];
        i = i + 1;
    }

    netdev_send(&frame[0], 60);
}

// Cache hit returns immediately; a miss sends a request and polls for a
// matching reply against a tick-based (not instruction-count) timeout.
static const uint64_t ARP_TIMEOUT_TICKS = 2000;

bool arp_resolve(uint8_t* target_ip, uint8_t* mac_out) {
    if (arp_cache_lookup(target_ip, mac_out)) {
        return true;
    }
    if (!arp_init()) {
        return false;
    }

    arp_send_request(target_ip);

    uint8_t reply[64];
    uint64_t start_tick = g_tick_count;
    while (g_tick_count - start_tick < ARP_TIMEOUT_TICKS) {
        uint16_t len = net_receive_unclaimed(&reply[0], 64);
        if (len > 0) {
            bool is_arp = reply[12] == 0x08 && reply[13] == 0x06;
            bool is_reply_op = reply[20] == 0x00 && reply[21] == 0x02;
            if (is_arp && is_reply_op && ip_equals(&reply[28], target_ip)) {
                uint32_t j = 0;
                while (j < 6) {
                    mac_out[j] = reply[22 + j];
                    j = j + 1;
                }
                arp_cache_insert(target_ip, mac_out);
                return true;
            }
        }
        yield();  // this runs on a background worker task now
    }
    return false;
}
