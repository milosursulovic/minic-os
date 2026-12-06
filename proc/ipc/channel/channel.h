#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Faza I point 8 item 4: message payload is a real byte buffer, not just
// one uint64_t - channel_send()/channel_receive() (below/task.c) stay as thin
// 8-byte wrappers over channel_send_msg()/channel_take_msg() so every
// existing uint64_t-trigger call site is unaffected.
#define CHANNEL_MSG_MAX 128

typedef struct {
    bool used;
    bool full;
    uint32_t msg_len;
    uint8_t msg_data[CHANNEL_MSG_MAX];
} channel;

extern channel g_channels[4];
extern int g_channel_count;

int create_channel(void);
bool channel_has_message(int channel_index);
bool channel_send(int channel_index, uint64_t value);
// Non-blocking. Fails if the slot is full or len exceeds CHANNEL_MSG_MAX.
bool channel_send_msg(int channel_index, const void* data, uint32_t len);
// Caller must already know the slot is full (task.c's blocking wait
// checks channel_has_message() first). Copies min(msg_len,max_len) bytes,
// clears full, returns the REAL msg_len (lets the caller detect truncation
// even when max_len was smaller than what was actually sent).
uint32_t channel_take_msg(int channel_index, void* buf, uint32_t max_len);

#pragma GCC visibility pop
