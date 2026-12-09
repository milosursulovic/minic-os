#pragma once

#include <stdint.h>

#pragma GCC visibility push(hidden)

// x87/SSE state for ring3 code (browser prerequisite P3). The kernel
// itself is built -mgeneral-regs-only and never touches these registers,
// so whatever is in them always belongs to the current task: yield()
// saves the outgoing task's copy and loads the incoming one's on every
// switch (eager - no #NM/CR0.TS lazy scheme, so a task can migrate to
// another CPU with nothing left behind in the old CPU's registers).
// No XSAVE/AVX: CR4.OSXSAVE stays clear, so YMM state doesn't exist.

#define FPU_STATE_BYTES 512  // the FXSAVE area

// CR0/CR4 setup on the calling CPU, plus a clean default register state.
// Every CPU runs it once, before its first task switch.
void fpu_cpu_init(void);

// The state a new task starts with: x87 FCW 0x037F (every exception
// masked, 64-bit precision, round to nearest), MXCSR 0x1F80 (the same
// for SSE), every register zero.
void fpu_init_state(uint8_t* area);

// area: 16-byte aligned, FPU_STATE_BYTES long.
static inline void fpu_save(uint8_t* area) {
    __asm__ volatile("fxsave64 (%0)" : : "r"(area) : "memory");
}

static inline void fpu_restore(const uint8_t* area) {
    __asm__ volatile("fxrstor64 (%0)" : : "r"(area) : "memory");
}

#pragma GCC visibility pop
