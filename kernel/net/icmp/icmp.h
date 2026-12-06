#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

bool icmp_ping(uint8_t* target_ip, uint16_t identifier, uint16_t sequence);

#pragma GCC visibility pop
