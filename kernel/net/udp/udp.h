#pragma once

#include "../../../types.h"

#pragma GCC visibility push(hidden)

// One unfragmented Ethernet frame: 1500 MTU - 20 (IPv4) - 8 (UDP).
#define UDP_MAX_PAYLOAD 1472

bool udp_send(u8* target_ip, u16 dst_port, u16 src_port, u8* payload, u16 payload_len);
u16 udp_receive(u8* expected_src_ip, u16 expected_src_port, u16 expected_dst_port, u8* out, u16 max_len);
// General form: waits up to timeout_ticks for a datagram to dst_port.
// filter_ip (NULL = any) / filter_port (0 = any) restrict the sender;
// src_ip_out/src_port_out (each may be NULL) report who actually sent it.
// Returns the byte count copied into out (0 on timeout).
u16 udp_receive_from(u16 dst_port, u8* filter_ip, u16 filter_port, u8* out, u16 max_len,
                     u64 timeout_ticks, u8* src_ip_out, u16* src_port_out);

#pragma GCC visibility pop
