#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Named service ports (Faza I point 11, proc/ipc/port/port.h) -
// 125 port_create, 126 port_connect, 127 port_call, 128 port_receive,
// 129 port_reply.
bool syscall_service_port(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t* result);

#pragma GCC visibility pop
