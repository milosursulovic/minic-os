#pragma once
#include "core.h"
#include "sync.h"

// Named service ports (Faza I point 11, proc/ipc/port/port.h) - syscalls
// 125-129. Synchronous request/reply: gt_port_call() blocks until the
// service answers. Mirrors kernel/syscall/handlers/service_port.c's
// argument structs.

#define GT_PORT_MSG_MAX 256

typedef struct __attribute__((packed)) {
    uint64_t request;
    uint32_t request_len;
    uint64_t reply;
    uint32_t reply_max;
} gt_port_call_args;

typedef struct __attribute__((packed)) {
    uint64_t buf;
    uint32_t max_len;
    uint32_t call_id;
    int32_t client_process;
} gt_port_receive_args;

typedef struct __attribute__((packed)) {
    uint64_t buf;
    uint32_t len;
} gt_port_reply_args;

// Service side. gate_syscall: a syscall number a client's sandbox must
// allow to connect (0 = anyone). A service-manager-run process may name
// its port anything; any other process only "app.<something>".
static __attribute__((unused)) int gt_port_create(const char* name, uint32_t gate_syscall) {
    return (int) (int64_t) gt_syscall(125, (uint64_t) name, (uint64_t) gate_syscall, 0);
}

static __attribute__((unused)) int gt_port_connect(const char* name) {
    return (int) (int64_t) gt_syscall(126, (uint64_t) name, 0, 0);
}

static __attribute__((unused)) int gt_port_call(int handle, const void* request, uint32_t request_len,
                                                void* reply, uint32_t reply_max) {
    gt_port_call_args args;
    args.request = (uint64_t) request;
    args.request_len = request_len;
    args.reply = (uint64_t) reply;
    args.reply_max = reply_max;
    return (int) (int64_t) gt_syscall(127, (uint64_t) handle, (uint64_t) &args, 0);
}

// Blocks for the next request. Returns its length; *call_id_out names it
// for gt_port_reply(), *client_out is the caller's process index as the
// kernel saw it (unforgeable).
static __attribute__((unused)) int gt_port_receive(int handle, void* buf, uint32_t max_len,
                                                   uint32_t* call_id_out, int* client_out) {
    gt_port_receive_args args;
    args.buf = (uint64_t) buf;
    args.max_len = max_len;
    args.call_id = 0;
    args.client_process = -1;
    int n = (int) (int64_t) gt_syscall(128, (uint64_t) handle, (uint64_t) &args, 0);
    *call_id_out = args.call_id;
    *client_out = args.client_process;
    return n;
}

// Non-blocking receive (an app's event loop polls instead of waiting):
// GT_PORT_EMPTY when nothing is queued.
#define GT_PORT_EMPTY (-2)
static __attribute__((unused)) int gt_port_receive_nb(int handle, void* buf, uint32_t max_len, uint32_t* call_id_out,
                                                      int* client_out) {
    gt_port_receive_args args;
    args.buf = (uint64_t) buf;
    args.max_len = max_len;
    args.call_id = 0;
    args.client_process = -1;
    int n = (int) (int64_t) gt_syscall(128, (uint64_t) handle, (uint64_t) &args, 1);
    *call_id_out = args.call_id;
    *client_out = args.client_process;
    return n;
}

static __attribute__((unused)) bool gt_port_reply(int handle, uint32_t call_id, const void* reply, uint32_t len) {
    gt_port_reply_args args;
    args.buf = (uint64_t) reply;
    args.len = len;
    return gt_syscall(129, (uint64_t) handle, (uint64_t) call_id, (uint64_t) &args) == 0;
}

// Client convenience: connects on first use (caching the handle in
// *handle_cache, which must start at -1) and reconnects once if the call
// fails - a restarted service has a new port, so the old handle is stale.
// A failed connect is retried for up to ~100 ticks, covering a service
// that is still starting or being restarted by the service manager.
static __attribute__((unused)) int gt_service_call(const char* name, int* handle_cache, const void* request,
                                                   uint32_t request_len, void* reply, uint32_t reply_max) {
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
        gt_syscall(13, (uint64_t) *handle_cache, 0, 0);  // drop the stale handle
        *handle_cache = -1;
        attempt = attempt + 1;
    }
    return -1;
}
