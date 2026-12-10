#pragma once
#include "core.h"
#include "port.h"
#include "socket.h"

// System services (Faza I point 11) - init starts them through the
// service manager, each serves one named port (proc/ipc/port/port.h).
// This header is both sides' contract: the request/reply layouts below
// are what proc/services/*/ implement and what the gt_* clients send.
// Every request starts with a one-byte op.

// --- "log": system log (proc/services/log/log_service.c) ---
#define LOG_OP_WRITE 1  // [op][text...]      -> uint32_t sequence number of the new line
#define LOG_OP_READ 2   // [op][uint32_t sequence] -> the line's text (empty: no such line anymore)
#define LOG_OP_COUNT 3  // [op]               -> uint32_t lines written since the service started
#define LOG_LINE_MAX 120

// --- "time": RTC wall clock + uptime (proc/services/time/time_service.c) ---
#define TIME_OP_TIME 1    // -> gt_time_reply {hour, minute, second}
#define TIME_OP_DATE 2    // -> gt_date_reply {day, month, year}
#define TIME_OP_UPTIME 3  // -> uint64_t ticks since boot

typedef struct __attribute__((packed)) {
    uint8_t hour;
    uint8_t minute;
    uint8_t second;
} gt_time_reply;

typedef struct __attribute__((packed)) {
    uint8_t day;
    uint8_t month;
    uint16_t year;
} gt_date_reply;

// --- "net": userspace DNS resolver (proc/services/net/net_service.c) ---
#define NET_OP_RESOLVE 1  // [op][hostname...] -> gt_resolve_reply
#define NET_OP_RESOLVE6 2 // [op][hostname...] -> gt_resolve6_reply (AAAA)
#define NET_HOSTNAME_MAX 64

typedef struct __attribute__((packed)) {
    uint8_t ok;
    uint8_t from_cache;
    uint32_t ip;  // GT_IP() packing
} gt_resolve_reply;

typedef struct __attribute__((packed)) {
    uint8_t ok;
    uint8_t from_cache;
    uint8_t addr[16];  // network byte order
} gt_resolve6_reply;

static __attribute__((unused)) int g_gt_log_port = -1;
static __attribute__((unused)) int g_gt_time_port = -1;
static __attribute__((unused)) int g_gt_net_port = -1;

// Appends one line to the system log. Returns its sequence number, or -1.
static __attribute__((unused)) int gt_log(const char* text) {
    uint8_t req[1 + LOG_LINE_MAX];
    req[0] = LOG_OP_WRITE;
    uint32_t n = 0;
    while (text[n] != '\0' && n < LOG_LINE_MAX) {
        req[1 + n] = (uint8_t) text[n];
        n = n + 1;
    }
    uint32_t seq = 0;
    if (gt_service_call("log", &g_gt_log_port, req, 1 + n, &seq, sizeof(seq)) != (int) sizeof(seq)) {
        return -1;
    }
    return (int) seq;
}

// Copies line `seq` (NUL-terminated) into out. Returns its length, or -1.
static __attribute__((unused)) int gt_log_read(uint32_t seq, char* out, uint32_t out_max) {
    uint8_t req[5];
    req[0] = LOG_OP_READ;
    req[1] = (uint8_t) seq;
    req[2] = (uint8_t) (seq >> 8);
    req[3] = (uint8_t) (seq >> 16);
    req[4] = (uint8_t) (seq >> 24);
    int n = gt_service_call("log", &g_gt_log_port, req, 5, out, out_max - 1);
    if (n < 0) {
        return -1;
    }
    out[n] = '\0';
    return n;
}

static __attribute__((unused)) int gt_log_count(void) {
    uint8_t op = LOG_OP_COUNT;
    uint32_t count = 0;
    if (gt_service_call("log", &g_gt_log_port, &op, 1, &count, sizeof(count)) != (int) sizeof(count)) {
        return -1;
    }
    return (int) count;
}

// Real wall-clock time (24-hour), from the time service's own CMOS reads.
static __attribute__((unused)) bool gt_get_time(uint8_t* hour, uint8_t* minute, uint8_t* second) {
    uint8_t op = TIME_OP_TIME;
    gt_time_reply r;
    if (gt_service_call("time", &g_gt_time_port, &op, 1, &r, sizeof(r)) != (int) sizeof(r)) {
        return false;
    }
    *hour = r.hour;
    *minute = r.minute;
    *second = r.second;
    return true;
}

static __attribute__((unused)) bool gt_get_date(uint8_t* day, uint8_t* month, uint16_t* year) {
    uint8_t op = TIME_OP_DATE;
    gt_date_reply r;
    if (gt_service_call("time", &g_gt_time_port, &op, 1, &r, sizeof(r)) != (int) sizeof(r)) {
        return false;
    }
    *day = r.day;
    *month = r.month;
    *year = r.year;
    return true;
}

// Real A-record lookup through the userspace network service. Callers
// whose sandbox has no network permission can't connect to it.
static __attribute__((unused)) bool gt_dns_resolve(const char* hostname, uint32_t* ip_out) {
    uint8_t req[1 + NET_HOSTNAME_MAX];
    req[0] = NET_OP_RESOLVE;
    uint32_t n = 0;
    while (hostname[n] != '\0') {
        if (n >= NET_HOSTNAME_MAX) {
            return false;
        }
        req[1 + n] = (uint8_t) hostname[n];
        n = n + 1;
    }
    gt_resolve_reply r;
    if (gt_service_call("net", &g_gt_net_port, req, 1 + n, &r, sizeof(r)) != (int) sizeof(r) || !r.ok) {
        return false;
    }
    *ip_out = r.ip;
    return true;
}

// AAAA lookup through the same service: the IPv6 address in addr_out[16].
static __attribute__((unused)) bool gt_dns_resolve6(const char* hostname, uint8_t* addr_out) {
    uint8_t req[1 + NET_HOSTNAME_MAX];
    req[0] = NET_OP_RESOLVE6;
    uint32_t n = 0;
    while (hostname[n] != '\0') {
        if (n >= NET_HOSTNAME_MAX) {
            return false;
        }
        req[1 + n] = (uint8_t) hostname[n];
        n = n + 1;
    }
    gt_resolve6_reply r;
    if (gt_service_call("net", &g_gt_net_port, req, 1 + n, &r, sizeof(r)) != (int) sizeof(r) || !r.ok) {
        return false;
    }
    for (int i = 0; i < 16; i++) {
        addr_out[i] = r.addr[i];
    }
    return true;
}

// The roadmap's native shape: Socket.tcp() + connect("example.com", 443)
// in one call - resolve, create, connect. Returns the handle, or -1.
static __attribute__((unused)) int gt_socket_tcp_connect(const char* hostname, uint16_t port) {
    uint32_t ip;
    if (!gt_dns_resolve(hostname, &ip)) {
        return -1;
    }
    int handle = gt_socket_create(GT_SOCKET_STREAM);
    if (handle < 0) {
        return -1;
    }
    if (!gt_socket_connect(handle, ip, port)) {
        gt_socket_close(handle);
        return -1;
    }
    return handle;
}
