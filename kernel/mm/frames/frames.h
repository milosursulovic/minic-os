#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Multiboot info pointer, stashed from EBX by boot.s (`_start` takes no params).
extern uint32_t g_multiboot_info_ptr;
// Real multiboot magic, stashed from EAX by boot.s - 0x2BADB002 means
// g_multiboot_info_ptr is the flat multiboot1 `multiboot_info` struct
// below; 0x36D76289 (MULTIBOOT2_MAGIC) means it's a completely
// different multiboot2 tag-list format instead (see multiboot2_*
// structs below) - the two are NOT interchangeable, reading one as the
// other silently misinterprets memory.
extern uint32_t g_multiboot_magic;
static const uint32_t MULTIBOOT2_BOOTLOADER_MAGIC = 0x36D76289;

// Full real multiboot1 info structure (was frames.c-private and only
// defined through mmap_addr) - extended so kernel/drivers/vbe/vbe.c can
// read the real framebuffer fields boot.s's MB_FLAGS bit2 now requests.
// Every field before framebuffer_addr is currently unused by this
// kernel but position-critical - packed, so getting the shape right
// gets every later offset right without guessing (framebuffer_addr
// really does land at byte offset 88 per the real multiboot1 spec).
typedef struct __attribute__((packed)) {
    uint32_t flags;
    uint32_t mem_lower;
    uint32_t mem_upper;
    uint32_t boot_device;
    uint32_t cmdline;
    uint32_t mods_count;
    uint32_t mods_addr;
    uint32_t syms0;
    uint32_t syms1;
    uint32_t syms2;
    uint32_t syms3;
    uint32_t mmap_length;
    uint32_t mmap_addr;
    uint32_t drives_length;
    uint32_t drives_addr;
    uint32_t config_table;
    uint32_t boot_loader_name;
    uint32_t apm_table;
    uint32_t vbe_control_info;
    uint32_t vbe_mode_info;
    uint16_t vbe_mode;
    uint16_t vbe_interface_seg;
    uint16_t vbe_interface_off;
    uint16_t vbe_interface_len;
    uint64_t framebuffer_addr;
    uint32_t framebuffer_pitch;
    uint32_t framebuffer_width;
    uint32_t framebuffer_height;
    uint8_t framebuffer_bpp;
    uint8_t framebuffer_type;
    uint8_t color_info[6];  // palette/RGB field-position info - unused, present only to keep the struct's real total size honest
} multiboot_info;

// Flags bit 12: framebuffer_* fields below mmap are valid (set by
// GRUB/QEMU only when boot.s's MB_FLAGS bit2 request was honored).
static const uint32_t MULTIBOOT_INFO_FLAG_FRAMEBUFFER = 0x1000;
// framebuffer_type == 1: RGB direct-color (not indexed/EGA-text) - the
// only kind this kernel's fb_put_pixel()/compositor ever assumed.
static const uint8_t MULTIBOOT_FRAMEBUFFER_TYPE_RGB = 1;

// ---- Multiboot2 boot-info structures (completely different shape
// from multiboot1's flat struct above - a `total_size`/`reserved`
// header followed by a real tag list, each tag 8-byte aligned, real
// spec confirmed via GNU GRUB's own multiboot2.h) ----
typedef struct __attribute__((packed)) {
    uint32_t total_size;
    uint32_t reserved;
    // tags immediately follow, first one right here
} multiboot2_info;

// Common prefix every multiboot2 boot-info tag starts with - real
// per-tag size (not padded) tells you where this tag's own data ends;
// the NEXT tag starts at that offset rounded up to 8 bytes.
typedef struct __attribute__((packed)) {
    uint32_t type;
    uint32_t size;
} multiboot2_tag;

#define MULTIBOOT2_TAG_TYPE_END 0
#define MULTIBOOT2_TAG_TYPE_MMAP 6
#define MULTIBOOT2_TAG_TYPE_FRAMEBUFFER 8

typedef struct __attribute__((packed)) {
    uint64_t addr;
    uint64_t len;
    uint32_t type;  // 1 = available RAM - same meaning as multiboot1's mmap_entry.type
    uint32_t zero;
} multiboot2_mmap_entry;

typedef struct __attribute__((packed)) {
    uint32_t type;  // MULTIBOOT2_TAG_TYPE_MMAP
    uint32_t size;
    uint32_t entry_size;    // real per-entry size (spec-defined, usually 24 - never assumed, always used to step the array)
    uint32_t entry_version;
    // multiboot2_mmap_entry entries[] immediately follow, entry_size bytes apart
} multiboot2_tag_mmap;

typedef struct __attribute__((packed)) {
    uint32_t type;  // MULTIBOOT2_TAG_TYPE_FRAMEBUFFER
    uint32_t size;
    uint64_t framebuffer_addr;
    uint32_t framebuffer_pitch;
    uint32_t framebuffer_width;
    uint32_t framebuffer_height;
    uint8_t framebuffer_bpp;
    uint8_t framebuffer_type;
    uint16_t reserved;
    // color-info union (palette or RGB field-position bytes) follows -
    // unused, this kernel's own 32bpp-RGB-only assumption never needs it.
} multiboot2_tag_framebuffer;

// Real per-spec tag-list walk: rounds `size` up to the next 8-byte
// boundary to find the next tag, stops at the type-0 end tag. Shared
// by frames.c (memory map) and vbe.c (framebuffer) so both real
// multiboot2 consumers step the list identically.
static inline multiboot2_tag* multiboot2_next_tag(multiboot2_tag* tag) {
    uint64_t addr = (uint64_t) tag;
    uint64_t advance = (tag->size + 7u) & ~7u;
    return (multiboot2_tag*) (addr + advance);
}

extern uint32_t g_total_frames;
extern uint32_t g_free_frame_count;
// Frames of real RAM (the memory map's usable ranges below 1GB, the
// kernel image included). g_total_frames is the bitmap's fixed 1GB span.
extern uint32_t g_ram_frames;
extern void* g_last_frame;

void frames_init(void);
void* alloc_frame(void);
void free_frame(void* addr);
void* alloc_frames_contiguous(uint32_t count);
void free_frames_contiguous(void* addr, uint32_t count);

#pragma GCC visibility pop
