# The kernel's built-in fonts (Faza II point 20): DejaVu Sans (the UI) and
# DejaVu Sans Mono (terminals), embedded verbatim as data for
# kernel/gfx/ttf's hand-written TrueType engine.
# Font license: assets/fonts/DejaVuSans-LICENSE.txt (Bitstream Vera /
# DejaVu - redistribution of the unmodified font is permitted).
.intel_syntax noprefix

.global g_font_ttf_start
.global g_font_ttf_end
.global g_font_mono_ttf_start
.global g_font_mono_ttf_end

.section .rodata
g_font_ttf_start:
.incbin "../../../assets/fonts/DejaVuSans.ttf"
g_font_ttf_end:
g_font_mono_ttf_start:
.incbin "../../../assets/fonts/DejaVuSansMono.ttf"
g_font_mono_ttf_end:
