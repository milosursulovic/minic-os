#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Neighbor Discovery Protocol (RFC 4861) - IPv6's ARP-equivalent (Neighbor
// Solicitation/Advertisement) plus Router Solicitation/Advertisement for
// SLAAC (RFC 4862). Same "client only, no responder" scope
// kernel/net/arp/arp.c already established for ARP - this kernel has no
// IPv6 "server"/router role anywhere else either.

#pragma GCC visibility push(hidden)

// Resolves target_ip6's MAC via a real Neighbor Solicitation/Advertisement
// exchange (cached afterward, same fixed-size-cache shape as
// kernel/net/arp/arp.c's arp_resolve()). Brings the NIC up itself if
// needed (kernel/net/arp/arp.c's own arp_init(), reused as-is).
bool ndp_resolve(uint8_t* target_ip6, uint8_t* mac_out);

// Best-effort, one-shot SLAAC (RFC 4862): sends a Router Solicitation,
// waits (tick-bounded) for a real Router Advertisement, and if one
// arrives, derives kernel/net/ipv6/ipv6.h's g_my_ipv6_global from the
// RA's advertised prefix + our own EUI-64 interface ID. Not fatal if no
// RA ever arrives - kernel/net/ip/ip.c's ensure_ip_configured() DHCP
// fallback precedent - link-local addressing keeps working regardless.
// Returns true only if a real global address was obtained.
bool ndp_do_slaac(void);
// net_core.c: answers a Neighbor Solicitation for one of our addresses.
// True if the frame was one (and is consumed).
bool ndp_answer_solicitation(const uint8_t* frame, uint16_t len);
void ndp_cache_flush(void);
// Where an IPv6 packet to dst goes: our source address for it (link-local
// for a link-local peer, else the SLAAC one - running SLAAC first if
// needed) and the next hop's MAC (the peer on our /64, else the router).
bool ipv6_route(const uint8_t* dst, uint8_t* src_out, uint8_t* mac_out);

#pragma GCC visibility pop
