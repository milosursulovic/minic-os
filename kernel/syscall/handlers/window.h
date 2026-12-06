#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Window/mouse/input - 26-34 (create/move/raise/close/fill_rect/
// draw_text/query/create_borderless, mouse_query), 58
// (register_terminal_window), 69/70 (focus_window/read_key), 94
// (draw_wallpaper - real desktop wallpaper image, kernel/gfx/wallpaper/).
bool syscall_window(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t* result);

#pragma GCC visibility pop
