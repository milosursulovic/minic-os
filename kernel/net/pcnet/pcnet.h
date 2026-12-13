#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

#define PCNET_TX_RING_LOG2 3   // 8 descriptors
#define PCNET_RX_RING_LOG2 8   // 256 descriptors, two 2KB buffers per frame
#define PCNET_BUFFER_SIZE 2048

// Finds the card, resets it, sets up the rings and starts it (polled, no
// interrupts). False if there is none or it didn't come up.
bool pcnet_init(void);
bool pcnet_present(void);
void pcnet_get_mac(uint8_t* mac_out);
bool pcnet_link_up(void);
bool pcnet_send(const uint8_t* data, uint16_t len);
// One received frame (its length, without the FCS) if the card has one
// ready, waiting up to a short spin; 0 if none.
uint16_t pcnet_receive(uint8_t* out, uint16_t max_len);
// Same, without waiting.
uint16_t pcnet_try_receive(uint8_t* out, uint16_t max_len);
// CSR0 and the frames counted since init, for the shell's `nic`.
uint32_t pcnet_csr0(void);

#pragma GCC visibility pop
