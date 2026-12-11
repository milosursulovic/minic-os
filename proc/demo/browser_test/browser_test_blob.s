# Wraps the flattened browser_test.bin the same way app_test_blob.s wraps
# its program - the shell's `browsertest` spawns it from here.
.intel_syntax noprefix

.global g_browser_test_prog_start
.global g_browser_test_prog_end

g_browser_test_prog_start:
.incbin "../../../build/proc/demo/browser_test/browser_test.bin"
g_browser_test_prog_end:
