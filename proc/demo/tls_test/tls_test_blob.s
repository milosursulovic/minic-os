# Wraps the flattened tls_test.bin the same way crypto_test_blob.s wraps
# its program - the shell's `tlstest` spawns it from here.
.intel_syntax noprefix

.global g_tls_test_prog_start
.global g_tls_test_prog_end

g_tls_test_prog_start:
.incbin "../../../build/proc/demo/tls_test/tls_test.bin"
g_tls_test_prog_end:
