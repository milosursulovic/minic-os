#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

extern uint64_t g_tick_count;
// Real Shift/Ctrl/Alt state (Faza II point 17) - live, global, like a
// real OS's modifier state; shell/editor/editor.c reads g_shift_down
// directly for the same shift-aware character mapping isr.c's own
// console/focused-window paths use.
extern bool g_shift_down;
extern bool g_ctrl_down;
extern bool g_alt_down;

// saved_rip is the interrupted context's RIP, for GPF/page fault diagnostics.
void interrupt_handler(uint64_t vector, uint64_t error_code, uint64_t saved_rip, uint64_t saved_cs);
// One character into the console shell's input line, as if typed (Enter
// submits it) - the keyboard ISR's own path, also syscall 160's.
void console_type_char(char c);

uint64_t read_cr2(void);

#pragma GCC visibility pop
