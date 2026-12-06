// Real network-device dispatch layer - see netdev.h.

#include "netdev.h"
#include "../rtw89/wifi_manager.h"
#include "../rtw89/rtw89.h"
#include "../e1000/e1000.h"

bool netdev_send(const uint8_t* eth_frame, uint32_t len) {
    if (g_wifi_state == WIFI_STATE_CONNECTED) {
        if (wifi_manager_send_eth(eth_frame, len)) {
            return true;
        }
        // Real WiFi send failure doesn't fall back to e1000 - the two
        // are different physical links with different peers; a
        // silent fallback here would deliver the frame nowhere useful.
        return false;
    }
    return e1000_send((uint8_t*) eth_frame, (uint16_t) len);
}

uint16_t netdev_receive(uint8_t* buf, uint16_t max_len) {
    if (g_wifi_state == WIFI_STATE_CONNECTED) {
        return (uint16_t) wifi_manager_receive_eth(buf, max_len);
    }
    return e1000_receive(buf, max_len);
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
