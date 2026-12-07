#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

extern volatile int32_t g_mouse_x;
extern volatile int32_t g_mouse_y;
extern volatile uint8_t g_mouse_buttons;  // bit0=left, bit1=right, bit2=middle
extern volatile uint32_t g_mouse_packet_count;
extern uint32_t g_mouse_raw_byte_count;
// True once mouse_init()'s real IntelliMouse negotiation (three magic
// 0xF3 sample-rate commands + an 0xF2 device-ID re-read) confirms the
// mouse actually reports a scroll wheel - not assumed, checked.
extern bool g_mouse_has_wheel;

// Talks to the PS/2 controller directly - real init, no probing/guessing.
void mouse_init(void);
// Called from isr.c's IRQ12 handler with each raw byte off port 0x60.
void mouse_handle_byte(uint8_t byte);
// Reads and zeroes the accumulated wheel movement since the last call
// (positive = scrolled up) - always 0 if g_mouse_has_wheel is false.
int32_t mouse_take_wheel_delta(void);

void mouse_clamp(void);

#pragma GCC visibility pop
