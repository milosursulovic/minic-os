#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Ticks/term-scrollback/sys-info/GUI-app-spawn/time/date - 35, 36, 40,
// 41, 42, 43.
bool syscall_system(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t* result);
// Real shared GUI-app spawn path (app_id 0=Terminal/1=File Manager/
// 2=Settings/3=Device Manager/4=Service Manager) - used by syscall 41's
// own handler and by kernel/isr/isr.c's real Ctrl+Alt+T hotkey (Faza II
// point 17). Returns the new process index, or -1 on failure.
int spawn_gui_app_index(int app_id);

#pragma GCC visibility pop
