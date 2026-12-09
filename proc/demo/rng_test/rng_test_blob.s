# Wraps the flattened rng_test.bin the same way fpu_test_blob.s wraps
# its program - the shell's `rngtest` spawns it from here.
.intel_syntax noprefix

.global g_rng_test_prog_start
.global g_rng_test_prog_end

g_rng_test_prog_start:
.incbin "../../../build/proc/demo/rng_test/rng_test.bin"
g_rng_test_prog_end:
