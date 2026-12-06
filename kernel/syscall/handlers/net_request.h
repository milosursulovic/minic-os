#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Async ping/dns/tcp_fetch + wait (20/21 ping, 22/23 dns, 24/25 tcp_fetch).
bool syscall_net_request(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t* result);

#pragma GCC visibility pop
