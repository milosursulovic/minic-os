# Wraps the flattened app_test.bin the same way gfx_test_blob.s wraps
# its program - the shell's `apptest` spawns it from here.
.intel_syntax noprefix

.global g_app_test_prog_start
.global g_app_test_prog_end

g_app_test_prog_start:
.incbin "../../../build/proc/demo/app_test/app_test.bin"
g_app_test_prog_end:
