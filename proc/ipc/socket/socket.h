#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// A real generic Socket object over kernel/net/tcp/tcp.c and
// kernel/net/udp/udp.c - one object type for every kind of socket, same
// shape as proc/ipc/file/file.c wrapping MiniFS. Backs syscalls 59-63
// (the original listen/accept/send/receive/close) and 119-124 (Faza I
// points 10/13: create/bind/listen/connect/sendto/recvfrom - what a
// POSIX socket()/connect()/send()/recv() layer needs underneath).
#define SOCKET_SLOTS 8

#define SOCKET_TYPE_STREAM 1  // TCP
#define SOCKET_TYPE_DGRAM 2   // UDP

// Lifecycle of one slot. A STREAM socket goes NEW -> (bind) BOUND ->
// (listen) LISTENING, or NEW/BOUND -> (connect) CONNECTED; an accepted
// connection starts out ACCEPTED. A DGRAM socket is usable from NEW on
// (it gets an ephemeral port on first use); connect() only records a
// default peer.
#define SOCKET_STATE_NEW 0
#define SOCKET_STATE_BOUND 1
#define SOCKET_STATE_LISTENING 2
#define SOCKET_STATE_CONNECTED 3  // TCP client stream
#define SOCKET_STATE_ACCEPTED 4   // TCP server-side connection

// socket_receive()'s distinct "nothing yet" result, separate from 0 (a
// TCP peer's orderly shutdown) and -1 (bad socket/state).
#define SOCKET_TIMEOUT (-2)

typedef struct {
    bool used;
    uint8_t type;
    uint8_t state;
    int tcp_slot;    // LISTENING: g_tcp_listeners[]; ACCEPTED: g_tcp_connections[]
    uint16_t local_port;  // bound/listening port (STREAM), local port (DGRAM, 0 = not yet)
    bool has_peer;   // DGRAM: connect() set a default peer
    uint8_t peer_ip[4];
    uint16_t peer_port;
} socket_entry;

extern socket_entry g_sockets[SOCKET_SLOTS];

int socket_create(uint8_t type);
// Original one-call listener (syscall 59): create + bind + listen.
int socket_create_listener(uint16_t port);
// port 0 on a DGRAM socket picks an ephemeral port.
bool socket_bind(int socket_slot, uint16_t port);
bool socket_listen(int socket_slot);
// STREAM: real TCP handshake. DGRAM: records the default peer.
bool socket_connect(int socket_slot, uint8_t* ip, uint16_t port);
// Blocks up to timeout_ticks for a real client; returns a NEW socket
// slot for the accepted (established) connection, or -1.
int socket_accept(int socket_slot, uint64_t timeout_ticks, uint8_t* remote_ip_out, uint16_t* remote_port_out);
// Byte count sent, or -1. DGRAM needs a connect()ed peer.
int socket_send(int socket_slot, const uint8_t* data, uint32_t len);
// DGRAM only - to an explicit destination.
int socket_sendto(int socket_slot, const uint8_t* data, uint32_t len, uint8_t* ip, uint16_t port);
// Bytes received (> 0), 0 on a TCP peer's FIN, SOCKET_TIMEOUT, or -1.
// src_ip_out/src_port_out (may be NULL) report the sender for DGRAM.
int socket_receive(int socket_slot, uint8_t* buf, uint32_t max_len, uint64_t timeout_ticks,
                   uint8_t* src_ip_out, uint16_t* src_port_out);
// Orderly close (TCP FIN exchange) - needs interrupts on.
void socket_close(int socket_slot);
// Teardown with no wire traffic - process exit (interrupts off).
void socket_abort(int socket_slot);

#pragma GCC visibility pop
