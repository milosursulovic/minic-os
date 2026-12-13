#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Real network-device dispatch layer (real-hardware driver arc item
// 5/5, Phase 7) - same shape as this arc's own kernel/fs/blockdev/
// blockdev.c and kernel/drivers/usb/usbhc.c precedent: every existing
// IP-stack caller (arp.c/icmp.c/icmp6.c/ndp.c/tcp.c/udp.c/dhcp.c, 13
// real call sites, confirmed via repo grep) currently calls e1000_send/
// e1000_receive directly - this file becomes the one seam between
// them and either real NIC, so none of those 7 files need any
// awareness of WiFi at all beyond the mechanical rename below.
//
// Real, zero-regression fallback (never a silent replace - the
// standing rule this whole arc has followed since item 2's own
// revert): if WiFi isn't connected, every call falls through to the
// existing, unchanged e1000_send/e1000_receive - identical behavior
// to before this file existed, for every QEMU test config and every
// real-hardware boot where WiFi never associates.

#pragma GCC visibility push(hidden)

bool netdev_send(const uint8_t* eth_frame, uint32_t len);
uint16_t netdev_receive(uint8_t* buf, uint16_t max_len);
// Same, without waiting: 0 if no frame is ready right now (net_poll()).
uint16_t netdev_try_receive(uint8_t* buf, uint16_t max_len);

// Real, necessary consequence of dispatching between two physically
// different links (not in the original e1000_send/receive-only call
// sites, found while rewiring them): every caller here also builds
// its own outgoing frame's source-MAC field via what used to be a
// direct e1000_get_mac() call - while WiFi is connected, that MUST be
// this session's real rtw89 MAC (g_rtw89_our_mac), not e1000's,  or
// outgoing frames would claim the wrong source address. Same
// fallback rule as netdev_send/receive: e1000's real MAC otherwise.
void netdev_get_mac(uint8_t* mac_out);

// The wired NIC: the first e1000 (kernel/net/e1000) or else the first
// PCnet (kernel/net/pcnet) a PCI scan finds, brought up by the first call
// (later ones just return true). netdev_send/receive use it whenever WiFi
// isn't connected.
bool netdev_eth_init(void);
bool netdev_eth_present(void);
bool netdev_eth_link_up(void);
void netdev_eth_get_mac(uint8_t* mac_out);
const char* netdev_eth_name(void);  // "e1000", "pcnet" or "none"

// Frames and bytes through netdev_send/netdev_receive since boot, either
// link (syscall 148, System Monitor's network graph).
typedef struct {
    uint64_t rx_bytes;
    uint64_t tx_bytes;
    uint64_t rx_frames;
    uint64_t tx_frames;
} netdev_stats;

extern netdev_stats g_netdev_stats;

#pragma GCC visibility pop
