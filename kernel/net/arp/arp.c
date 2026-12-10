// ARP (RFC 826): resolver with an expiring cache, plus the responder -
// a request for our address is answered, or nothing on a real network can
// reach us once its own cache entry for us expires.
// Our own IP (net/ip.c's g_my_ip) is now real DHCP-negotiated (kernel/net/dhcp/),
// with ip_init()'s old hardcoded value surviving only as ensure_ip_configured()'s
// fallback if DHCP genuinely fails.

#include "arp.h"
#include "../netdev/netdev.h"
#include "../core/net_core.h"
#include "../e1000/e1000.h"  // e1000_init/e1000_init_rings - real e1000-specific bring-up, unrelated to netdev's send/receive/get_mac dispatch (rtw89_init() is WiFi's own, separate init path, kmain.c)
#include "../ip/ip.h"
#include "../rtw89/wifi_manager.h"
#include "../../isr/isr.h"
#include "../../sched/task.h"

typedef struct {
    bool used;
    uint8_t ip[4];
    uint8_t mac[6];
    uint64_t tick;  // when the mapping was last confirmed
} arp_entry;

// Entries expire after ARP_TTL_TICKS (then the next lookup asks again);
// a full cache replaces its oldest entry. A neighbor that changes MAC (a
// replaced router, a different network after a new lease) is relearned
// within a minute instead of never.
#define ARP_CACHE_SIZE 16
#define ARP_TTL_TICKS 6000
static arp_entry g_arp_cache[ARP_CACHE_SIZE];

static bool g_arp_nic_ready;

// Lazily brings the NIC up exactly once.
bool arp_init(void) {
    if (g_arp_nic_ready || g_wifi_state == WIFI_STATE_CONNECTED) {
        return true;  // a link is up (WiFi needs no e1000)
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

static arp_entry* arp_cache_find(const uint8_t* ip) {
    for (int i = 0; i < ARP_CACHE_SIZE; i++) {
        if (g_arp_cache[i].used && ip_equals(g_arp_cache[i].ip, (uint8_t*) ip)) {
            return &g_arp_cache[i];
        }
    }
    return NULL;
}

static bool arp_cache_lookup(uint8_t* ip, uint8_t* mac_out) {
    uint64_t flags = net_lock();
    arp_entry* e = arp_cache_find(ip);
    bool fresh = e != NULL && g_tick_count - e->tick < ARP_TTL_TICKS;
    if (fresh) {
        for (int j = 0; j < 6; j++) {
            mac_out[j] = e->mac[j];
        }
    }
    net_unlock(flags);
    return fresh;
}

static void arp_cache_store(const uint8_t* ip, const uint8_t* mac) {
    uint64_t flags = net_lock();
    arp_entry* e = arp_cache_find(ip);
    if (e == NULL) {
        e = &g_arp_cache[0];
        for (int i = 0; i < ARP_CACHE_SIZE; i++) {
            if (!g_arp_cache[i].used) {
                e = &g_arp_cache[i];
                break;
            }
            if (g_arp_cache[i].tick < e->tick) {
                e = &g_arp_cache[i];
            }
        }
    }
    for (int j = 0; j < 4; j++) {
        e->ip[j] = ip[j];
    }
    for (int j = 0; j < 6; j++) {
        e->mac[j] = mac[j];
    }
    e->tick = g_tick_count;
    e->used = true;
    net_unlock(flags);
}

void arp_cache_flush(void) {
    uint64_t flags = net_lock();
    for (int i = 0; i < ARP_CACHE_SIZE; i++) {
        g_arp_cache[i].used = false;
    }
    net_unlock(flags);
}

// One ARP packet: op 1 (request) or 2 (reply).
static void arp_send(uint16_t op, const uint8_t* dst_mac, const uint8_t* target_mac, const uint8_t* target_ip) {
    uint8_t mac[6];
    netdev_get_mac(&mac[0]);
    uint8_t frame[60];
    for (int i = 0; i < 60; i++) {
        frame[i] = 0;
    }
    for (int i = 0; i < 6; i++) {
        frame[i] = dst_mac[i];
        frame[6 + i] = mac[i];
        frame[22 + i] = mac[i];
        frame[32 + i] = target_mac[i];
    }
    frame[12] = 0x08;
    frame[13] = 0x06;
    frame[15] = 0x01;  // Ethernet
    frame[16] = 0x08;  // IPv4
    frame[18] = 6;
    frame[19] = 4;
    frame[21] = (uint8_t) op;
    for (int i = 0; i < 4; i++) {
        frame[28 + i] = g_my_ip[i];
        frame[38 + i] = target_ip[i];
    }
    netdev_send(&frame[0], 60);
}

// net_core.c, for every ARP frame. RFC 826: if we already know the
// sender, refresh its MAC (merge); a request for our address gets a
// reply and teaches us the asker. True if the frame needs nobody else.
bool arp_handle_frame(const uint8_t* frame, uint16_t len) {
    if (len < 42 || frame[14] != 0 || frame[15] != 1 || frame[16] != 0x08 || frame[17] != 0 || frame[18] != 6 ||
        frame[19] != 4) {
        return false;
    }
    const uint8_t* sender_mac = frame + 22;
    const uint8_t* sender_ip = frame + 28;
    const uint8_t* target_ip = frame + 38;
    bool for_us = ip_equals((uint8_t*) target_ip, g_my_ip) && (g_my_ip[0] | g_my_ip[1] | g_my_ip[2] | g_my_ip[3]) != 0;
    bool sender_valid = (sender_ip[0] | sender_ip[1] | sender_ip[2] | sender_ip[3]) != 0 && (sender_mac[0] & 1) == 0;
    if (sender_valid) {
        uint64_t flags = net_lock();
        bool known = arp_cache_find(sender_ip) != NULL;
        net_unlock(flags);
        if (known || for_us) {
            arp_cache_store(sender_ip, sender_mac);
        }
    }
    if (frame[21] == 1 && for_us) {
        arp_send(2, sender_mac, sender_mac, sender_ip);
        return true;
    }
    return false;  // replies stay in the backlog for arp_resolve()
}

static void arp_send_request(uint8_t* target_ip) {
    static const uint8_t broadcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    static const uint8_t unknown[6] = {0, 0, 0, 0, 0, 0};
    ensure_ip_configured();  // idempotent: g_my_ip must be valid
    arp_send(1, broadcast, unknown, target_ip);
}

static bool arp_reply_from(const uint8_t* frame, uint16_t len, const void* ctx) {
    return len >= 42 && frame[12] == 0x08 && frame[13] == 0x06 && frame[20] == 0x00 && frame[21] == 0x02 &&
           ip_equals((uint8_t*) frame + 28, (uint8_t*) ctx);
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
        uint16_t len = net_receive_matching(&reply[0], 64, arp_reply_from, target_ip);
        if (len > 0) {
            for (int j = 0; j < 6; j++) {
                mac_out[j] = reply[22 + j];
            }
            arp_cache_store(target_ip, mac_out);
            return true;
        }
        yield();  // this runs on a background worker task now
    }
    return false;
}
