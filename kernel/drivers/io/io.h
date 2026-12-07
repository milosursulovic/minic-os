#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

typedef struct {
    uint8_t character;
    uint8_t color;
} vga_char;

extern volatile vga_char* g_vga;
extern int g_vga_cursor;

void outb(uint16_t port, uint8_t value);
uint8_t inb(uint16_t port);
void outw(uint16_t port, uint16_t value);
uint16_t inw(uint16_t port);
// count 16-bit words from/to port in one string instruction (rep insw /
// rep outsw) - a hypervisor moves the whole block in one exit, instead of
// one per inw/outw.
void insw(uint16_t port, uint16_t* buffer, uint32_t count);
void outsw(uint16_t port, const uint16_t* buffer, uint32_t count);
void outl(uint16_t port, uint32_t value);
uint32_t inl(uint16_t port);

void serial_putc(uint8_t c);
void serial_print(const char* s);
void vga_putc(char c);
void vga_print(const char* s);
// Advances both serial (real '\n') and VGA cursor to the next line.
void new_line(void);
// Enables the hardware text-mode cursor (CRTC index 0x0A/0x0B) with a
// normal underline shape - call once at boot before anything relies on
// the cursor being visible.
void vga_enable_cursor(void);
// Moves the real hardware cursor (CRTC index 0x0E/0x0F, cell index into
// the 80x25 grid) to match g_vga_cursor - called after every g_vga_cursor
// change; without this the VGA text buffer updates but the blinking
// cursor glyph itself never moves.
void vga_update_cursor(int pos);

// Every character vga_putc() ever draws is also mirrored here (a plain
// ring buffer, wrapping on storage - g_term_write_pos itself only ever
// grows) - this is what lets a ring3 terminal window (proc/apps/terminal.c)
// show the exact same output the console shell already prints, with no
// change to how shell commands produce that output at all.
#define TERM_SCROLLBACK_SIZE 16384
extern char g_term_scrollback[TERM_SCROLLBACK_SIZE];
extern uint64_t g_term_write_pos;
// Backspace bypasses vga_putc() entirely (kernel/isr/isr.c's scancode
// 0x0E handler pokes g_vga[] directly, to erase in place rather than
// append) - without a separate mirror hook, the GUI terminal window
// (proc/apps/terminal.c) never learns a character was deleted and keeps
// showing it forever, even though the real VGA buffer erased it
// correctly. Appends a literal '\b' marker byte for terminal_feed() to
// interpret as "erase the previous mirrored character", same idea as a
// real terminal's backspace-is-just-another-byte-in-the-stream model.
void term_scrollback_backspace(void);
// A real terminal clear is just another byte in the mirrored stream, same
// idea as the backspace marker above - '\f' (0x0C) is never otherwise
// produced by any shell command's output, so it's free to use as a
// dedicated "wipe the mirrored view" signal for terminal.c's terminal_feed().
void term_scrollback_clear(void);
// Real cursor movement (Left/Right arrows, and the internal cursor-reposition
// step after a mid-line insert/delete redraws its tail) is pure hardware
// cursor repositioning on the real VGA side - no character is drawn, so
// vga_putc()'s own automatic mirroring never sees it. These two marker
// bytes (0x02/0x03 - unused anywhere else in this stream) let the GUI
// terminal window (proc/apps/terminal.c) move its own tracked column in
// lockstep, same "backspace/clear are just more bytes in the stream" idea.
void term_scrollback_cursor_left(void);
void term_scrollback_cursor_right(void);

#pragma GCC visibility pop
