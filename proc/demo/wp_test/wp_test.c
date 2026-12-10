// CR0.WP and syscall pointer checks, from ring3. Spawned by the shell's
// `wptest [ro|np|dp|kp|sb|sh]`;
// WP_MODE in its environment picks the case:
//   (none)  after fork, a syscall filling a buffer in a page the child
//           still shares copy-on-write with its parent must give the
//           child a private copy - the parent's bytes stay unchanged
//   ro      a syscall handed a read-only Memory.map buffer: the kernel's
//           own write faults, the syscall still finishes, and then only
//           this process is killed
//   np      the same with an unmapped user address
//   dp      a syscall reading an unmapped string runs to its end first
//   kp      kernel addresses handed to syscalls are refused
//   sb      sandboxed to /temp/a, one thread flips the path to /temp/b while
//           another reads it: the sandbox checks the same copy the read uses
//   sh      SharedMemory regions are freed once unused; fork keeps them shared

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

// race mode: the shell runs this sandboxed to "files /temp/a" with /temp/a
// and /temp/b written beforehand. The flipper thread keeps turning the
// path into the other one while the main thread reads it.
#define RACE_READS 20000
static char g_race_path[8] = "/temp/a";
static volatile bool g_race_done;

static void race_flipper(void) {
    while (!g_race_done) {
        ((volatile char*) g_race_path)[6] ^= 'a' ^ 'b';  // volatile: -O2 would keep it in a register
    }
    gt_thread_exit();
}

static void race(void) {
    gt_thread_create((uint64_t) &race_flipper);
    uint32_t allowed = 0;
    uint32_t refused = 0;
    uint32_t secret = 0;
    for (int i = 0; i < RACE_READS; i++) {
        uint8_t buf[16];
        int n = gt_vfs_read(g_race_path, buf, sizeof(buf));
        if (n < 0) {
            refused++;
        } else if (n > 0 && buf[0] == 's') {
            secret++;  // /temp/b's contents: the sandbox was bypassed
        } else {
            allowed++;
        }
    }
    g_race_done = true;
    gt_debug_print("wp: race reads allowed=0x", allowed);
    gt_debug_print("wp: race reads refused=0x", refused);
    gt_debug_print("wp: race reads of the forbidden file=0x", secret);
    gt_sleep_ticks(5);  // the flipper sees g_race_done and exits
    gt_syscall(12, 0, 0, 0);
}

// sh mode: SharedMemory regions are returned once unused, and fork keeps
// a region shared instead of copy-on-write.
#define SHM_VADDR 0x90000000ull

static void shm_lifetime(void) {
    // More create/close rounds than the kernel has region slots (4).
    uint32_t created = 0;
    for (int i = 0; i < 10; i++) {
        int h = gt_shm_create(4096);
        if (h >= 0) {
            created++;
            gt_handle_close(h);
        }
    }
    gt_debug_print("wp: shm create+close rounds ok=0x", created);

    int h = gt_shm_create(4096);
    bool mapped = h >= 0 && gt_shm_map(h, SHM_VADDR);
    volatile uint8_t* page = (volatile uint8_t*) SHM_VADDR;
    gt_debug_print("wp: shm mapped=0x", mapped);
    gt_debug_print("wp: shm starts zeroed=0x", mapped && page[0] == 0 && page[4095] == 0);
    gt_debug_print("wp: shm map over a mapped page refused=0x", !gt_shm_map(h, SHM_VADDR));
    page[0] = 0x11;
    uint64_t child = gt_syscall(95, 0, 0, 0);
    if (child == 0) {
        page[0] = 0x22;  // shared memory: the parent must see this
        gt_syscall(12, 0, 0, 0);
    }
    gt_sleep_ticks(20);  // the child writes and exits first
    gt_debug_print("wp: shm byte the parent sees after the child's write=0x", page[0]);
    gt_handle_close(h);  // still mapped here: the region lives until exit
    gt_debug_print("wp: shm still readable after close=0x", page[0]);
    gt_syscall(12, 0, 0, 0);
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
    if (mode[0] == 's' && mode[1] == 'h') {
        shm_lifetime();
    }
    if (mode[0] == 's' && mode[1] == 'b') {
        race();
    }
    if (mode[0] == 'k') {
        // Kernel addresses handed to syscalls: refused, nothing read or
        // written there, the process lives on.
        uint8_t* kernel = (uint8_t*) 0x200000;
        gt_debug_print("wp: info into kernel refused=0x", gt_process_info_at(slot, (gt_process_info*) kernel) == -1);
        gt_debug_print("wp: random into kernel refused=0x", !gt_random(kernel, 16));
        gt_debug_print("wp: print kernel string refused=0x", gt_syscall(1, (uint64_t) kernel, 0, 0) == (uint64_t) -1);
        int shm = gt_shm_create(4096);
        gt_debug_print("wp: shm map at 2MB refused=0x", !gt_shm_map(shm, 0x200000));
        gt_debug_print("wp: shm map unaligned refused=0x", !gt_shm_map(shm, 0x90000010ull));
        gt_debug_print("wp: shm map in user space ok=0x", gt_shm_map(shm, 0x90000000ull));
        gt_debug_print("wp: spawn loaded at 2MB refused=0x",
                       gt_syscall(6, (uint64_t) "/system/testprog.bin", 0x200000, 0x80080000ull) == (uint64_t) -1);
        gt_debug_print("wp: still alive", 0);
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
