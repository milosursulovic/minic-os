#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// HTTPS for kernel callers (http_fetch: the shell's `tlsfetch`, package
// downloads) on top of the same TLS 1.3/1.2 library ring3 uses
// (proc/lib/tls/, compiled into the kernel too): full certificate path
// validation against /ext2/certs/roots.der, hostname and date checks,
// ECDHE only.
//
// The handshake's certificate and signature checks need ~13KB of stack -
// more than a kernel task has - so a fetch runs on its own 64KB stack.
// One fetch at a time; a second caller waits for the first.

// Connects to ip:port, handshakes for `host`, sends request, reads until
// the server closes (or 3000 ticks of silence, or max bytes). Bytes
// received, or -1 (ktls_last_error() says why). test_roots adds the test
// PKI's roots (/ext2/certs/test-roots.der) for this fetch.
int ktls_fetch(const uint8_t* ip, uint16_t port, const char* host, const uint8_t* request, uint32_t request_len,
               uint8_t* out, uint32_t max, bool test_roots);

const char* ktls_last_error(void);

#pragma GCC visibility pop
