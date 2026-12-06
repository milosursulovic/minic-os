# The kernel's built-in UI font (Faza II point 20): DejaVu Sans, embedded
# verbatim as data for kernel/gfx/ttf's hand-written TrueType engine.
# Font license: assets/fonts/DejaVuSans-LICENSE.txt (Bitstream Vera /
# DejaVu - redistribution of the unmodified font is permitted).
.intel_syntax noprefix

.global g_font_ttf_start
.global g_font_ttf_end

.section .rodata
g_font_ttf_start:
.incbin "../../../assets/fonts/DejaVuSans.ttf"
g_font_ttf_end:
