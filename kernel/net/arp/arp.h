#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

bool ip_equals(uint8_t* a, uint8_t* b);
bool arp_resolve(uint8_t* target_ip, uint8_t* mac_out);
// Lazily brings the NIC up exactly once (e1000_init() + e1000_init_rings()).
// arp_resolve() already calls this internally for the client path; a real
// server (kernel/net/tcp/tcp.c's tcp_listen()) needs the same readiness
// before it can ever see an incoming packet, but has no IP to ARP-resolve
// first - so it calls this directly instead.
bool arp_init(void);
// net_core.c: every received ARP frame. True if it was a request for us
// (answered) and nobody else needs it.
bool arp_handle_frame(const uint8_t* frame, uint16_t len);
void arp_cache_flush(void);

#pragma GCC visibility pop
