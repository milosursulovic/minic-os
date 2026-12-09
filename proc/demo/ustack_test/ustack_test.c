// Growable user stacks (kernel/mm/ustack/ustack.h), checked from ring3.
// Spawned by the shell's `ustacktest [main|thread]` with the growable main
// stack; USTACK_MODE in its environment picks what it does:
//   (unset)  growth, kernel-side faults, a thread's stack, slot reuse
//   main     overflow the main stack: the kernel must kill this process
//   thread   overflow a thread's stack: the same
// Each line it prints is a value the shell-side test checks.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../gui_toolkit.h"

#define FRAME_BYTES 4000

static volatile uint64_t g_sink;
static volatile bool g_thread_done;
static volatile uint32_t g_threads_ran;

// depth levels of roughly FRAME_BYTES each, every one touched.
static uint64_t recurse(uint32_t depth) {
    volatile uint8_t pad[FRAME_BYTES];
    pad[0] = (uint8_t) depth;
    pad[FRAME_BYTES - 1] = (uint8_t) depth;
    if (depth == 0) {
        return pad[0];
    }
    return recurse(depth - 1) + pad[FRAME_BYTES - 1];
}

static void recurse_forever(uint32_t depth) {
    volatile uint8_t pad[FRAME_BYTES];
    pad[0] = (uint8_t) depth;
    if (depth == 0xFFFFFFFF) {  // never: a 1MB or 8MB stack runs out long before
        return;
    }
    recurse_forever(depth + 1);
    g_sink = pad[0];
}

static uint32_t free_frames(void) {
    uint32_t total;
    uint32_t free;
    uint32_t files;
    gt_sys_info(&total, &free, &files);
    return free;
}

static void deep_thread(void) {
    g_sink = recurse(220);  // ~880KB of its 1MB reserve
    g_thread_done = true;
    gt_thread_exit();
}

static void short_thread(void) {
    g_threads_ran = g_threads_ran + 1;
    gt_thread_exit();
}

static void overflow_thread(void) {
    recurse_forever(0);
}

__attribute__((section(".text.start")))
void _start(void) {
    char mode[16];
    if (gt_env_get("USTACK_MODE", mode, sizeof(mode)) < 0) {
        mode[0] = '\0';
    }
    if (mode[0] == 'm') {
        gt_debug_print("ustack: overflowing the main stack", 0);
        recurse_forever(0);
    }
    if (mode[0] == 't') {
        gt_debug_print("ustack: overflowing a thread stack", 0);
        int h = gt_thread_create((uint64_t) &overflow_thread);
        gt_thread_join(h);
        gt_debug_print("ustack: BUG - survived the overflow", 0);
        gt_syscall(12, 0, 0, 0);
    }

    // The kernel is the first to touch a page of the reserve: a syscall
    // writing its result ~200KB below the stack pointer.
    volatile uint8_t here = 0;
    uint8_t* far = (uint8_t*) (((uint64_t) &here - 200 * 1024) & ~((uint64_t) 15));
    bool got_date = gt_get_date(&far[0], &far[1], (uint16_t*) &far[2]);
    gt_debug_print("ustack: kernel wrote the date into a fresh page, ok=0x", got_date);
    gt_debug_print("ustack: year read back=0x", *(uint16_t*) &far[2]);

    uint32_t before = free_frames();
    g_sink = recurse(1000);
    uint32_t after = free_frames();
    gt_debug_print("ustack: 1000 x 4000B deep, pages mapped=0x", before - after);
    g_sink = recurse(1000);
    gt_debug_print("ustack: same depth again, pages mapped=0x", after - free_frames());

    int h = gt_thread_create((uint64_t) &deep_thread);
    gt_thread_join(h);
    gt_handle_close(h);
    gt_debug_print("ustack: thread 220 x 4000B deep done=0x", g_thread_done);

    uint32_t created = 0;
    for (int i = 0; i < 100; i++) {
        int t = gt_thread_create((uint64_t) &short_thread);
        if (t >= 0) {
            created++;
            gt_thread_join(t);
            gt_handle_close(t);
        }
    }
    gt_debug_print("ustack: threads created one after another=0x", created);
    gt_debug_print("ustack: threads ran=0x", g_threads_ran);
    gt_debug_print("ustack: done", 0);
    gt_syscall(12, 0, 0, 0);
    for (;;) {
    }
}
