#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// TCP (RFC 793/9293) over net_core's receive dispatch: every connection
// has its own control block, a 128KB receive ring that also holds
// out-of-order segments until the hole fills, and a 16KB send ring with
// a sliding window, retransmission timer (RFC 6298), fast retransmit on
// three duplicate ACKs and Reno-style congestion control with NewReno
// partial-ACK recovery. Segments are checksum-verified on input; MSS,
// window scaling (RFC 7323) and SACK (RFC 2018: blocks for what we hold
// out of order, and recovery that resends only the peer's holes) are
// negotiated in the SYNs and used when both sides offer them.
//
// The calls below never block. A caller that wants to wait loops on
// net_poll() + tcp_events() (tcp_wait() does exactly that).

#define TCP_MAX_CONNECTIONS 48
#define TCP_MAX_LISTENERS 8
#define TCP_RX_BUFFER 131072  // > 64KB: window scaling (RFC 7323) lets it all be advertised
#define TCP_TX_BUFFER 16384

// tcp_events() bits - the same values poll() reports to ring3.
#define TCP_EV_READ 1    // bytes to read, the peer's FIN (EOF), or an error
#define TCP_EV_WRITE 2   // established with send-buffer room, or an error
#define TCP_EV_ERROR 4   // reset, refused or timed out (tcp_error says which)
#define TCP_EV_HUP 8     // the peer closed its side

// tcp_recv/tcp_send result when nothing can be done yet.
#define TCP_WOULD_BLOCK (-2)

#define TCP_ERR_NONE 0
#define TCP_ERR_REFUSED 1
#define TCP_ERR_RESET 2
#define TCP_ERR_TIMEOUT 3
#define TCP_ERR_NO_ROUTE 4

// Starts a connection (sends the SYN); the connection index, or -1 (no
// free slot, no route to the next hop).
int tcp_connect(const uint8_t* ip, uint16_t port);
// Same over IPv6 (16-byte address): link-local, our /64 or through the
// router; gets a global address by SLAAC first if there is none yet.
int tcp_connect6(const uint8_t* ip6, uint16_t port);
// Bytes copied into the send ring (0 = full), or -1 if the connection
// can't send anymore.
int tcp_send(int conn, const uint8_t* data, uint32_t len);
// > 0 bytes, 0 at EOF, TCP_WOULD_BLOCK, or -1 after an error.
int tcp_recv(int conn, uint8_t* buf, uint32_t len);
uint32_t tcp_events(int conn);
int tcp_error(int conn);
bool tcp_established(int conn);
uint16_t tcp_local_port(int conn);
// IPv4 peer address (zeros for an IPv6 connection) and port.
void tcp_remote(int conn, uint8_t* ip_out, uint16_t* port_out);
void tcp_remote6(int conn, uint8_t* ip_out);
uint8_t tcp_family(int conn);  // 4 or 6
// Orderly close: unsent data and our FIN still go out; the connection
// slot is freed by tcp.c once the exchange ends. The index is invalid
// for the caller afterwards. Unread received data turns it into a reset.
void tcp_close(int conn);
// Reset and free now - no waiting (process teardown).
void tcp_abort(int conn);

// A listener index, or -1. Up to 8 connections wait to be accepted.
int tcp_listen(uint16_t port);
void tcp_unlisten(int listener);
// An established connection from the listener's queue, or -1 if none.
int tcp_accept_ready(int listener);
bool tcp_listener_ready(int listener);

// Waits (net_poll + yield) until conn has any of `events`, or timeout.
// Returns the events present (0 on timeout).
uint32_t tcp_wait(int conn, uint32_t events, uint64_t timeout_ticks);

// net_core.c's hooks.
void tcp_input(const uint8_t* frame, uint16_t len);
void tcp_input6(const uint8_t* frame, uint16_t len);
// net_core.c: an ICMP(v6) Destination Unreachable quoting our segment.
void tcp_icmp_unreachable(uint8_t family, const uint8_t* inner, uint32_t inner_len, bool hard);
// net_core.c: ICMP fragmentation needed / ICMPv6 packet too big (path MTU).
void tcp_icmp_too_big(uint8_t family, const uint8_t* inner, uint32_t inner_len, uint32_t mtu);
// Keepalive probes after idle_ticks of silence (0 = off, the default);
// five unanswered ones, 10 s apart, end the connection with TCP_ERR_TIMEOUT.
void tcp_set_keepalive(int conn, uint64_t idle_ticks);
void tcp_after_poll(void);
// net_task_entry(): whether any connection or listener exists.
bool tcp_needs_service(void);

typedef struct {
    uint64_t segments_in;
    uint64_t segments_out;
    uint64_t bad_checksum;
    uint64_t out_of_order;     // segments stored ahead of a hole
    uint64_t retransmits;      // RTO expiries
    uint64_t fast_retransmits; // three duplicate ACKs
    uint64_t resets_sent;
    uint64_t debug_dropped;
    uint64_t icmp_aborts;      // connections ended by ICMP unreachable
    uint64_t sack_retransmits; // holes resent from the SACK scoreboard
    uint64_t pmtu_updates;     // connections that shrank their MSS for a path MTU
    uint64_t keepalive_probes;
    uint64_t keepalive_timeouts;
    uint64_t time_wait_reused; // TIME_WAIT slots taken for a new connection
    uint64_t orphans_reset;    // closed connections the peer never let finish in 60 s
    uint64_t half_open_dropped; // unanswered SYN_RCVD pushed out of a full listener queue
} tcp_stats_t;

extern tcp_stats_t g_tcp_stats;
// Test knob: when nonzero, every Nth incoming data segment is dropped as
// if lost on the wire - exercises out-of-order buffering, duplicate ACKs
// and the peer's retransmission for real. Shell `tcpdrop N`.
extern uint32_t g_tcp_debug_drop_every;

typedef struct {
    uint8_t state;            // TCP_STATE_*
    uint8_t family;           // 4 or 6 (remote_ip only for 4)
    uint16_t local_port;
    uint8_t remote_ip[4];
    uint16_t remote_port;
    uint32_t rx_queued;
    uint32_t tx_queued;
    uint32_t snd_wnd;         // the peer's window, scaled, in bytes
    uint16_t mss;             // segment size in use
    uint8_t snd_wscale;
    uint8_t rcv_wscale;
    bool sack_ok;
} tcp_info;

#define TCP_STATE_FREE 0
#define TCP_STATE_SYN_SENT 1
#define TCP_STATE_SYN_RCVD 2
#define TCP_STATE_ESTABLISHED 3
#define TCP_STATE_FIN_WAIT_1 4
#define TCP_STATE_FIN_WAIT_2 5
#define TCP_STATE_CLOSE_WAIT 6
#define TCP_STATE_CLOSING 7
#define TCP_STATE_LAST_ACK 8
#define TCP_STATE_TIME_WAIT 9
#define TCP_STATE_CLOSED 10       // dead, waiting for its owner to close it

bool tcp_connection_info(int conn, tcp_info* out);
const char* tcp_state_name(uint8_t state);

// ---- Blocking helpers for kernel callers (tcp_compat.c) ----
//
// The older request/response shapes kernel code is written against,
// now thin waits over the calls above.

// Single-shot client fetch: connect, send request, read until the peer
// closes (or 3000 ticks, or the buffer fills), close. True if at least
// one byte arrived.
bool tcp_fetch(uint8_t* target_ip, uint16_t target_port, const char* request, uint16_t request_len,
               uint8_t* response_out, uint32_t max_response_len, uint32_t* response_len_out);

typedef struct {
    int conn;
    uint16_t local_port;
    bool peer_finished;
} tcp_conn_t;

bool tcp_stream_open(uint8_t* ip, uint16_t port, tcp_conn_t* conn);
// Queues all of data (waiting for send-buffer room as needed).
bool tcp_stream_send(tcp_conn_t* conn, const uint8_t* data, uint16_t len);
// Next bytes within timeout: true with *len_out > 0; false on timeout or
// at EOF (peer_finished set).
bool tcp_stream_receive(tcp_conn_t* conn, uint8_t* buf, uint16_t max_len, uint64_t timeout_ticks, uint16_t* len_out);
void tcp_stream_close(tcp_conn_t* conn);

// Server side: the connection index of an accepted connection, or -1.
int tcp_accept(int listener, uint64_t timeout_ticks, uint8_t* remote_ip_out, uint16_t* remote_port_out);
uint32_t tcp_server_send(int conn, const uint8_t* data, uint16_t len);
// Bytes received (0 on timeout or EOF).
uint32_t tcp_server_receive(int conn, uint8_t* buf, uint32_t max_len, uint64_t timeout_ticks);
void tcp_server_close(int conn);

#pragma GCC visibility pop
