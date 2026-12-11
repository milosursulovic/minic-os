#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// One unfragmented Ethernet frame: 1500 MTU - 20 (IPv4) - 8 (UDP).
#define UDP_MAX_PAYLOAD 1472

bool udp_send(uint8_t* target_ip, uint16_t dst_port, uint16_t src_port, uint8_t* payload, uint16_t payload_len);
// The same over IPv6 (checksum mandatory), routed by ipv6_route().
#define UDP6_MAX_PAYLOAD (1500 - 40 - 8)
bool udp6_send(const uint8_t* dst6, uint16_t dst_port, uint16_t src_port, const uint8_t* payload,
               uint16_t payload_len);
uint16_t udp_receive(uint8_t* expected_src_ip, uint16_t expected_src_port, uint16_t expected_dst_port, uint8_t* out, uint16_t max_len);
// General form: waits up to timeout_ticks for a datagram to dst_port.
// filter_ip (NULL = any) / filter_port (0 = any) restrict the sender;
// src_ip_out/src_port_out (each may be NULL) report who actually sent it.
// Returns the byte count copied into out (0 on timeout).
uint16_t udp_receive_from(uint16_t dst_port, uint8_t* filter_ip, uint16_t filter_port, uint8_t* out, uint16_t max_len,
                     uint64_t timeout_ticks, uint8_t* src_ip_out, uint16_t* src_port_out);

#pragma GCC visibility pop
