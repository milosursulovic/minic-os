// Real network-device dispatch layer - see netdev.h.

#include "netdev.h"
#include "../rtw89/wifi_manager.h"
#include "../rtw89/rtw89.h"
#include "../e1000/e1000.h"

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
    if (!e1000_send((uint8_t*) eth_frame, (uint16_t) len)) {
        return false;
    }
    count_tx(len);
    return true;
}

uint16_t netdev_receive(uint8_t* buf, uint16_t max_len) {
    if (g_wifi_state == WIFI_STATE_CONNECTED) {
        return count_rx((uint16_t) wifi_manager_receive_eth(buf, max_len));
    }
    return count_rx(e1000_receive(buf, max_len));
}

uint16_t netdev_try_receive(uint8_t* buf, uint16_t max_len) {
    if (g_wifi_state == WIFI_STATE_CONNECTED) {
        return count_rx((uint16_t) wifi_manager_receive_eth(buf, max_len));
    }
    return count_rx(e1000_try_receive(buf, max_len));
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
    e1000_get_mac(mac_out);
}
