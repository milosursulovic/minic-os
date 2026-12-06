#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// One atomic async tcp_fetch(), own worker/pool - a fetch runs far
// longer than a ping/DNS round trip, so sharing would starve them.
#define TCP_REQUEST_SLOTS 2
#define TCP_REQUEST_PAYLOAD_SIZE 256
#define TCP_REQUEST_RESPONSE_SIZE 512

typedef struct {
    bool used;
    bool done;
    uint8_t target_ip[4];
    uint16_t target_port;
    char payload[TCP_REQUEST_PAYLOAD_SIZE];
    uint16_t payload_len;
    uint8_t response[TCP_REQUEST_RESPONSE_SIZE];
    uint32_t response_len;
    bool ok;
} net_tcp_request;

extern net_tcp_request g_net_tcp_requests[TCP_REQUEST_SLOTS];

int alloc_net_tcp_request(uint8_t* target_ip, uint16_t target_port, const char* payload, uint16_t payload_len);
void free_net_tcp_request(int slot_index);
void tcp_worker_entry(void);

#pragma GCC visibility pop
