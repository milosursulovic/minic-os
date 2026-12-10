#pragma once

#include <stddef.h>
#include <stdint.h>

// Runs test vectors in tools/crypto_test/vectors.py's line format against
// proc/lib/crypto/. Portable (no libc): the ring3 `cryptotest` program
// and the host harness (tools/crypto_test/host_test.c) both build it, so
// both check the library with the same code.

#pragma GCC visibility push(hidden)

typedef struct {
    uint32_t passed;       // valid ones that matched, invalid ones rejected
    uint32_t failed;
    uint32_t acceptable;   // either outcome allowed
    uint32_t malformed;    // lines the runner couldn't parse
    uint32_t first_failed_line;  // 1-based, 0 if none
} runner_result;

// Called for each failing line (line number, its text, its length).
typedef void (*runner_fail_fn)(uint32_t line, const char* text, size_t len);

void run_vectors(const char* text, size_t len, runner_result* result, runner_fail_fn on_fail);

#pragma GCC visibility pop
