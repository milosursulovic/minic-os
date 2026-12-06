#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// ICMPv6 echo (ping6) only - no other message types. Mirrors
// kernel/net/icmp/icmp.c's own ICMPv4 shape exactly.

#pragma GCC visibility push(hidden)

bool icmp6_ping(uint8_t* target_ip6, uint16_t identifier, uint16_t sequence);

#pragma GCC visibility pop
