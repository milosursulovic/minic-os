#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// The generic Socket object over kernel/net/tcp/tcp.c and UDP - one
// object type for every kind of socket, same shape as proc/ipc/file/file.c
// wrapping MiniFS. Backs syscalls 59-63 (listen/accept/send/receive/
// close), 119-124 (create/bind/listen/connect/sendto/recvfrom), 177
// (poll) and 178 (set non-blocking).
//
// A socket blocks by default (bounded by the caller's timeout); in
// non-blocking mode every call returns at once with SOCKET_WOULD_BLOCK
// when it would have to wait, and poll() says when to try again.
#define SOCKET_SLOTS 64
#define SOCKET_PER_PROCESS 16

#define SOCKET_TYPE_STREAM 1  // TCP
#define SOCKET_TYPE_DGRAM 2   // UDP

// Lifecycle of one slot. A STREAM socket goes NEW -> (bind) BOUND ->
// (listen) LISTENING, or NEW/BOUND -> (connect) CONNECTING -> CONNECTED;
// an accepted connection starts out CONNECTED. A DGRAM socket is usable
// from NEW on (it gets a random port on first use); connect() only
// records a default peer.
#define SOCKET_STATE_NEW 0
#define SOCKET_STATE_BOUND 1
#define SOCKET_STATE_LISTENING 2
#define SOCKET_STATE_CONNECTING 3
#define SOCKET_STATE_CONNECTED 4

// Results besides a byte count, 0 (a TCP peer's orderly shutdown) and -1
// (bad socket/state, or the connection failed).
#define SOCKET_TIMEOUT (-2)       // a blocking call's wait ran out
#define SOCKET_WOULD_BLOCK (-3)   // non-blocking: try again after poll()

// socket_events() / poll() bits.
#define SOCKET_POLL_IN 1     // data, EOF, an incoming connection, or an error
#define SOCKET_POLL_OUT 2    // can send (a connect finished, maybe with an error)
#define SOCKET_POLL_ERR 4
#define SOCKET_POLL_HUP 8
#define SOCKET_POLL_NVAL 16  // not a socket (poll()), or closed while waiting

typedef struct {
    bool used;
    uint8_t type;
    uint8_t state;
    bool nonblocking;
    int owner;       // process index (-1: the kernel's own, no quota)
    int conn;        // CONNECTING/CONNECTED: tcp.c connection
    int listener;    // LISTENING: tcp.c listener
    uint16_t local_port;  // bound/listening port (STREAM), local port (DGRAM, 0 = not yet)
    bool has_peer;   // DGRAM: connect() set a default peer
    uint8_t peer_family;  // DGRAM peer: 4 or 6
    uint8_t peer_ip[4];
    uint8_t peer_ip6[16];
    uint16_t peer_port;
    uint32_t generation;  // bumped on every allocation: a waiter can tell its slot was closed and reused
} socket_entry;

extern socket_entry g_sockets[SOCKET_SLOTS];

// owner: the creating process (counted against SOCKET_PER_PROCESS), or -1.
int socket_create(uint8_t type, int owner);
// Original one-call listener (syscall 59): create + bind + listen.
int socket_create_listener(uint16_t port, int owner);
// port 0 on a DGRAM socket picks a random free port.
bool socket_bind(int socket_slot, uint16_t port);
bool socket_listen(int socket_slot);
void socket_set_nonblocking(int socket_slot, bool on);
// Keepalive on a connected (or connecting) STREAM socket; 0 = off.
bool socket_set_keepalive(int socket_slot, uint32_t seconds);
// STREAM: 0 once connected, SOCKET_WOULD_BLOCK while a non-blocking
// connect is under way (poll for SOCKET_POLL_OUT), -1 on failure.
// DGRAM: records the default peer (0).
int socket_connect(int socket_slot, uint8_t* ip, uint16_t port);
// The same over IPv6: ip6 is 16 bytes (STREAM connects, DGRAM records
// the default peer).
int socket_connect6(int socket_slot, const uint8_t* ip6, uint16_t port);
// A NEW socket slot for an accepted connection, -1, or
// SOCKET_WOULD_BLOCK (non-blocking, none waiting).
int socket_accept(int socket_slot, uint64_t timeout_ticks, uint8_t* remote_ip_out, uint16_t* remote_port_out);
// Bytes sent/queued, SOCKET_WOULD_BLOCK, or -1. DGRAM needs a peer.
int socket_send(int socket_slot, const uint8_t* data, uint32_t len);
// DGRAM only - to an explicit IPv6 destination.
int socket_sendto6(int socket_slot, const uint8_t* data, uint32_t len, const uint8_t* ip6, uint16_t port);
// DGRAM only - to an explicit destination.
int socket_sendto(int socket_slot, const uint8_t* data, uint32_t len, uint8_t* ip, uint16_t port);
// Bytes received (> 0), 0 at EOF, SOCKET_TIMEOUT, SOCKET_WOULD_BLOCK or
// -1. src_ip_out/src_port_out (may be NULL) report the sender for DGRAM.
int socket_receive(int socket_slot, uint8_t* buf, uint32_t max_len, uint64_t timeout_ticks,
                   uint8_t* src_ip_out, uint16_t* src_port_out);
// The same, any family: *family_out 4 or 6, src_ip_out 16 bytes (4 used
// for IPv4). DGRAM only fills them.
int socket_receive_from(int socket_slot, uint8_t* buf, uint32_t max_len, uint64_t timeout_ticks, uint8_t* family_out,
                        uint8_t* src_ip_out, uint16_t* src_port_out);
uint32_t socket_events(int socket_slot);
// Orderly close: a TCP connection finishes its exchange in the background.
void socket_close(int socket_slot);
// Teardown with a reset instead of the FIN exchange.
void socket_abort(int socket_slot);

// Whether a datagram socket holds `port` (the kernel resolver avoids it:
// replies to a socket's port are delivered to the socket).
bool socket_udp_port_bound(uint16_t port);
// net_core.c: a UDP datagram for `port`. True if a socket took it.
bool socket_udp_deliver(uint16_t port, const uint8_t* src_ip, uint16_t src_port, const uint8_t* data, uint16_t len);
bool socket_udp_deliver6(uint16_t port, const uint8_t* src_ip6, uint16_t src_port, const uint8_t* data,
                         uint16_t len);

#pragma GCC visibility pop
