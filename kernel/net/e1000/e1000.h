#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

#define TX_RING_SIZE 8
#define RX_RING_SIZE 256         // descriptors; one 4KB frame holds the ring
#define E1000_RX_BUFFER_SIZE 2048  // RCTL.BSIZE

bool e1000_init(void);
void e1000_get_mac(uint8_t* mac_out);
// True once e1000_init() found and mapped the card.
bool e1000_present(void);
bool e1000_link_up(void);
uint32_t e1000_read_reg(uint32_t offset);
void e1000_write_reg(uint32_t offset, uint32_t value);
bool e1000_init_rings(void);
bool e1000_send(uint8_t* data, uint16_t len);
uint16_t e1000_receive(uint8_t* out, uint16_t max_len);
// Same, without waiting: 0 if no frame is ready right now.
uint16_t e1000_try_receive(uint8_t* out, uint16_t max_len);

#pragma GCC visibility pop
