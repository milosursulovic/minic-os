#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

extern uint64_t g_fb_vaddr;
extern uint32_t g_fb_width;
extern uint32_t g_fb_height;
extern uint32_t g_fb_pitch;
extern bool g_fb_enabled;

bool vbe_init(uint32_t width, uint32_t height);
// Reads a real linear framebuffer already negotiated by GRUB/QEMU's own
// multiboot loader via VESA/GOP before the kernel ran (boot.s's MB_FLAGS
// bit2 request) - works on real hardware, unlike vbe_init()'s
// Bochs/QEMU-only DISPI register interface. False if the bootloader
// didn't grant one, or granted something this kernel can't use (not
// RGB direct-color, or not 32bpp).
bool vbe_init_multiboot(void);
// Real multiboot2 framebuffer path - the one that actually works on
// real UEFI hardware (multiboot1's own video-mode request breaks boot
// entirely under UEFI GRUB - see boot.s's own comment). Same honest
// "graceful false if unusable" contract as vbe_init_multiboot().
bool vbe_init_multiboot2(void);
// Real entry point every caller should use: tries vbe_init_multiboot2()
// (real UEFI GOP framebuffer) first, then vbe_init_multiboot()
// (multiboot1 - kept for completeness, currently unreachable since no
// platform grants it), then falls back to vbe_init(preferred_width,
// preferred_height) - zero regression to the existing QEMU/VirtualBox
// Bochs dev loop.
bool graphics_init(uint32_t preferred_width, uint32_t preferred_height);
// Switches a DISPI (Bochs/VirtualBox) framebuffer to width x height,
// 32bpp, at runtime. False (mode unchanged) for a bootloader-set
// framebuffer, a size outside 640x480..the adapter's max, a width not a
// multiple of 8, or a mode bigger than the measured video memory.
bool vbe_set_mode(uint32_t width, uint32_t height);
// The adapter's largest mode (DISPI caps); the current mode otherwise.
void vbe_max_mode(uint32_t* width_out, uint32_t* height_out);
// The resolution graphics_init() asks for when nothing chose one.
#define DEFAULT_SCREEN_WIDTH 1024
#define DEFAULT_SCREEN_HEIGHT 768
uint16_t vbe_read_reg(uint16_t index);
uint32_t vbe_lfb_phys(void);
// Measured video memory of a DISPI adapter in bytes; 0 = unknown (a
// bootloader-set framebuffer, whose mode can't change anyway).
uint32_t vbe_vram_bytes(void);
void fb_put_pixel(uint32_t x, uint32_t y, uint32_t color);
uint32_t fb_get_pixel(uint32_t x, uint32_t y);
void fb_fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t color);
// Draws one hand-authored 5x7 glyph (A-Z, 0-9, space, . , ! ? : - only -
// see gfx/font.h) at its top-left pixel; unsupported characters are a no-op.
void fb_draw_char(uint32_t x, uint32_t y, char c, uint32_t fg, uint32_t bg);
// Single line only, advances FONT_GLYPH_WIDTH + 1 px per character.
void fb_draw_string(uint32_t x, uint32_t y, const char* s, uint32_t fg, uint32_t bg);

#pragma GCC visibility pop
