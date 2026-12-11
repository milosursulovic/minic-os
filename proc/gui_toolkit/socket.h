#pragma once
#include "core.h"

// Real generic Socket object (proc/ipc/socket/socket.h) - wraps
// kernel/net/tcp/tcp.c's real listen/accept, not just a client fetch.
// Syscalls 59-63. Split out of the former single gui_toolkit.h.

static __attribute__((unused)) int gt_socket_listen(uint16_t port) {
    uint64_t result = gt_syscall(59, (uint64_t) port, 0, 0);
    if (result == (uint64_t) -1) {
        return -1;
    }
    return (int) result;
}

// Fixed internal accept timeout (kernel/syscall/handlers/socket.c,
// matches gt_pipe/gt_file's own shapes - 3 syscall args only).
static __attribute__((unused)) int gt_socket_accept(int handle) {
    uint64_t result = gt_syscall(60, (uint64_t) handle, 0, 0);
    if (result == (uint64_t) -1) {
        return -1;
    }
    return (int) result;
}

static __attribute__((unused)) int gt_socket_send(int handle, const uint8_t* data, uint16_t len) {
    return (int) gt_syscall(61, (uint64_t) handle, (uint64_t) data, (uint64_t) len);
}

static __attribute__((unused)) int gt_socket_receive(int handle, uint8_t* buf, uint32_t max_len) {
    return (int) gt_syscall(62, (uint64_t) handle, (uint64_t) buf, (uint64_t) max_len);
}

static __attribute__((unused)) bool gt_socket_close(int handle) {
    return gt_syscall(63, (uint64_t) handle, 0, 0) != (uint64_t) -1;
}

// --- Faza I points 10/13: full socket lifecycle (syscalls 119-124) ---

#define GT_SOCKET_STREAM 1  // TCP
#define GT_SOCKET_DGRAM 2   // UDP
// gt_socket_receive()/gt_socket_recvfrom() result when nothing arrived
// within the kernel's fixed wait (0 means a TCP peer closed instead).
#define GT_SOCKET_TIMEOUT (-2)

// IPv4 address as one number, first octet in the top byte - the packing
// every network syscall here takes.
#define GT_IP(a, b, c, d) (((uint32_t) (a) << 24) | ((uint32_t) (b) << 16) | ((uint32_t) (c) << 8) | (uint32_t) (d))

// Mirrors kernel/syscall/handlers/socket.c's socket_msg.
typedef struct __attribute__((packed)) {
    uint64_t buf;
    uint32_t len;
    uint32_t ip;
    uint16_t port;
} gt_socket_msg;

static __attribute__((unused)) int gt_socket_create(int type) {
    return (int) (int64_t) gt_syscall(119, (uint64_t) type, 0, 0);
}

static __attribute__((unused)) bool gt_socket_bind(int handle, uint16_t port) {
    return gt_syscall(120, (uint64_t) handle, (uint64_t) port, 0) == 0;
}

static __attribute__((unused)) bool gt_socket_listen_on(int handle) {
    return gt_syscall(121, (uint64_t) handle, 0, 0) == 0;
}

static __attribute__((unused)) bool gt_socket_connect(int handle, uint32_t ip, uint16_t port) {
    return gt_syscall(122, (uint64_t) handle, ((uint64_t) ip << 16) | (uint64_t) port, 0) == 0;
}

// --- Non-blocking sockets and poll (syscalls 177/178) ---
//
// In non-blocking mode connect/accept/send/receive return
// GT_SOCKET_WOULD_BLOCK instead of waiting; gt_socket_poll() waits for
// any of several sockets at once.

#define GT_SOCKET_WOULD_BLOCK (-3)

#define GT_POLL_IN 1     // data, EOF, an incoming connection, or an error
#define GT_POLL_OUT 2    // can send - a non-blocking connect finished (check ERR)
#define GT_POLL_ERR 4    // reset, refused, timed out
#define GT_POLL_HUP 8    // the peer closed
#define GT_POLL_NVAL 16  // not a socket handle

// Mirrors kernel/syscall/handlers/socket.c's poll_entry.
typedef struct __attribute__((packed)) {
    int32_t handle;
    uint16_t events;
    uint16_t revents;
} gt_poll_entry;

static __attribute__((unused)) bool gt_socket_set_nonblocking(int handle, bool on) {
    return gt_syscall(178, (uint64_t) handle, on ? 1 : 0, 0) == 0;
}

// TCP keepalive (syscall 182): after `seconds` without hearing from the
// peer, probe it; 5 unanswered probes 10 s apart end the connection
// (receive/poll then report an error). 0 = off. Needs a connected or
// connecting STREAM socket.
static __attribute__((unused)) bool gt_socket_set_keepalive(int handle, uint32_t seconds) {
    return gt_syscall(182, (uint64_t) handle, seconds, 0) == 0;
}

// 0 = connected, GT_SOCKET_WOULD_BLOCK = under way (poll for GT_POLL_OUT),
// -1 = failed.
static __attribute__((unused)) int gt_socket_connect_start(int handle, uint32_t ip, uint16_t port) {
    return (int) (int64_t) gt_syscall(122, (uint64_t) handle, ((uint64_t) ip << 16) | (uint64_t) port, 0);
}

// TCP over IPv6 (syscall 179): addr is 16 bytes, network order. Same
// results as gt_socket_connect_start (blocking sockets wait, then 0/-1).
static __attribute__((unused)) int gt_socket_connect6(int handle, const uint8_t* addr, uint16_t port) {
    uint8_t target[18];
    for (int i = 0; i < 16; i++) {
        target[i] = addr[i];
    }
    target[16] = (uint8_t) port;
    target[17] = (uint8_t) (port >> 8);
    return (int) (int64_t) gt_syscall(179, (uint64_t) handle, (uint64_t) target, 0);
}

// UDP over IPv6 (syscalls 180/181). Mirrors kernel/syscall/handlers/
// socket.c's socket_msg6.
typedef struct __attribute__((packed)) {
    uint64_t buf;
    uint32_t len;
    uint8_t addr[16];
    uint16_t port;
    uint8_t family;  // recvfrom6: 4 or 6
} gt_socket_msg6;

static __attribute__((unused)) int gt_socket_sendto6(int handle, const uint8_t* data, uint32_t len,
                                                     const uint8_t* addr, uint16_t port) {
    gt_socket_msg6 msg;
    msg.buf = (uint64_t) data;
    msg.len = len;
    for (int i = 0; i < 16; i++) {
        msg.addr[i] = addr[i];
    }
    msg.port = port;
    msg.family = 6;
    return (int) (int64_t) gt_syscall(180, (uint64_t) handle, (uint64_t) &msg, 0);
}

// Any sender: *family 4 or 6, addr 16 bytes (an IPv4 sender in addr[0..3]).
static __attribute__((unused)) int gt_socket_recvfrom6(int handle, uint8_t* buf, uint32_t max, uint8_t* family,
                                                       uint8_t* addr, uint16_t* port) {
    gt_socket_msg6 msg;
    msg.buf = (uint64_t) buf;
    msg.len = max;
    int n = (int) (int64_t) gt_syscall(181, (uint64_t) handle, (uint64_t) &msg, 0);
    *family = msg.family;
    for (int i = 0; i < 16; i++) {
        addr[i] = msg.addr[i];
    }
    *port = msg.port;
    return n;
}

// Entries ready (revents set), 0 on timeout, -1 on bad arguments. At most
// 64 entries; timeout in ticks (0 = just check).
static __attribute__((unused)) int gt_socket_poll(gt_poll_entry* entries, uint32_t count, uint64_t timeout_ticks) {
    return (int) (int64_t) gt_syscall(177, (uint64_t) entries, count, timeout_ticks);
}

static __attribute__((unused)) int gt_socket_sendto(int handle, const uint8_t* data, uint32_t len, uint32_t ip, uint16_t port) {
    gt_socket_msg msg;
    msg.buf = (uint64_t) data;
    msg.len = len;
    msg.ip = ip;
    msg.port = port;
    return (int) (int64_t) gt_syscall(123, (uint64_t) handle, (uint64_t) &msg, 0);
}

static __attribute__((unused)) int gt_socket_recvfrom(int handle, uint8_t* buf, uint32_t max_len, uint32_t* ip_out, uint16_t* port_out) {
    gt_socket_msg msg;
    msg.buf = (uint64_t) buf;
    msg.len = max_len;
    msg.ip = 0;
    msg.port = 0;
    int n = (int) (int64_t) gt_syscall(124, (uint64_t) handle, (uint64_t) &msg, 0);
    if (ip_out != NULL) {
        *ip_out = msg.ip;
    }
    if (port_out != NULL) {
        *port_out = msg.port;
    }
    return n;
}

// The network stack's live addressing (DHCP lease or fallback) -
// syscall 130. Every address uses GT_IP() packing.
typedef struct __attribute__((packed)) {
    uint32_t ip;
    uint32_t mask;
    uint32_t gateway;
    uint32_t dns;
} gt_net_config;

static __attribute__((unused)) bool gt_get_net_config(gt_net_config* out) {
    return gt_syscall(130, (uint64_t) out, 0, 0) == 0;
}

// The interface traffic goes through (syscall 162).
#define GT_NET_LINK_NONE 0
#define GT_NET_LINK_ETHERNET 1
#define GT_NET_LINK_WIFI 2

typedef struct __attribute__((packed)) {
    uint8_t mac[6];
    uint8_t link;       // GT_NET_LINK_*
    uint8_t link_up;    // cable plugged in / Wi-Fi associated
    uint8_t from_dhcp;  // addresses from a DHCP lease, not the static fallback
} gt_net_info;

static __attribute__((unused)) bool gt_get_net_info(gt_net_info* out) {
    return gt_syscall(162, (uint64_t) out, 0, 0) == 0;
}

// A fresh DHCP lease (syscall 163, root only). Blocks for the exchange;
// false = no lease, the old addresses stay.
static __attribute__((unused)) bool gt_net_renew(void) {
    return gt_syscall(163, 0, 0, 0) == 0;
}

// ICMP echo (syscalls 20/21): start returns a handle (-1 on failure),
// wait blocks until the reply or the kernel's timeout - true = reply.
static __attribute__((unused)) int gt_ping_start(uint32_t ip) {
    uint64_t r = gt_syscall(20, ip, 0, 0);
    return r == (uint64_t) -1 ? -1 : (int) r;
}

static __attribute__((unused)) bool gt_ping_wait(int handle) {
    return gt_syscall(21, (uint64_t) handle, 0, 0) == 1;
}

// Hostname resolution and connect-by-name live in services.h - they go
// through the userspace "net" service.
