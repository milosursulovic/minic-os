// IDT setup + 8259 PIC/PIT config. Entry stubs are hand-written in kernel/boot/interrupts.s.

#include "interrupts_init.h"
#include "../io/io.h"

typedef struct __attribute__((packed)) {
    uint16_t offset_low;
    uint16_t selector;
    uint8_t ist;
    uint8_t type_attr;
    uint16_t offset_mid;
    uint32_t offset_high;
    uint32_t zero;
} idt_entry;

typedef struct __attribute__((packed)) {
    uint16_t limit;
    uint64_t base;
} idt_pointer;

#pragma GCC visibility push(hidden)
extern void isr0(void);
extern void isr6(void);
extern void isr7(void);
extern void isr13(void);
extern void isr14(void);
extern void isr16(void);
extern void isr19(void);
extern void irq0(void);
extern void irq1(void);
extern void irq12(void);
extern void isr_syscall(void);
extern void irq_lapic_timer(void);
extern void irq_lapic_sync(void);
extern void irq_lapic_spurious(void);
#pragma GCC visibility pop

static idt_entry g_idt[256];
static idt_pointer g_idt_ptr;

// dpl is the minimum privilege allowed to reach this gate via `int n` (3 only for syscall).
static void set_idt_entry(int vector, uint64_t handler_addr, uint8_t dpl) {
    g_idt[vector].offset_low = (uint16_t) handler_addr;
    g_idt[vector].selector = 0x08;  // the code64 selector from boot.s's GDT
    g_idt[vector].ist = 0;
    g_idt[vector].type_attr = 0x8E | (uint8_t) (dpl << 5);  // present, DPL, 64-bit interrupt gate
    g_idt[vector].offset_mid = (uint16_t) (handler_addr >> 16);
    g_idt[vector].offset_high = (uint32_t) (handler_addr >> 32);
    g_idt[vector].zero = 0;
}

void idt_init(void) {
    set_idt_entry(0, (uint64_t) &isr0, 0);
    set_idt_entry(13, (uint64_t) &isr13, 0);
    set_idt_entry(14, (uint64_t) &isr14, 0);
    // The x87/SSE-related faults (kernel/sched/fpu.h): invalid opcode,
    // device not available, x87 error, SIMD floating-point error.
    set_idt_entry(6, (uint64_t) &isr6, 0);
    set_idt_entry(7, (uint64_t) &isr7, 0);
    set_idt_entry(16, (uint64_t) &isr16, 0);
    set_idt_entry(19, (uint64_t) &isr19, 0);
    set_idt_entry(32, (uint64_t) &irq0, 0);
    set_idt_entry(33, (uint64_t) &irq1, 0);
    set_idt_entry(44, (uint64_t) &irq12, 0);
    set_idt_entry(0x80, (uint64_t) &isr_syscall, 3);
    set_idt_entry(0x40, (uint64_t) &irq_lapic_timer, 0);
    set_idt_entry(0xF0, (uint64_t) &irq_lapic_sync, 0);
    set_idt_entry(0xFF, (uint64_t) &irq_lapic_spurious, 0);

    g_idt_ptr.limit = (uint16_t) (sizeof(idt_entry) * 256 - 1);
    g_idt_ptr.base = (uint64_t) &g_idt[0];
    idt_load();
}

// Every CPU shares the one IDT - an AP just loads it (kernel/smp).
void idt_load(void) {
    __asm__ volatile("lidt %0" : : "m"(g_idt_ptr));
}

// Remaps IRQs off vectors 0-31 (colliding with CPU exceptions) onto 32-47.
void pic_remap(void) {
    outb(0x20, 0x11);
    outb(0xA0, 0x11);
    outb(0x21, 0x20);  // master PIC vector offset
    outb(0xA1, 0x28);  // slave PIC vector offset
    outb(0x21, 0x04);
    outb(0xA1, 0x02);
    outb(0x21, 0x01);
    outb(0xA1, 0x01);
    outb(0x21, 0xFC);  // unmask IRQ0 (timer) and IRQ1 (keyboard) only
    outb(0xA1, 0xFF);  // mask everything on the slave PIC - unhandled for now
}

// ~100Hz (1193182Hz base / 100); default ~18.2Hz is too slow to observe in a short test.
void pit_init(void) {
    uint16_t divisor = 11932;
    outb(0x43, 0x36);
    outb(0x40, (uint8_t) divisor);
    outb(0x40, (uint8_t) (divisor >> 8));
}
