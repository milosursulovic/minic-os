#pragma once
#include "core.h"
#include "sync.h"

// Named service ports (Faza I point 11, proc/ipc/port/port.h) - syscalls
// 125-129. Synchronous request/reply: gt_port_call() blocks until the
// service answers. Mirrors kernel/syscall/handlers/service_port.c's
// argument structs.

#define GT_PORT_MSG_MAX 256

typedef struct __attribute__((packed)) {
    u64 request;
    u32 request_len;
    u64 reply;
    u32 reply_max;
} gt_port_call_args;

typedef struct __attribute__((packed)) {
    u64 buf;
    u32 max_len;
    u32 call_id;
    i32 client_process;
} gt_port_receive_args;

typedef struct __attribute__((packed)) {
    u64 buf;
    u32 len;
} gt_port_reply_args;

// Service side. gate_syscall: a syscall number a client's sandbox must
// allow to connect (0 = anyone). Only a service-manager-run process may
// create a port.
static __attribute__((unused)) int gt_port_create(const char* name, u32 gate_syscall) {
    return (int) (i64) gt_syscall(125, (u64) name, (u64) gate_syscall, 0);
}

static __attribute__((unused)) int gt_port_connect(const char* name) {
    return (int) (i64) gt_syscall(126, (u64) name, 0, 0);
}

static __attribute__((unused)) int gt_port_call(int handle, const void* request, u32 request_len,
                                                void* reply, u32 reply_max) {
    gt_port_call_args args;
    args.request = (u64) request;
    args.request_len = request_len;
    args.reply = (u64) reply;
    args.reply_max = reply_max;
    return (int) (i64) gt_syscall(127, (u64) handle, (u64) &args, 0);
}

// Blocks for the next request. Returns its length; *call_id_out names it
// for gt_port_reply(), *client_out is the caller's process index as the
// kernel saw it (unforgeable).
static __attribute__((unused)) int gt_port_receive(int handle, void* buf, u32 max_len,
                                                   u32* call_id_out, int* client_out) {
    gt_port_receive_args args;
    args.buf = (u64) buf;
    args.max_len = max_len;
    args.call_id = 0;
    args.client_process = -1;
    int n = (int) (i64) gt_syscall(128, (u64) handle, (u64) &args, 0);
    *call_id_out = args.call_id;
    *client_out = args.client_process;
    return n;
}

static __attribute__((unused)) bool gt_port_reply(int handle, u32 call_id, const void* reply, u32 len) {
    gt_port_reply_args args;
    args.buf = (u64) reply;
    args.len = len;
    return gt_syscall(129, (u64) handle, (u64) call_id, (u64) &args) == 0;
}

// Client convenience: connects on first use (caching the handle in
// *handle_cache, which must start at -1) and reconnects once if the call
// fails - a restarted service has a new port, so the old handle is stale.
// A failed connect is retried for up to ~100 ticks, covering a service
// that is still starting or being restarted by the service manager.
static __attribute__((unused)) int gt_service_call(const char* name, int* handle_cache, const void* request,
                                                   u32 request_len, void* reply, u32 reply_max) {
    int attempt = 0;
    while (attempt < 2) {
        if (*handle_cache < 0) {
            *handle_cache = gt_port_connect(name);
            int waited = 0;
            while (*handle_cache < 0 && waited < 20) {
                gt_sleep_ticks(5);
                *handle_cache = gt_port_connect(name);
                waited = waited + 1;
            }
            if (*handle_cache < 0) {
                return -1;
            }
        }
        int n = gt_port_call(*handle_cache, request, request_len, reply, reply_max);
        if (n >= 0) {
            return n;
        }
        gt_syscall(13, (u64) *handle_cache, 0, 0);  // drop the stale handle
        *handle_cache = -1;
        attempt = attempt + 1;
    }
    return -1;
}
