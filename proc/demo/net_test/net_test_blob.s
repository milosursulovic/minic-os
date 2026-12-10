# Wraps the flattened net_test.bin the same way tls_test_blob.s wraps
# its program - the shell's `nettest` spawns it from here.
.intel_syntax noprefix

.global g_net_test_prog_start
.global g_net_test_prog_end

g_net_test_prog_start:
.incbin "../../../build/proc/demo/net_test/net_test.bin"
g_net_test_prog_end:
