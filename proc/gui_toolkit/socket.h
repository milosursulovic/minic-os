#pragma once
#include "core.h"

// Real generic Socket object (proc/ipc/socket/socket.h) - wraps
// kernel/net/tcp/tcp.c's real listen/accept, not just a client fetch.
// Syscalls 59-63. Split out of the former single gui_toolkit.h.

static __attribute__((unused)) int gt_socket_listen(u16 port) {
    u64 result = gt_syscall(59, (u64) port, 0, 0);
    if (result == (u64) -1) {
        return -1;
    }
    return (int) result;
}

// Fixed internal accept timeout (kernel/syscall/handlers/socket.c,
// matches gt_pipe/gt_file's own shapes - 3 syscall args only).
static __attribute__((unused)) int gt_socket_accept(int handle) {
    u64 result = gt_syscall(60, (u64) handle, 0, 0);
    if (result == (u64) -1) {
        return -1;
    }
    return (int) result;
}

static __attribute__((unused)) int gt_socket_send(int handle, const u8* data, u16 len) {
    return (int) gt_syscall(61, (u64) handle, (u64) data, (u64) len);
}

static __attribute__((unused)) int gt_socket_receive(int handle, u8* buf, u32 max_len) {
    return (int) gt_syscall(62, (u64) handle, (u64) buf, (u64) max_len);
}

static __attribute__((unused)) bool gt_socket_close(int handle) {
    return gt_syscall(63, (u64) handle, 0, 0) != (u64) -1;
}

// --- Faza I points 10/13: full socket lifecycle (syscalls 119-124) ---

#define GT_SOCKET_STREAM 1  // TCP
#define GT_SOCKET_DGRAM 2   // UDP
// gt_socket_receive()/gt_socket_recvfrom() result when nothing arrived
// within the kernel's fixed wait (0 means a TCP peer closed instead).
#define GT_SOCKET_TIMEOUT (-2)

// IPv4 address as one number, first octet in the top byte - the packing
// every network syscall here takes.
#define GT_IP(a, b, c, d) (((u32) (a) << 24) | ((u32) (b) << 16) | ((u32) (c) << 8) | (u32) (d))

// Mirrors kernel/syscall/handlers/socket.c's socket_msg.
typedef struct __attribute__((packed)) {
    u64 buf;
    u32 len;
    u32 ip;
    u16 port;
} gt_socket_msg;

static __attribute__((unused)) int gt_socket_create(int type) {
    return (int) (i64) gt_syscall(119, (u64) type, 0, 0);
}

static __attribute__((unused)) bool gt_socket_bind(int handle, u16 port) {
    return gt_syscall(120, (u64) handle, (u64) port, 0) == 0;
}

static __attribute__((unused)) bool gt_socket_listen_on(int handle) {
    return gt_syscall(121, (u64) handle, 0, 0) == 0;
}

static __attribute__((unused)) bool gt_socket_connect(int handle, u32 ip, u16 port) {
    return gt_syscall(122, (u64) handle, ((u64) ip << 16) | (u64) port, 0) == 0;
}

static __attribute__((unused)) int gt_socket_sendto(int handle, const u8* data, u32 len, u32 ip, u16 port) {
    gt_socket_msg msg;
    msg.buf = (u64) data;
    msg.len = len;
    msg.ip = ip;
    msg.port = port;
    return (int) (i64) gt_syscall(123, (u64) handle, (u64) &msg, 0);
}

static __attribute__((unused)) int gt_socket_recvfrom(int handle, u8* buf, u32 max_len, u32* ip_out, u16* port_out) {
    gt_socket_msg msg;
    msg.buf = (u64) buf;
    msg.len = max_len;
    msg.ip = 0;
    msg.port = 0;
    int n = (int) (i64) gt_syscall(124, (u64) handle, (u64) &msg, 0);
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
    u32 ip;
    u32 mask;
    u32 gateway;
    u32 dns;
} gt_net_config;

static __attribute__((unused)) bool gt_get_net_config(gt_net_config* out) {
    return gt_syscall(130, (u64) out, 0, 0) == 0;
}

// Hostname resolution and connect-by-name live in services.h - they go
// through the userspace "net" service.
