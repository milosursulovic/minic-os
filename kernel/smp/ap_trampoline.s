# AP (application processor) start-up trampoline - Faza I point 1, SMP.
#
# A STARTUP IPI starts an AP in 16-bit real mode at a 4KB-aligned page
# below 1MB. kernel/smp/smp.c copies the bytes between
# ap_trampoline_start and ap_trampoline_end to AP_TRAMPOLINE_BASE
# (0x8000), fills in the three parameters at the end, and sends the IPI.
# The code then walks the same path boot.s takes for the BSP: real mode
# -> 32-bit protected mode -> long mode (PAE, the kernel's own PML4,
# EFER.LME|NXE, paging) -> a 64-bit jump into ap_main() on its own stack.
#
# Everything runs at 0x8000, not where the linker put it, so every
# absolute address is written as AP_TRAMPOLINE_BASE + (label -
# ap_trampoline_start) - a same-section difference the assembler folds
# to a constant. The far jumps are emitted as raw bytes for the same
# reason (and because they mix operand sizes across modes).
#
# Trampoline GDT layout deliberately matches boot.s's for 0x08/0x10
# (64-bit code / data), so the selectors still mean the same thing after
# ap_main() loads the kernel's AP GDT: 0x18/0x20 are 32-bit code/data,
# used only on the way up.

.intel_syntax noprefix

.set AP_TRAMPOLINE_BASE, 0x8000

.section .text
.global ap_trampoline_start
.global ap_trampoline_end
.global ap_param_cr3
.global ap_param_stack
.global ap_param_entry

.code16
ap_trampoline_start:
    cli
    cld
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    lgdt [AP_TRAMPOLINE_BASE + (ap_tramp_gdt_ptr - ap_trampoline_start)]
    mov eax, cr0
    or eax, 1                    # PE
    mov cr0, eax
    # jmp far 0x18:ap_pm32 with a 32-bit offset (0x66 operand-size prefix)
    .byte 0x66, 0xEA
    .long AP_TRAMPOLINE_BASE + (ap_pm32 - ap_trampoline_start)
    .word 0x18

.code32
ap_pm32:
    mov ax, 0x20
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov eax, cr4
    or eax, 0x20                 # PAE
    mov cr4, eax
    mov eax, [AP_TRAMPOLINE_BASE + (ap_param_cr3 - ap_trampoline_start)]
    mov cr3, eax
    mov ecx, 0xC0000080          # EFER
    rdmsr
    or eax, 0x900                # LME | NXE - same bits boot.s sets
    wrmsr
    mov eax, cr0
    or eax, 0x80010000           # PG | WP - same bits boot.s sets
    mov cr0, eax
    # jmp far 0x08:ap_lm64 - now a 64-bit code segment
    .byte 0xEA
    .long AP_TRAMPOLINE_BASE + (ap_lm64 - ap_trampoline_start)
    .word 0x08

.code64
ap_lm64:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov fs, ax
    mov gs, ax
    mov rsp, qword ptr [AP_TRAMPOLINE_BASE + (ap_param_stack - ap_trampoline_start)]
    mov rax, qword ptr [AP_TRAMPOLINE_BASE + (ap_param_entry - ap_trampoline_start)]
    jmp rax

.align 16
ap_tramp_gdt:
    .quad 0x0000000000000000     # null
    .quad 0x00AF9A000000FFFF     # 0x08 code64 ring0 (= boot.s)
    .quad 0x00AF92000000FFFF     # 0x10 data64 ring0 (= boot.s)
    .quad 0x00CF9A000000FFFF     # 0x18 code32 ring0, 4GB flat
    .quad 0x00CF92000000FFFF     # 0x20 data32 ring0, 4GB flat
ap_tramp_gdt_ptr:
    .word 5 * 8 - 1
    .long AP_TRAMPOLINE_BASE + (ap_tramp_gdt - ap_trampoline_start)

.align 8
ap_param_cr3:
    .long 0, 0
ap_param_stack:
    .long 0, 0
ap_param_entry:
    .long 0, 0
ap_trampoline_end:
