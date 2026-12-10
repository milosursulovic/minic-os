#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// The one receive path. Before it, every protocol read the NIC itself and
// threw away every frame that wasn't the reply it was waiting for - so two
// TCP connections, or a TCP connection and a DNS lookup, ate each other's
// packets. Now:
//
//   net_poll() drains whatever the NIC has ready and dispatches it: TCP
//   segments to tcp_input() (every connection's state lives in tcp.c),
//   UDP datagrams for a port a socket has bound to that socket's queue,
//   everything else (ARP, ICMP, DHCP, the kernel resolver, IPv6) into a
//   small backlog. Then it flushes delayed ACKs and runs TCP's timers.
//
//   net_receive_unclaimed() is what those remaining protocol pollers call
//   instead of netdev_receive(): the oldest backlog frame, polling first.
//
// Nothing runs from interrupts: whoever waits on the network (a blocking
// socket call, poll(), a kernel fetch) calls net_poll() in its wait loop.

#define NET_FRAME_MAX 1518

void net_poll(void);

// Next frame nobody claimed, oldest first; waits briefly like the old
// netdev_receive() did. 0 if none arrived.
uint16_t net_receive_unclaimed(uint8_t* buf, uint16_t max_len);

#pragma GCC visibility pop
