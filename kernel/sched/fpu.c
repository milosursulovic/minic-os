#include "fpu.h"

#define CR0_MP (1ull << 1)  // WAIT/FWAIT honour CR0.TS
#define CR0_EM (1ull << 2)  // set = x87/SSE instructions raise #UD
#define CR0_TS (1ull << 3)  // set = the next x87/SSE instruction raises #NM
#define CR0_NE (1ull << 5)  // x87 errors as #MF (vector 16), not the legacy IRQ13
#define CR4_OSFXSR (1ull << 9)       // FXSAVE/FXRSTOR + SSE instructions enabled
#define CR4_OSXMMEXCPT (1ull << 10)  // unmasked SSE exceptions raise #XM (vector 19)

#define FCW_DEFAULT 0x037F
#define MXCSR_DEFAULT 0x1F80

void fpu_cpu_init(void) {
    uint64_t cr0;
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    cr0 = (cr0 & ~(CR0_EM | CR0_TS)) | CR0_MP | CR0_NE;
    __asm__ volatile("mov %0, %%cr0" : : "r"(cr0));
    uint64_t cr4;
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    cr4 |= CR4_OSFXSR | CR4_OSXMMEXCPT;
    __asm__ volatile("mov %0, %%cr4" : : "r"(cr4));
    uint8_t clean[FPU_STATE_BYTES] __attribute__((aligned(16)));
    fpu_init_state(clean);
    fpu_restore(clean);
}

void fpu_init_state(uint8_t* area) {
    for (int i = 0; i < FPU_STATE_BYTES; i++) {
        area[i] = 0;
    }
    // FXSAVE layout: FCW at byte 0 (FSW and the abridged tag word 0 =
    // nothing pending, every register empty), MXCSR at byte 24.
    area[0] = FCW_DEFAULT & 0xFF;
    area[1] = FCW_DEFAULT >> 8;
    area[24] = MXCSR_DEFAULT & 0xFF;
    area[25] = MXCSR_DEFAULT >> 8;
}
