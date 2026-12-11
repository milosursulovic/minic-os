#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "../sched/task.h"

#pragma GCC visibility push(hidden)

// How long a syscall keeps a CPU to itself (the browser plan's risk 3).
// A syscall runs with interrupts off and holding the big kernel lock from
// the moment it gets the CPU until it either returns or switches to
// another task in yield(); every such stretch is timed with the TSC and
// kept per syscall number: the longest one, how many there were and how
// many ran past 1 ms. Interrupts, the timer and every other CPU's
// syscalls wait for exactly these stretches. Shell `syslat [reset]`.

#define SYSLAT_SYSCALLS 256

void syslat_enter(task* t, uint64_t num);  // syscall entry, BKL held
void syslat_leave(task* t);                // syscall exit
void syslat_switch_out(task* t);           // yield() is about to switch away from t
void syslat_switch_in(task* t);            // ... and t runs again

// Prints the syscalls with the longest stretches (shell `syslat`).
void syslat_report(void);
void syslat_reset(void);

#pragma GCC visibility pop
