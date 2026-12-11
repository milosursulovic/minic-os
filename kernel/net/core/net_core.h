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
//   segments (IPv4 and IPv6) to tcp.c, Neighbor Solicitations for our
//   IPv6 addresses to ndp.c's responder,
//   UDP datagrams for a port a socket has bound to that socket's queue,
//   everything else (ARP, ICMP, DHCP, the kernel resolver, IPv6) into a
//   small backlog. Then it flushes delayed ACKs and runs TCP's timers.
//
//   net_receive_matching() is what those remaining protocol pollers call
//   instead of netdev_receive(): the oldest backlog frame their match
//   function accepts - everything else stays for the other pollers (two
//   pollers waiting at once never eat each other's replies). ARP
//   requests for our address are answered right in the dispatch.
//
// Nothing runs from interrupts: whoever waits on the network (a blocking
// socket call, poll(), a kernel fetch) calls net_poll() in its wait loop,
// and net_task_entry() (a kernel task) polls every tick while any TCP
// connection or listener exists - so a connection nobody waits on still
// gets its ACKs, retransmissions and FIN exchange.
//
// Syscalls run with interrupts off, but kernel tasks are preempted by the
// timer: net_lock()/net_unlock() (interrupts off) guard every section
// that touches shared network state, and nothing that waits runs inside.

#define NET_FRAME_MAX 1518

typedef struct {
    uint64_t fragments;              // IPv4 and IPv6 fragments received
    uint64_t reassembled;            // datagrams put back together
    uint64_t fragments_overlapping;  // datagrams dropped for overlapping fragments
    uint64_t fragments_timed_out;    // datagrams never completed
    uint64_t fragments_evicted;      // unfinished datagrams pushed out by a new one (all slots busy)
} net_stats_t;

extern net_stats_t g_net_stats;

void net_poll(void);
void net_task_entry(void);

uint64_t net_lock(void);
void net_unlock(uint64_t saved_flags);

// True if the frame is the one the caller waits for (ctx: its criteria).
typedef bool (*net_frame_match)(const uint8_t* frame, uint16_t len, const void* ctx);

// The oldest unclaimed frame `match` accepts; waits briefly like the old
// netdev_receive() did. 0 if none arrived.
uint16_t net_receive_matching(uint8_t* buf, uint16_t max_len, net_frame_match match, const void* ctx);

// The link or our addresses changed (new DHCP lease, WiFi up/down):
// forget every learned neighbor MAC.
void net_link_changed(void);

#pragma GCC visibility pop
