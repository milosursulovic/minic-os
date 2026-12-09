# Wraps the flattened ustack_test.bin the same way hello_service_blob.s
# wraps its program - the shell's `ustacktest` spawns it from here.
.intel_syntax noprefix

.global g_ustack_test_prog_start
.global g_ustack_test_prog_end

g_ustack_test_prog_start:
.incbin "../../../build/proc/demo/ustack_test/ustack_test.bin"
g_ustack_test_prog_end:
