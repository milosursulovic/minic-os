# Wraps the flattened fpu_test.bin the same way ustack_test_blob.s wraps
# its program - the shell's `fputest` spawns it from here.
.intel_syntax noprefix

.global g_fpu_test_prog_start
.global g_fpu_test_prog_end

g_fpu_test_prog_start:
.incbin "../../../build/proc/demo/fpu_test/fpu_test.bin"
g_fpu_test_prog_end:
