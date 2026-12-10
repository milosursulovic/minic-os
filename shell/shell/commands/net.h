#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

void cmd_netconns(void);
void cmd_tcpstat(void);
void cmd_tcpdrop(const char* arg);
void cmd_dhcplease(const char* arg);
void cmd_netstat(void);
void cmd_arp(void);
void cmd_ping(void);
void cmd_ipconfig(void);
void cmd_ipv6config(void);
void cmd_ping6(void);
void cmd_dns(void);
void cmd_tcp(void);
void cmd_tlsfetch(void);
void cmd_httpserve(void);

// Shared with commands/hardware.c's cmd_nic - both print a 6-byte MAC in
// the same colon-hex form.
void print_mac(uint8_t* mac);

#pragma GCC visibility pop
