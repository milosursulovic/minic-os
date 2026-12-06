#pragma once
#include "core.h"

// Faza I point 8 item 4: real structured payload over a Channel, beyond
// one raw uint64_t (syscalls 85/86). Split out of the former single
// gui_toolkit.h.

static __attribute__((unused)) bool gt_channel_send_msg(int handle, const void* data, uint32_t len) {
    return gt_syscall(85, (uint64_t) handle, (uint64_t) data, (uint64_t) len) != (uint64_t) -1;
}

static __attribute__((unused)) uint32_t gt_channel_receive_msg(int handle, void* buf, uint32_t max_len) {
    return (uint32_t) gt_syscall(86, (uint64_t) handle, (uint64_t) buf, (uint64_t) max_len);
}
