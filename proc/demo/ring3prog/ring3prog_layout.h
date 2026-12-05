#pragma once

// Where the ring3 test program (ring3prog / testprog.bin) is loaded, and
// where its one-page main stack goes - shared by every place that spawns
// it (kmain.c, the shell's spawn/spawnm, ring3prog's own child spawns)
// and by the triggers that probe the stack directly (ring3nx, ring3guard).
// The gap must stay larger than the flat image including .bss
// (spawn_process() refuses an image that would reach the stack page):
// 0x40000 = 256KB, against ~135KB today. It used to be 0x20000 - the
// image outgrew that, which left its .bss tail sharing a page with the stack.
#define RING3PROG_LOAD_VADDR 0x80000000ULL
#define RING3PROG_STACK_VADDR 0x80040000ULL
