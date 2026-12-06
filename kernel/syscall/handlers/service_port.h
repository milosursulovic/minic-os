#pragma once
#include "../../../types.h"

#pragma GCC visibility push(hidden)

// Named service ports (Faza I point 11, proc/ipc/port/port.h) -
// 125 port_create, 126 port_connect, 127 port_call, 128 port_receive,
// 129 port_reply.
bool syscall_service_port(u64 num, u64 a1, u64 a2, u64 a3, u64* result);

#pragma GCC visibility pop
