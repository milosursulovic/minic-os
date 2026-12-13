// Real network-device dispatch layer - see netdev.h.

#include "netdev.h"
#include "../rtw89/wifi_manager.h"
#include "../rtw89/rtw89.h"
#include "../e1000/e1000.h"
#include "../pcnet/pcnet.h"

// The wired NIC netdev_eth_init() brought up.
enum { ETH_NONE, ETH_E1000, ETH_PCNET };
static int g_eth;

bool netdev_eth_init(void) {
    if (g_eth != ETH_NONE) {
        return true;
    }
    if (e1000_init()) {
        if (!e1000_init_rings()) {
            return false;
        }
        g_eth = ETH_E1000;
        return true;
    }
    if (pcnet_init()) {
        g_eth = ETH_PCNET;
        return true;
    }
    return false;
}

bool netdev_eth_present(void) {
    return g_eth != ETH_NONE;
}

bool netdev_eth_link_up(void) {
    return g_eth == ETH_E1000 ? e1000_link_up() : g_eth == ETH_PCNET ? pcnet_link_up() : false;
}

void netdev_eth_get_mac(uint8_t* mac_out) {
    if (g_eth == ETH_PCNET) {
        pcnet_get_mac(mac_out);
    } else {
        e1000_get_mac(mac_out);
    }
}

const char* netdev_eth_name(void) {
    return g_eth == ETH_E1000 ? "e1000" : g_eth == ETH_PCNET ? "pcnet" : "none";
}

static bool eth_send(const uint8_t* frame, uint32_t len) {
    if (g_eth == ETH_PCNET) {
        return pcnet_send(frame, (uint16_t) len);
    }
    return g_eth == ETH_E1000 && e1000_send((uint8_t*) frame, (uint16_t) len);
}

static uint16_t eth_receive(uint8_t* buf, uint16_t max_len, bool wait) {
    if (g_eth == ETH_PCNET) {
        return wait ? pcnet_receive(buf, max_len) : pcnet_try_receive(buf, max_len);
    }
    if (g_eth == ETH_E1000) {
        return wait ? e1000_receive(buf, max_len) : e1000_try_receive(buf, max_len);
    }
    return 0;
}

netdev_stats g_netdev_stats;

static void count_tx(uint32_t len) {
    g_netdev_stats.tx_bytes += len;
    g_netdev_stats.tx_frames++;
}

static uint16_t count_rx(uint16_t len) {
    if (len > 0) {
        g_netdev_stats.rx_bytes += len;
        g_netdev_stats.rx_frames++;
    }
    return len;
}

bool netdev_send(const uint8_t* eth_frame, uint32_t len) {
    if (g_wifi_state == WIFI_STATE_CONNECTED) {
        if (wifi_manager_send_eth(eth_frame, len)) {
            count_tx(len);
            return true;
        }
        // Real WiFi send failure doesn't fall back to e1000 - the two
        // are different physical links with different peers; a
        // silent fallback here would deliver the frame nowhere useful.
        return false;
    }
    if (!eth_send(eth_frame, len)) {
        return false;
    }
    count_tx(len);
    return true;
}

uint16_t netdev_receive(uint8_t* buf, uint16_t max_len) {
    if (g_wifi_state == WIFI_STATE_CONNECTED) {
        return count_rx((uint16_t) wifi_manager_receive_eth(buf, max_len));
    }
    return count_rx(eth_receive(buf, max_len, true));
}

uint16_t netdev_try_receive(uint8_t* buf, uint16_t max_len) {
    if (g_wifi_state == WIFI_STATE_CONNECTED) {
        return count_rx((uint16_t) wifi_manager_receive_eth(buf, max_len));
    }
    return count_rx(eth_receive(buf, max_len, false));
}

void netdev_get_mac(uint8_t* mac_out) {
    if (g_wifi_state == WIFI_STATE_CONNECTED) {
        int i = 0;
        while (i < 6) {
            mac_out[i] = g_rtw89_our_mac[i];
            i = i + 1;
        }
        return;
    }
    netdev_eth_get_mac(mac_out);
}
