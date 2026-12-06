#pragma once
#include "core.h"

// Real capability-gated port I/O (Faza I point 14, item 14) - wraps
// syscall 99. handle must be an OBJ_IO_PORT_RANGE grant covering the
// requested port (kernel/syscall/handlers/port_io.c enforces this, not
// just convention) - currently only proc/drivers/rtc_driver/rtc_driver.c
// holds one.

static __attribute__((unused)) int gt_port_inb(int handle, uint16_t port) {
    uint64_t result = gt_syscall(99, (uint64_t) handle, 0, (uint64_t) port);
    return result == (uint64_t) -1 ? -1 : (int) result;
}

static __attribute__((unused)) bool gt_port_outb(int handle, uint16_t port, uint8_t value) {
    uint64_t packed = (uint64_t) port | ((uint64_t) value << 16);
    return gt_syscall(99, (uint64_t) handle, 1, packed) != (uint64_t) -1;
}
