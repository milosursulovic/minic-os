# Wraps the flattened gfx_test.bin the same way crypto_test_blob.s wraps
# its program - the shell's `gfxtest ring3` spawns it from here.
.intel_syntax noprefix

.global g_gfx_test_prog_start
.global g_gfx_test_prog_end

g_gfx_test_prog_start:
.incbin "../../../build/proc/demo/gfx_test/gfx_test.bin"
g_gfx_test_prog_end:
