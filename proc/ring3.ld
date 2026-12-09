/* Standalone link for a single compiled-MiniC ring3 program (milestone
 * 21) - deliberately NOT linked directly into kernel.elf alongside
 * everything else, unlike every other .o this kernel builds. The point
 * of this separate link is to force .text/.rodata/.data/.bss to sit
 * contiguously with no other object's sections in between, so the
 * result can be objcopy'd into one flat, truly contiguous blob that
 * spawnProcess()'s "copy one byte range, jump to its first byte" loader
 * can still handle unmodified - see build.sh and proc/ring3blob.s.
 *
 * The .foo.* wildcards collect what gcc -O2 splits out (.text.unlikely,
 * .rodata.str1.1, .rodata.cst16, ...). .data.rel* is deliberately NOT
 * collected: it holds absolute pointers, which the ASLR'd load address
 * would make wrong - the optimised programs link with
 * --orphan-handling=error, so one appearing fails the build. */
ENTRY(_start)

SECTIONS
{
    . = 0;

    .text : { *(.text.start) *(.text) *(.text.*) }
    .rodata : { *(.rodata) *(.rodata.*) }
    .data : { *(.data) }
    .bss : { *(COMMON) *(.bss) *(.bss.*) }

    /* ld-synthesised GOT/PLT sections: must stay empty (an entry would be
     * an absolute address, wrong under ASLR) - checked below. */
    .got : { *(.got) *(.got.plt) *(.igot.plt) *(.iplt) *(.plt) }
    .rel.dyn : { *(.rel.*) }
    ASSERT(SIZEOF(.got) == 0 && SIZEOF(.rel.dyn) == 0, "ring3 program needs a GOT/PLT entry - not position-independent under ASLR")

    /DISCARD/ : { *(.comment) *(.note.GNU-stack) *(.eh_frame) }
}
