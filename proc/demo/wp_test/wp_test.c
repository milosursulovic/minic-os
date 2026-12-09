// CR0.WP, checked from ring3. Spawned by the shell's `wptest [ro|np|dp]`;
// WP_MODE in its environment picks the case:
//   (none)  after fork, a syscall filling a buffer in a page the child
//           still shares copy-on-write with its parent must give the
//           child a private copy - the parent's bytes stay unchanged
//   ro      a syscall handed a read-only Memory.map buffer: the kernel's
//           own write faults, the syscall still finishes, and then only
//           this process is killed
//   np      the same with an unmapped user address
//   dp      a syscall reading an unmapped string runs to its end first

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../gui_toolkit.h"

#define SENTINEL 0x5A5A5A5Aull

// Initialised data: in the loaded image, so present (and COW-shared
// after fork) without either side touching it first.
static gt_process_info g_info = {.pid = (uint32_t) SENTINEL};
static uint8_t g_rand[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};

static uint64_t first8(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) {
        v = (v << 8) | p[i];
    }
    return v;
}

// A used process-table slot to ask syscall 146 about.
static int used_slot(void) {
    gt_process_info tmp;
    for (int slot = 0;; slot++) {
        int r = gt_process_info_at(slot, &tmp);
        if (r != 0) {
            return r == 1 ? slot : -1;
        }
    }
}

__attribute__((section(".text.start")))
void _start(void) {
    char mode[16];
    if (gt_env_get("WP_MODE", mode, sizeof(mode)) < 0) {
        mode[0] = '\0';
    }
    int slot = used_slot();
    if (mode[0] == 'r') {
        uint64_t base = gt_mem_map(4096, GT_MEM_READ);
        gt_debug_print("wp: read-only region=0x", base);
        gt_debug_print("wp: random into it refused=0x", !gt_random((void*) base, 16));
        gt_process_info_at(slot, (gt_process_info*) base);
        gt_debug_print("wp: BUG - survived a syscall writing a read-only page", 0);
        gt_syscall(12, 0, 0, 0);
    }
    if (mode[0] == 'd') {
        // A syscall reading an unmapped string: it still finishes (prints
        // the value after an empty message), and only then is the process
        // killed - never back in ring3 to print the line after.
        gt_debug_print((const char*) 0x700000001000ull, 0xC0FFEE);
        gt_debug_print("wp: BUG - survived a syscall reading an unmapped page", 0);
        gt_syscall(12, 0, 0, 0);
    }
    if (mode[0] == 'n') {
        gt_process_info_at(slot, (gt_process_info*) 0x700000000000ull);
        gt_debug_print("wp: BUG - survived a syscall writing an unmapped page", 0);
        gt_syscall(12, 0, 0, 0);
    }

    uint64_t child = gt_syscall(95, 0, 0, 0);
    if (child == 0) {
        int r = gt_process_info_at(slot, &g_info);
        bool ok = gt_random(g_rand, sizeof(g_rand));
        gt_debug_print("wp: child info result=0x", (uint64_t) r);
        gt_debug_print("wp: child sees pid=0x", g_info.pid);
        gt_debug_print("wp: child random ok=0x", ok);
        gt_debug_print("wp: child random bytes=0x", first8(g_rand));
        gt_syscall(12, 0, 0, 0);
    }
    gt_sleep_ticks(50);  // let the child write and exit first
    gt_debug_print("wp: parent sees pid=0x", g_info.pid);
    gt_debug_print("wp: parent random bytes=0x", first8(g_rand));
    gt_debug_print("wp: done", 0);
    gt_syscall(12, 0, 0, 0);
}
