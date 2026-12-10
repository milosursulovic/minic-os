# Wraps the flattened crypto_test.bin the same way rng_test_blob.s wraps
# its program - the shell's `cryptotest` spawns it from here.
.intel_syntax noprefix

.global g_crypto_test_prog_start
.global g_crypto_test_prog_end

g_crypto_test_prog_start:
.incbin "../../../build/proc/demo/crypto_test/crypto_test.bin"
g_crypto_test_prog_end:
