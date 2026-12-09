# Wraps the flattened wp_test.bin the same way rng_test_blob.s wraps
# its program - the shell's `wptest` spawns it from here.
.intel_syntax noprefix

.global g_wp_test_prog_start
.global g_wp_test_prog_end

g_wp_test_prog_start:
.incbin "../../../build/proc/demo/wp_test/wp_test.bin"
g_wp_test_prog_end:
