// Physical frame allocator: 1 bit per 4KB frame over the identity-mapped 1GB,
// built from the multiboot memory map. Tracks physical frames, not the
// virtual bytes heap.c hands out.

#include "frames.h"

// multiboot_info (the real, full struct) now lives in frames.h - shared
// with kernel/drivers/vbe/vbe.c's vbe_init_multiboot(), which needs the
// framebuffer_* fields this file itself never touches.

// packed: `addr` sits at an unaligned 4-byte offset per the real multiboot spec.
typedef struct __attribute__((packed)) {
    uint32_t size;
    uint64_t addr;
    uint64_t len;
    uint32_t type;  // 1 = available RAM
} mmap_entry;

uint32_t g_multiboot_info_ptr;
uint32_t g_multiboot_magic;

#pragma GCC visibility push(hidden)
extern uint8_t _kernel_end;  // boot/linker.ld - real end of .bss, 4K-aligned
#pragma GCC visibility pop

static uint8_t g_frame_bitmap[32768];
uint32_t g_total_frames;
uint32_t g_free_frame_count;
uint32_t g_ram_frames;
void* g_last_frame;

// Save/restore IF (not a bare cli/sti pair, so this is correct regardless
// of whether interrupts were already off in the caller) - same pattern
// kernel/gfx/window/window.c's window_create() already established for
// exactly this bug class ("a second task's window_create had stomped the
// same slot") and kernel/drivers/rtc/rtc.c independently duplicates for
// its own CMOS-register critical section. alloc_frame()/free_frame()
// never had this protection - a genuine, real root cause found 2026-08-31
// for [[project_mouse_keyboard_race_bug]]: alloc_frame()'s frame_test()-
// then-frame_set() is a plain read-modify-write with no atomicity, so a
// task switch (or a nested interrupt calling alloc_frame() again, e.g.
// window/process spawning racing a demo task's own allocation) landing
// between the test and the set can hand the SAME physical frame to two
// different callers - e.g. two different tasks' own "private" ring3 user
// stacks silently aliasing the same physical memory, each one's writes
// corrupting the other's stack-resident locals from then on. This is
// consistent with every symptom found this session: near-null-looking
// corrupted values (actually the other aliased owner's own data),
// intermittent (only when the allocation race window is actually hit),
// and unrelated to interrupt-frame/canary or stack-depth mechanics
// (both independently ruled clean this same investigation).
static uint64_t disable_interrupts(void) {
    uint64_t saved_flags;
    __asm__ volatile("pushfq\n\tpop %0\n\tcli" : "=r"(saved_flags) : : "memory");
    return saved_flags;
}

static void restore_interrupts(uint64_t saved_flags) {
    __asm__ volatile("push %0\n\tpopfq" : : "r"(saved_flags) : "memory", "cc");
}

static void frame_set(uint32_t frame) {
    uint32_t byte_index = frame / 8;
    uint8_t mask = (uint8_t) (1 << (frame % 8));
    g_frame_bitmap[byte_index] = g_frame_bitmap[byte_index] | mask;
}

static bool frame_test(uint32_t frame) {
    uint32_t byte_index = frame / 8;
    uint8_t mask = (uint8_t) (1 << (frame % 8));
    return (g_frame_bitmap[byte_index] & mask) != 0;
}

// No frame below this index is free: searches start here instead of at
// frame 0, which (one bit and one call at a time, the kernel is -O0) made
// every allocation cost a scan over all the memory in use - most of what a
// big mem_map took. Lowered by every free.
static uint32_t g_first_free;

static void frame_clear(uint32_t frame) {
    uint32_t byte_index = frame / 8;
    uint8_t mask = (uint8_t) (1 << (frame % 8));
    g_frame_bitmap[byte_index] = g_frame_bitmap[byte_index] & (uint8_t) (~mask);
    if (frame < g_first_free) {
        g_first_free = frame;
    }
}

// The first free frame at or after g_first_free (g_total_frames if none),
// skipping whole bytes of the bitmap that are all in use.
static uint32_t first_free_from_hint(void) {
    uint32_t i = g_first_free;
    while (i < g_total_frames) {
        if ((i % 8) == 0 && g_frame_bitmap[i / 8] == 0xFF) {
            i = i + 8;
            continue;
        }
        if (!frame_test(i)) {
            break;
        }
        i = i + 1;
    }
    g_first_free = i;
    return i;
}

// Real range-clamp-then-clear logic shared by both multiboot1's and
// multiboot2's own memory-map walks below (identical math, only the
// tag/entry format differs) - clamps to [kernel_end, 1GB) then clears
// (marks free) every frame in the real, clamped range.
static void mark_range_free(uint64_t start, uint64_t end, uint64_t kernel_end) {
    // Real RAM below the 1GB the allocator covers, kernel image included
    // - what "total memory" means to a user (sys_info).
    uint64_t ram_end = end > 1073741824 ? 1073741824 : end;
    if (ram_end > start) {
        g_ram_frames = g_ram_frames + (uint32_t) ((ram_end - start) / 4096);
    }
    if (start < kernel_end) {
        start = kernel_end;
    }
    if (end > 1073741824) {
        end = 1073741824;
    }
    uint64_t frame = start / 4096;
    uint64_t frame_end = end / 4096;
    while (frame < frame_end) {
        if (frame_test((uint32_t) frame)) {
            frame_clear((uint32_t) frame);
            g_free_frame_count = g_free_frame_count + 1;
        }
        frame = frame + 1;
    }
}

// Everything starts "used"; the memory map clears what's actually free.
void frames_init(void) {
    uint32_t i = 0;
    while (i < 32768) {
        g_frame_bitmap[i] = 255;
        i = i + 1;
    }
    g_total_frames = 262144;  // 1GB / 4KB
    g_free_frame_count = 0;

    uint64_t kernel_end = (uint64_t) &_kernel_end;

    if (g_multiboot_magic == MULTIBOOT2_BOOTLOADER_MAGIC) {
        // Real multiboot2 tag-list walk - completely different shape
        // from the flat multiboot1 struct below (see frames.h). Skip
        // the total_size/reserved header, then step tags until the
        // real MMAP tag (type 6) or the end tag (type 0).
        multiboot2_info* mb2 = (multiboot2_info*) ((uint64_t) g_multiboot_info_ptr);
        multiboot2_tag* tag = (multiboot2_tag*) ((uint64_t) mb2 + sizeof(multiboot2_info));
        while (tag->type != MULTIBOOT2_TAG_TYPE_END) {
            if (tag->type == MULTIBOOT2_TAG_TYPE_MMAP) {
                multiboot2_tag_mmap* mmap_tag = (multiboot2_tag_mmap*) tag;
                uint64_t entry_addr = (uint64_t) mmap_tag + sizeof(multiboot2_tag_mmap);
                uint64_t entries_end = (uint64_t) mmap_tag + mmap_tag->size;
                while (entry_addr < entries_end) {
                    multiboot2_mmap_entry* entry = (multiboot2_mmap_entry*) entry_addr;
                    if (entry->type == 1) {
                        mark_range_free(entry->addr, entry->addr + entry->len, kernel_end);
                    }
                    entry_addr = entry_addr + mmap_tag->entry_size;
                }
                break;
            }
            tag = multiboot2_next_tag(tag);
        }
    } else {
        multiboot_info* info = (multiboot_info*) ((uint64_t) g_multiboot_info_ptr);
        uint64_t mmap_addr = (uint64_t) info->mmap_addr;
        uint64_t mmap_end = mmap_addr + (uint64_t) info->mmap_length;
        uint64_t entry_addr = mmap_addr;
        while (entry_addr < mmap_end) {
            mmap_entry* entry = (mmap_entry*) entry_addr;
            if (entry->type == 1) {
                mark_range_free(entry->addr, entry->addr + entry->len, kernel_end);
            }
            entry_addr = entry_addr + (uint64_t) entry->size + 4;
        }
    }
}

void* alloc_frame(void) {
    uint64_t saved_flags = disable_interrupts();
    uint32_t i = first_free_from_hint();
    if (i < g_total_frames) {
        frame_set(i);
        g_free_frame_count = g_free_frame_count - 1;
        restore_interrupts(saved_flags);
        return (void*) ((uint64_t) i * 4096);
    }
    restore_interrupts(saved_flags);
    return NULL;
}

// `count` physically contiguous frames (so, below 1GB, one contiguous
// identity-mapped buffer), first fit; NULL if no run that long is free.
void* alloc_frames_contiguous(uint32_t count) {
    if (count == 0) {
        return NULL;
    }
    uint64_t saved_flags = disable_interrupts();
    uint32_t run = 0;
    uint32_t i = first_free_from_hint();
    while (i < g_total_frames) {
        if (frame_test(i)) {
            run = 0;
        } else {
            run = run + 1;
            if (run == count) {
                uint32_t first = i + 1 - count;
                uint32_t f = first;
                while (f <= i) {
                    frame_set(f);
                    f = f + 1;
                }
                g_free_frame_count = g_free_frame_count - count;
                restore_interrupts(saved_flags);
                return (void*) ((uint64_t) first * 4096);
            }
        }
        i = i + 1;
    }
    restore_interrupts(saved_flags);
    return NULL;
}

void free_frames_contiguous(void* addr, uint32_t count) {
    uint32_t i = 0;
    while (i < count) {
        free_frame((void*) ((uint64_t) addr + (uint64_t) i * 4096));
        i = i + 1;
    }
}

void free_frame(void* addr) {
    uint64_t saved_flags = disable_interrupts();
    uint64_t a = (uint64_t) addr;
    uint32_t frame = (uint32_t) (a / 4096);
    if (frame_test(frame)) {
        frame_clear(frame);
        g_free_frame_count = g_free_frame_count + 1;
    }
    restore_interrupts(saved_flags);
}
