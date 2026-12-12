// Low-level output: VGA text buffer, serial port, raw port I/O.

#include "io.h"

volatile vga_char* g_vga;
int g_vga_cursor;

char g_term_scrollback[TERM_SCROLLBACK_SIZE];
uint64_t g_term_write_pos;

static void term_scrollback_append(char c) {
    g_term_scrollback[g_term_write_pos % TERM_SCROLLBACK_SIZE] = c;
    g_term_write_pos = g_term_write_pos + 1;
}

void term_scrollback_backspace(void) {
    term_scrollback_append('\b');
}

void term_scrollback_clear(void) {
    term_scrollback_append('\f');
}

void term_scrollback_cursor_left(void) {
    term_scrollback_append((char) 0x02);
}

void term_scrollback_cursor_right(void) {
    term_scrollback_append((char) 0x03);
}

void outb(uint16_t port, uint8_t value) {
    __asm__ volatile("outb %0, %1" : : "a"(value), "Nd"(port));
}

uint8_t inb(uint16_t port) {
    uint8_t value;
    __asm__ volatile("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

void outw(uint16_t port, uint16_t value) {
    __asm__ volatile("outw %0, %1" : : "a"(value), "Nd"(port));
}

void insw(uint16_t port, uint16_t* buffer, uint32_t count) {
    uint64_t n = count;
    __asm__ volatile("rep insw" : "+D"(buffer), "+c"(n) : "d"(port) : "memory");
}

void outsw(uint16_t port, const uint16_t* buffer, uint32_t count) {
    uint64_t n = count;
    __asm__ volatile("rep outsw" : "+S"(buffer), "+c"(n) : "d"(port) : "memory");
}

uint16_t inw(uint16_t port) {
    uint16_t value;
    __asm__ volatile("inw %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

void outl(uint16_t port, uint32_t value) {
    __asm__ volatile("outl %0, %1" : : "a"(value), "Nd"(port));
}

uint32_t inl(uint16_t port) {
    uint32_t value;
    __asm__ volatile("inl %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

void serial_putc(uint8_t c) {
    outb(0x3F8, c);
}

void serial_print(const char* s) {
    int i = 0;
    while (s[i] != '\0') {
        serial_putc((uint8_t) s[i]);
        i = i + 1;
    }
}

static void vga_put_char(char c) {
    g_vga[g_vga_cursor].character = (uint8_t) c;
    g_vga[g_vga_cursor].color = 0x0F;
    g_vga_cursor = g_vga_cursor + 1;
    term_scrollback_append(c);
}

void vga_putc(char c) {
    vga_put_char(c);
    vga_update_cursor(g_vga_cursor);
}

// The hardware cursor moves once per string: it is four port writes, each
// a VM exit under a hypervisor - per character they made printing a line
// cost milliseconds.
void vga_print(const char* s) {
    int i = 0;
    while (s[i] != '\0') {
        vga_put_char(s[i]);
        i = i + 1;
    }
    if (i > 0) {
        vga_update_cursor(g_vga_cursor);
    }
}

void new_line(void) {
    serial_putc('\n');
    term_scrollback_append('\n');
    g_vga_cursor = ((g_vga_cursor / 80) + 1) * 80;
    if (g_vga_cursor >= 2000) {
        g_vga_cursor = 80;  // wrap; row 0 keeps the boot message (no real scrolling yet)
    }
    vga_update_cursor(g_vga_cursor);
}

void vga_enable_cursor(void) {
    outb(0x3D4, 0x0A);
    outb(0x3D5, (uint8_t) ((inb(0x3D5) & 0xC0) | 14));  // start scanline 14 - underline shape
    outb(0x3D4, 0x0B);
    outb(0x3D5, (uint8_t) ((inb(0x3D5) & 0xE0) | 15));  // end scanline 15
}

void vga_update_cursor(int pos) {
    outb(0x3D4, 0x0F);
    outb(0x3D5, (uint8_t) (pos & 0xFF));
    outb(0x3D4, 0x0E);
    outb(0x3D5, (uint8_t) ((pos >> 8) & 0xFF));
}
